// optic-camstream — the camera viewfinder for a small machine: raw YUV420 frames on stdout.
//
//   optic-camstream WIDTH HEIGHT FPS [full] [flip]
//
// Does what `rpicam-vid -n -t 0 --codec yuv420 -o -` does for the viewfinder, and nothing else: it
// talks to libcamera directly, so none of rpicam-apps' encoder, preview and option libraries are
// loaded. On a CardputerZero (CM0, ~350 MB) that is the difference between about 6 s and about 2 s
// from start to the first frame. Each frame is WIDTH*HEIGHT*3/2 bytes: Y, then U, then V, rows
// packed (no stride padding). "full": use the sensor's full field of view (its binned full-frame
// mode) instead of the centre crop a small size picks by default. "flip": the picture turned 180
// degrees, for a sensor mounted upside down (the CardputerZero's is).
// Ends on SIGTERM / SIGINT, or when stdout is closed.
//
//   optic-camstream still WIDTH HEIGHT OUT.jpg [flip]
//
// One photo instead: WIDTH x HEIGHT (the sensor's full field of view), after a few frames for the
// exposure and white balance to settle, saved as a JPEG. About 1 s on a CardputerZero, where
// rpicam-still takes 6-8 s. Exits 0 when OUT.jpg is written.
//
// build (headers from libcamera-dev of the installed libcamera version):
//   g++ -O2 -std=c++17 -I<dev>/usr/include/libcamera optic-camstream.cpp -o optic-camstream -lcamera -lcamera-base
#include <libcamera/libcamera.h>

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>
#include <jpeglib.h>

using namespace libcamera;

static std::shared_ptr<Camera> cam;
static Stream *view;
static int W, H, stride;
static std::atomic<bool> stop{false};
struct Plane { const uint8_t *p; size_t len; };
static std::map<const FrameBuffer *, std::vector<Plane>> maps;
static bool still_mode = false;
static const char *still_out = nullptr;
static int still_skip = 10;                // frames to let exposure and white balance settle
static std::atomic<int> still_rc{-1};

// YUV420 planes -> JPEG (quality 92), chroma upsampled per row.
static bool save_jpeg(const FrameBuffer *fb) {
    const auto &pl = maps[fb];
    if (pl.empty()) return false;
    const uint8_t *Y, *U, *V;
    if (pl.size() >= 3) { Y = pl[0].p; U = pl[1].p; V = pl[2].p; }
    else { Y = pl[0].p; U = Y + (size_t)stride * H; V = U + (size_t)(stride / 2) * (H / 2); }
    FILE *f = fopen(still_out, "wb");
    if (!f) return false;
    jpeg_compress_struct c;
    jpeg_error_mgr e;
    c.err = jpeg_std_error(&e);
    jpeg_create_compress(&c);
    jpeg_stdio_dest(&c, f);
    c.image_width = W; c.image_height = H; c.input_components = 3; c.in_color_space = JCS_YCbCr;
    jpeg_set_defaults(&c);
    jpeg_set_colorspace(&c, JCS_YCbCr);
    jpeg_set_quality(&c, 92, TRUE);
    jpeg_start_compress(&c, TRUE);
    std::vector<uint8_t> row((size_t)W * 3);
    while (c.next_scanline < c.image_height) {
        const int y = c.next_scanline;
        const uint8_t *yr = Y + (size_t)y * stride, *ur = U + (size_t)(y / 2) * (stride / 2), *vr = V + (size_t)(y / 2) * (stride / 2);
        for (int x = 0; x < W; x++) { row[x * 3] = yr[x]; row[x * 3 + 1] = ur[x / 2]; row[x * 3 + 2] = vr[x / 2]; }
        JSAMPROW r = row.data();
        jpeg_write_scanlines(&c, &r, 1);
    }
    jpeg_finish_compress(&c);
    jpeg_destroy_compress(&c);
    return fclose(f) == 0;
}

static bool put(const uint8_t *p, size_t n) {
    while (n) {
        ssize_t k = write(STDOUT_FILENO, p, n);
        if (k <= 0) return false;
        p += k; n -= k;
    }
    return true;
}

static void completed(Request *req) {
    if (req->status() == Request::RequestCancelled || stop) return;
    const FrameBuffer *fb = req->buffers().at(view);
    if (still_mode) {
        if (still_skip-- > 0) { req->reuse(Request::ReuseBuffers); cam->queueRequest(req); return; }
        still_rc = save_jpeg(fb) ? 0 : 1;
        stop = true;
        return;
    }
    const auto &pl = maps[fb];
    bool ok = true;
    if (pl.size() >= 3) {                                    // one mapping per plane
        for (int i = 0; i < 3 && ok; i++) {
            int w = i ? W / 2 : W, h = i ? H / 2 : H, s = i ? stride / 2 : stride;
            for (int y = 0; y < h && ok; y++) ok = put(pl[i].p + (size_t)y * s, w);
        }
    } else if (!pl.empty()) {                                // all three planes in one
        const uint8_t *p = pl[0].p;
        for (int y = 0; y < H && ok; y++) ok = put(p + (size_t)y * stride, W);
        p += (size_t)stride * H;
        for (int i = 0; i < 2 && ok; i++) {
            for (int y = 0; y < H / 2 && ok; y++) ok = put(p + (size_t)y * (stride / 2), W / 2);
            p += (size_t)(stride / 2) * (H / 2);
        }
    }
    if (!ok) { stop = true; return; }                        // the reader went away
    req->reuse(Request::ReuseBuffers);
    cam->queueRequest(req);
}

int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: optic-camstream WIDTH HEIGHT FPS [full] [flip]\n"
                                    "       optic-camstream still WIDTH HEIGHT OUT.jpg [flip]\n"); return 2; }
    int first = 4;
    if (!strcmp(argv[1], "still")) {
        if (argc < 5) { fprintf(stderr, "usage: optic-camstream still WIDTH HEIGHT OUT.jpg [flip]\n"); return 2; }
        still_mode = true; still_out = argv[4]; argv++; argc--; first = 4;
    }
    W = atoi(argv[1]); H = atoi(argv[2]);
    int fps = still_mode ? 30 : atoi(argv[3]); if (fps < 1) fps = 30;
    bool full = false, flip = false;
    for (int i = first; i < argc; i++) {
        if (!strcmp(argv[i], "full")) full = true;
        else if (!strcmp(argv[i], "flip")) flip = true;
    }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, [](int) { stop = true; });
    signal(SIGINT, [](int) { stop = true; });

    CameraManager cm;
    if (cm.start() || cm.cameras().empty()) { fprintf(stderr, "optic-camstream: no camera\n"); return 1; }
    cam = cm.cameras()[0];
    if (cam->acquire()) { fprintf(stderr, "optic-camstream: the camera is in use\n"); return 1; }

    if (still_mode) full = false;
    std::vector<StreamRole> roles = { still_mode ? StreamRole::StillCapture : StreamRole::Viewfinder };
    if (full) roles.push_back(StreamRole::Raw);
    std::unique_ptr<CameraConfiguration> cfg = cam->generateConfiguration(roles);
    if (!cfg) { fprintf(stderr, "optic-camstream: no configuration\n"); return 1; }
    cfg->at(0).size = Size(W, H);
    cfg->at(0).pixelFormat = formats::YUV420;
    cfg->at(0).bufferCount = still_mode ? 2 : 3;
    if (full) {                                              // the largest binned mode: all of the sensor, half its pixels
        Size sensor = cam->properties().get(properties::PixelArraySize).value_or(Size(0, 0));
        if (sensor.width) cfg->at(1).size = Size(sensor.width / 2, sensor.height / 2);
        cfg->at(1).bufferCount = 2;
    }
    if (flip) cfg->orientation = Orientation::Rotate180;      // done by the sensor itself (its h / v flip)
    if (cfg->validate() == CameraConfiguration::Invalid || cam->configure(cfg.get())) {
        fprintf(stderr, "optic-camstream: can't configure %dx%d\n", W, H); return 1;
    }
    view = cfg->at(0).stream();
    W = cfg->at(0).size.width; H = cfg->at(0).size.height; stride = cfg->at(0).stride;

    FrameBufferAllocator alloc(cam);
    std::vector<std::unique_ptr<Request>> reqs;
    for (StreamConfiguration &sc : *cfg)
        if (alloc.allocate(sc.stream()) < 0) { fprintf(stderr, "optic-camstream: no buffers\n"); return 1; }
    const auto &vb = alloc.buffers(view);
    for (size_t i = 0; i < vb.size(); i++) {
        FrameBuffer *fb = vb[i].get();
        for (const FrameBuffer::Plane &pl : fb->planes()) {
            void *m = mmap(nullptr, pl.offset + pl.length, PROT_READ, MAP_SHARED, pl.fd.get(), 0);
            if (m == MAP_FAILED) { fprintf(stderr, "optic-camstream: mmap failed\n"); return 1; }
            maps[fb].push_back({ (const uint8_t *)m + pl.offset, pl.length });
        }
        std::unique_ptr<Request> r = cam->createRequest();
        r->addBuffer(view, fb);
        if (full) {                                          // the raw stream has to be fed too
            const auto &rb = alloc.buffers(cfg->at(1).stream());
            r->addBuffer(cfg->at(1).stream(), rb[i % rb.size()].get());
        }
        reqs.push_back(std::move(r));
    }
    if (full && alloc.buffers(cfg->at(1).stream()).size() < reqs.size()) reqs.resize(alloc.buffers(cfg->at(1).stream()).size());

    ControlList ctl(cam->controls());
    int64_t us = 1000000 / fps;
    if (still_mode) ctl.set(controls::FrameDurationLimits, Span<const int64_t, 2>({ 10000, 100000 }));   // let exposure choose
    else ctl.set(controls::FrameDurationLimits, Span<const int64_t, 2>({ us, us }));
    cam->requestCompleted.connect(completed);
    if (cam->start(&ctl)) { fprintf(stderr, "optic-camstream: can't start\n"); return 1; }
    for (auto &r : reqs) cam->queueRequest(r.get());
    fprintf(stderr, "optic-camstream: %dx%d at %d fps%s%s\n", W, H, fps, full ? ", full view" : "", flip ? ", turned 180" : "");

    for (int waited = 0; !stop; waited += 20) {
        usleep(20000);
        if (still_mode && waited > 15000) { fprintf(stderr, "optic-camstream: no frame\n"); break; }
    }
    cam->stop();
    cam->release();
    cam.reset();
    cm.stop();
    return still_mode ? (still_rc == 0 ? 0 : 1) : 0;
}

// Infrared remotes for the Remote page: record buttons from a real remote, send them, keep
// them as Flipper .ir files, and fetch remotes from Flipper-IRDB (online, or a copy on the device)
// and from "extra remotes": packs of other databases, converted and published in Optic's own
// repository (tools/make-ir-packs.py), installed onto the device one by one.
// The kernel's LIRC devices (/dev/lircN) are used directly. Everything slow (waiting for a
// button, sending, curl) runs on a worker thread; the UI reads a snapshot. No UI code here.
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace velvet {

// One button, as a Flipper .ir file holds it.
struct IrSignal {
    std::string name;
    bool raw{false};               // false: protocol + address + command; true: timings
    std::string protocol;          // Flipper's name: "NEC", "Samsung32", "SIRC15", ...
    uint32_t address{0}, command{0};
    uint32_t frequency{38000};     // raw: the carrier in Hz
    float duty{0.33f};             // raw: 0..1
    std::vector<uint32_t> data;    // microseconds, pulse first, then space, pulse, ...
                                   // (a recorded button keeps these even when it was decoded)
};

// ---- protocols and files: plain functions, no hardware ----

// True if ir_encode knows this protocol.
bool ir_can_send(const std::string& protocol);
// The timings to transmit for one press. `toggle` is the RC5 / RC6 toggle bit.
// False (and `why`) when the protocol is not one this can send, or a raw signal is empty.
bool ir_encode(const IrSignal& s, std::vector<uint32_t>& out, uint32_t& carrier_hz, float& duty,
               std::string* why = nullptr, bool toggle = false);
// Tries NEC / NECext / NEC42 / Samsung32 / Kaseikyo / RCA / SIRC (12, 15, 20) / RC5 / RC5X / RC6
// on captured timings (pulse first). Fills protocol, address, command; leaves name and data alone.
bool ir_decode(const std::vector<uint32_t>& timings, IrSignal& out);
// "NEC 04 08", "raw, 34 pulses"
std::string ir_describe(const IrSignal& s);
// The Flipper file format ("IR signals file" / "IR library file", version 1).
std::string ir_file_write(const std::vector<IrSignal>& signals, bool library = false);
bool ir_file_parse(const std::string& text, std::vector<IrSignal>& out);
// A name that is safe as a file name (letters, digits, space, _ - . ; at most 28 long).
std::string ir_safe_name(const std::string& s);
// Splits timings into pieces the kernel takes in one write (each an odd count, at most
// `max_us` long in total), cutting at the longest gaps; `gaps` gets the pause after each piece.
std::vector<std::vector<uint32_t>> ir_split_for_lirc(const std::vector<uint32_t>& t, std::vector<uint32_t>& gaps,
                                                     uint32_t max_us = 400000, size_t max_count = 1001);

// Turns the samples a LIRC receiver gives in MODE2 (pulse / space / timeout, microseconds) into
// one button's timings: from the first pulse to the first long silence. Bursts too short to be
// a button (noise) are dropped and it goes on waiting.
class IrCapture {
public:
    static constexpr uint32_t kGapUs = 75000;     // this much silence ends a button
    static constexpr size_t kMinTimings = 8;      // fewer than this was noise
    static constexpr size_t kMaxTimings = 1024;
    bool feed(uint32_t sample);    // one sample as read from /dev/lircN; true once a button is in
    bool quiet();                  // nothing has come for a while: ends a burst that had begun
    bool started() const { return !t_.empty(); }
    bool done() const { return done_; }
    const std::vector<uint32_t>& timings() const { return t_; }   // pulse first, odd count

private:
    bool end_burst();
    std::vector<uint32_t> t_;
    bool done_{false};
};

// ---- raw recordings, read without knowing their protocol ----
// Air conditioners and many others send a signal no decoder here knows; "find my remote" still
// finds them, by likeness. ir_raw_read turns timings into what they say: frames of bits.

struct IrRawFrame {
    uint8_t header_mark{0}, header_space{0};   // the long pulse and pause it starts with, on ir_raw_bucket's scale; 0: none
    uint16_t bits{0};
    std::vector<uint8_t> data;                 // the bits, the first one sent in the top bit of data[0]
    bool operator==(const IrRawFrame& o) const { return header_mark == o.header_mark && header_space == o.header_space && bits == o.bits && data == o.data; }
};
struct IrRawRead {
    // 0: nothing to read. 'D' pulse distance (the pause is the bit), 'W' pulse width (the pulse
    // is), 'M' both carry one, 'B' bi-phase and other run-length codes (bits = the level, unit by
    // unit), 'T' not bit-coded: a short toggle, kept as its durations (`timing`, coarse).
    char kind{0};
    std::vector<IrRawFrame> frames;            // split at long gaps; what repeats while the key is held, once
    std::vector<uint8_t> timing;               // 'T': ir_raw_bucket of each duration (at most 48)
    // The pulses shrank as the signal went on (a receiver not made for long frames: its gain
    // backs off) and were given their length back; such a press often lacks its end, so it is
    // compared with the start of a recording. Never set for what a database holds.
    bool faded{false};
    bool operator==(const IrRawRead& o) const { return kind == o.kind && frames == o.frames && timing == o.timing; }
};
// A duration on a scale of quarter octaves: 1 = up to 119 us, +4 for every doubling, at most 61.
uint8_t ir_raw_bucket(uint32_t us);
// Timings (pulse first) -> what they say. Looks only at the part this device's receiver would
// hand over as one button (up to the first 75 ms of silence). Timing errors of a quarter either
// way read the same; a last pulse that was clipped or merged costs at most the last bit.
IrRawRead ir_raw_read(const std::vector<uint32_t>& timings);
// The read as one word of the lookup list ("Dkh1M:g05a...") and back; false for a damaged word.
std::string ir_raw_signature(const IrRawRead& r);
bool ir_raw_from_signature(const std::string& word, IrRawRead& out);
// False if the two are not of one structure (kind, frames, headers, bits per frame; the last
// frame may be a bit short). Else `distance`: the bytes that differ (a frame's last byte, most
// often a checksum, not counted when another byte of it differs too); `bits`: the bits that do.
// When `a` (the press) faded, its last frame may be the start of b's: the whole bytes that were
// heard (64 bits at least) are compared, and b may go on with more bits and more frames.
bool ir_raw_distance(const IrRawRead& a, const IrRawRead& b, int& distance, int& bits);

// How alike a remote of the database is to what was pressed.
enum class IrLike { Exact, VeryClose, Close, Family };
const char* ir_like_word(IrLike like);   // "Very close", "Close", "Same family"; "" for Exact
// Over `presses` presses of `of_bits` bits in all: `missing` of them unlike anything in the file,
// the rest `distance` bytes and `bits` bits away. Very close: at most a byte a press and a tenth
// of the bits; close: at most four bytes a press and a fifth of the bits (measured: see
// tools/eval-ir-closest.py).
IrLike ir_raw_like(int presses, int missing, int distance, int bits, int of_bits);

// ---- "find my remote": which remotes of the database have the button that was just heard ----

struct IrCode {
    std::string protocol;
    uint32_t address{0}, command{0};
};
// A code the way ir_decode reports it: address and command cut to what a frame of that protocol
// carries, and an "ext" frame whose second bytes are the inverses of the first named plain NEC.
// The lookup list is written in this form (tools/make-ir-index.py, canonical()).
IrCode ir_canonical(const std::string& protocol, uint32_t address, uint32_t command);
// The codes under which the database may hold a decoded button: its canonical form first; for
// NEC also Pioneer, which is NEC with slightly shorter timings and decodes as NEC here.
std::vector<IrCode> ir_lookup_keys(const IrSignal& s);

// The lookup list (assets/ir/irdb-index.txt, made by tools/make-ir-index.py from Flipper-IRDB).
struct IrIndex {
    struct File {
        std::string path;      // "TVs/Sony/Sony_Bravia.ir"
        int buttons{0};        // all its buttons, raw ones too
    };
    struct Entry {
        uint32_t file{0};
        std::vector<uint16_t> codes;    // places in the group's `commands`
    };
    struct Raw {                        // a raw recording, as ir_raw_read reads it (the same one once per file)
        uint32_t file{0};
        std::string name;               // the button: "Cool_24"
        IrRawRead read;
    };
    struct Group {                      // everything at one protocol + address
        std::vector<uint32_t> commands;
        std::vector<uint32_t> names;    // per command: the name it mostly goes by (into IrIndex::names)
        std::vector<Entry> files;
    };
    std::string commit, date;           // of the database it was made from
    int version{2};                     // 1: a list an older app made, without raw recordings
    int db_files{0};                    // .ir files in that database (the list has those with a button to look up)
    size_t codes{0};
    std::vector<std::string> names;
    std::vector<File> files;
    std::map<std::pair<std::string, uint32_t>, Group> groups;
    std::vector<Raw> raws;              // in the order of their files
};
// False (and `out` empty) if the text is not a lookup list or is damaged anywhere.
bool ir_index_parse(const std::string& text, IrIndex& out);

// Writes a lookup list as the text ir_index_parse reads.
std::string ir_index_write(const IrIndex& ix);
// Makes a lookup list from .ir files (what tools/make-ir-index.py does, for the database a
// device has downloaded): add every file, in the order of their paths, then finish.
class IrIndexMaker {
public:
    void add(const std::string& path, const std::string& text);
    IrIndex finish(const std::string& commit, const std::string& date);

private:
    int seen_{0};
    std::vector<IrIndex::File> files_;
    std::vector<IrIndex::Raw> raws_;
    std::map<std::pair<std::string, uint32_t>, std::map<uint32_t, std::map<uint32_t, std::string>>> groups_;
};
// True for a folder or file name of the database this app will touch: printable ASCII, not
// starting with '.' or '_', no '/', '\\' or '"'.
bool ir_db_name_ok(const std::string& name);

struct IrMatch {
    std::string path;      // in the database
    int buttons{0};        // the file's buttons in all
    int matched{0};        // how many of the pressed buttons it has
    std::string button;    // what the last pressed button it has is usually called: "Power"
                           // (by likeness: the recording nearest to it, "Cool_24")
    IrLike like{IrLike::Exact};
    int distance{0}, bits{0};   // by likeness: bytes and bits away, over all presses
};
// The files that have at least one of `pressed` (decoded buttons): those with all of them first,
// then by how many; among equals the file with more buttons, then by path. `with_all`: how many
// have every one.
std::vector<IrMatch> ir_index_match(const IrIndex& ix, const std::vector<IrSignal>& pressed, int* with_all = nullptr);
// By likeness: the files with a raw recording of one structure with at least one of `presses`.
// First those that have something like every press, then by the bytes (then bits) between each
// press and its nearest recording, summed; two presses that differ should not both fall on one
// recording (that costs a byte). Among equals as above.
std::vector<IrMatch> ir_raw_match(const IrIndex& ix, const std::vector<IrRawRead>& presses, int* with_all = nullptr);

// One press of "find my remote" and the whole search. The rule: a press that decodes is looked
// up code for code, and while any remote has any pressed button that way, that is the answer
// (`closest` false; presses that did not decode count as buttons no remote has). Only when the
// codes find nothing at all are the presses matched by likeness, the decoded ones too.
struct IrPress {
    IrSignal code;          // decoded: protocol, address, command
    bool decoded{false};
    IrRawRead raw;          // always: ir_raw_read of what was heard
};
struct IrFound {
    std::vector<IrMatch> matches;
    int with_all{0};
    bool closest{false};
};
IrFound ir_find(const IrIndex& ix, const std::vector<IrPress>& presses);
// The same search over several lookup lists as if they were one (the app's own list and the
// pieces of each installed pack's, which need not all be in memory at once): add every list,
// then finish. `prefix` goes before the paths of that list's remotes ("@smartir/").
class IrFinder {
public:
    explicit IrFinder(const std::vector<IrPress>& presses);
    void add(const IrIndex& ix, const std::string& prefix = "");
    IrFound finish();

private:
    std::vector<IrSignal> codes_;
    std::vector<IrRawRead> raws_;
    size_t presses_{0};
    IrFound by_code_, by_like_;
};

// ---- extra remotes: packs, listed by a manifest (packs.json, see tools/make-ir-packs.py) ----

struct IrPackFile {
    std::string path;          // under the repository's root: "packs/smartir/smartir.tar.gz"
    long long bytes{0};
    std::string sha256;        // 64 hex digits, lower case
};
struct IrPackInfo {
    std::string id;            // "smartir": the folder it has on the device
    std::string role;          // "extra", or "base": the main database, for "Download all remotes"
    std::string title, description;
    std::string source, source_url, licence;
    std::string version, date;
    int remotes{0}, buttons{0};
    long long download{0}, installed{0};   // bytes
    std::vector<IrPackFile> files;         // today: one .tar.gz
};
// 1 to 24 of a-z, 0-9 and '-', a letter first.
bool ir_pack_id_ok(const std::string& id);
// A file of the repository this app will ask for: relative, parts of letters, digits, '.', '_',
// '-' that do not start with '.', at most 200 long.
bool ir_pack_path_ok(const std::string& path);
// Reads a manifest. False (and `why`) if it is not one; packs that are damaged or of a kind not
// known here are left out, the others kept. Every text is cut down to printable ASCII.
bool ir_manifest_parse(const std::string& text, std::vector<IrPackInfo>& out, std::string* why = nullptr);
// "@smartir/ACs/Hitachi/x.ir" -> "smartir" and "ACs/Hitachi/x.ir" ("@smartir" -> "smartir" and
// ""). False for a path of the main database, or when the pack's name is not one.
bool ir_pack_split(const std::string& path, std::string& id, std::string& rest);

// SHA-256 (FIPS 180-4), for checking what was downloaded against the manifest.
class IrSha256 {
public:
    IrSha256();
    void update(const void* data, size_t n);
    std::string hex();         // ends it: 64 hex digits, lower case

private:
    uint32_t h_[8];
    uint64_t total_{0};
    uint8_t buf_[64];
    size_t fill_{0};
};
std::string ir_sha256_hex(const std::string& data);

#if defined(OPTIC_IR_SELFTEST) || (defined(USE_DESKTOP) && USE_DESKTOP)
// Checks the encoders, decoders and the file format; prints each check, returns the failures.
int ir_self_test();
#endif

// ---- the page's backend ----

// ---- everything off (or on): one press sends every such code there is, each once ----
enum class IrFire { None, Off, On };
// What a button's name says it does: Off ("Off", "Power_off", "PWR OFF", "Standby"), On ("On",
// "Power_on"); a power toggle ("Power", "POWER", "Pwr", "On/Off") is None with `toggle` set.
IrFire ir_fire_kind(const std::string& name, bool& toggle);
// The codes of the lookup list that do `what`: first those named for it, then the power
// toggles (they turn a device that is on off, and one that is off on); each code once, those
// more remotes have first. Only protocols ir_encode knows. Each is named "Brand Button".
std::vector<IrSignal> ir_fire_codes(const IrIndex& ix, IrFire what);
constexpr int kIrFireGapMs = 60;   // the pause after each code, so receivers see separate presses

struct IrRemoteInfo {
    std::string name;
    int buttons{0};
};

struct IrDbEntry {
    std::string name;      // as in the database: "TVs", "Sony", "Sony_Bravia.ir"; an installed pack: "@smartir"
    bool folder{false};
    std::string title;     // a pack: what it is called ("SmartIR"); else empty
};

// A company of the database with every folder of its remotes, one per kind of device
// ("TVs/Sony", "ACs/Sony", "@smartir/ACs/Sony"): the browser can be entered by company too.
struct IrMaker {
    std::string name;                  // as its folders are mostly spelt: "Sony"
    std::vector<std::string> folders;  // main database first (by kind), then the packs
    std::vector<int> remotes;          // per folder: the remotes in it
};
// The companies in these paths of remotes ("Kind/Company/model.ir", "@pack/Kind/Company/..."),
// by name; case, '_' and ' ' do not count ("Mitsubishi_Electric" = "mitsubishi electric"). A
// path with no company folder ("Kind/model.ir") counts for none.
std::vector<IrMaker> ir_makers(const std::vector<std::string>& paths);

// A pack of extra remotes as the page shows it: listed in the manifest, on this device, or both.
struct IrPack {
    std::string id, title, description, source, licence;
    std::string version;       // in the manifest ("" when it is not listed there)
    std::string have;          // the version on this device ("" not installed)
    int remotes{0}, buttons{0};
    long long download{0};     // bytes to fetch
    long long disk{0};         // bytes it takes on the device
};
enum class IrPackJob { None, Downloading, Checking, Unpacking };

enum class IrRec { Idle, Waiting, Caught, Nothing, Failed };
constexpr size_t kIrFindShown = 60;
enum class IrDbJob { None, Downloading, Unpacking, Indexing };
// The whole database, "Download all remotes": from Optic's repository only the .ir files come
// (about 1.2 MB); if that can't be had, GitHub's archive of all of Flipper-IRDB (about 18 MB).
constexpr int kIrDbDownloadMb = 2, kIrDbUpstreamMb = 18;

struct IrState {
    bool demo{false};
    bool scanned{false};             // the lirc devices have been looked for
    std::string tx, rx;              // "lirc1" / "lirc0"; empty: none found
    std::string devices;             // one line: "send: lirc1  receive: lirc0"
    std::vector<IrRemoteInfo> remotes;
    std::string open;                // the remote that is open ("" none)
    std::vector<IrSignal> buttons;   // its buttons
    bool sending{false};
    IrRec rec{IrRec::Idle};
    int rec_left_s{0};               // seconds until it gives up
    IrSignal caught;                 // what was recorded; data = raw timings, always
    bool caught_decoded{false};
    std::string rec_error;
    bool db_busy{false};
    std::string db_path;             // the folder db shows ("" = the device kinds)
    std::vector<IrDbEntry> db;
    std::string db_error;
    bool db_local{false};            // the database is on this device: nothing is asked of GitHub
    int db_count{0};                 // local: its remotes
    IrDbJob db_job{IrDbJob::None};   // "Download all remotes for offline use", as it goes
    long long db_bytes{0};           // downloaded so far
    long long db_total{0};           // of about this many (0: not known yet)
    // extra remotes
    std::vector<IrPack> packs;       // installed ones first, then by title
    bool packs_busy{false};          // the manifest is being fetched
    bool packs_listed{false};        // a manifest was read (else `packs` has only what is installed)
    std::string packs_error;         // why it could not be ("Can't reach GitHub"); what is installed shows all the same
    int packs_installed{0};
    IrPackJob pack_job{IrPackJob::None};
    std::string pack_job_id;         // the pack that is being installed
    long long pack_bytes{0}, pack_total{0};
    // find my remote
    std::vector<IrSignal> find_pressed;   // the buttons heard so far (raw: one that did not decode)
    bool find_closest{false};        // the candidates are by likeness, not code for code
    int find_bits{0};                // by likeness: how many bits the last press has (an air conditioner's: a hundred and more)
    bool find_faded{false};          // the last press faded as it went on: only its start could be compared
    bool find_busy{false};           // the press is being looked up (with packs installed that takes a moment): `find` is not there yet
    std::vector<IrMatch> find;            // the best candidates, best first (at most kIrFindShown)
    int find_total{0};               // candidates in all
    int find_all{0};                 // those that have every pressed button
    int find_listed{0};              // remotes in the lookup list
    std::string find_error;          // "The lookup list is missing"
    // everything off / on: which, how far it is, what went last ("Sony Power")
    IrFire fire{IrFire::None};
    int fire_done{0}, fire_total{0};
    std::string fire_now;
    std::string note;                // the last action's outcome, one line
    uint32_t note_id{0};             // goes up with every new note
    uint32_t saved_id{0};            // goes up when a database file was saved (and opened)
    uint32_t gen{0};                 // goes up whenever anything above may have changed
};

class Ir {
public:
    virtual ~Ir() = default;
    virtual IrState state() = 0;                          // the last snapshot (a copy: lists, buttons and all)
    // state().gen without the copy: what a page asks on every tick, to fetch the snapshot and
    // draw again only when this has moved.
    virtual uint32_t generation() = 0;
    virtual void open(const std::string& remote) = 0;     // "" closes
    virtual void send(int button) = 0;                    // of the open remote
    virtual void delete_button(int button) = 0;
    virtual void delete_remote(const std::string& remote) = 0;
    virtual bool exists(const std::string& remote) = 0;
    virtual void record_start() = 0;                      // wait (30 s) for one button
    virtual void record_cancel() = 0;
    // Adds what was caught to `remote` (made if new) as `button`, and opens that remote.
    virtual void record_keep(const std::string& remote, const std::string& button, bool as_raw) = 0;
    virtual void db_list(const std::string& path) = 0;    // a folder of the online database
    virtual void db_fetch(const std::string& path) = 0;   // a file: saved as a remote and opened
    // Every company of the database and the installed packs (from the lookup list and the
    // packs' folders; nothing is asked of GitHub), by name. Made once, again when packs change.
    virtual std::vector<IrMaker> db_makers() = 0;
    // The whole database onto this device (one download; only the .ir files are kept). While
    // it is there, db_list and db_fetch read it and nothing is asked of GitHub.
    virtual void db_download() = 0;
    virtual void db_download_cancel() = 0;
    virtual void db_remove() = 0;
    // Extra remotes. packs_refresh reads the manifest (from the network when the copy kept here
    // is older than ten minutes, or `force`) and what is installed; pack_install downloads a
    // pack, checks it against the manifest's sha256 and puts it in place of an older one
    // (pack_cancel stops it, nothing is changed); pack_remove takes it off the device. While a
    // pack is installed, db_list("") shows it beside the main database's kinds, db_list and
    // db_fetch take its paths ("@smartir/ACs/..."), and find my remote looks in it too.
    virtual void packs_refresh(bool force = false) = 0;
    virtual void pack_install(const std::string& id) = 0;
    virtual void pack_cancel() = 0;
    virtual void pack_remove(const std::string& id) = 0;
    // Find my remote: find_start forgets the buttons pressed so far (find_error says if the lookup
    // list can't be read); after record_start has caught a button, find_add takes it into the
    // search (the caught button stays, so it can still be kept the normal way). The candidates
    // are there when find_add returns, or, while find_busy says so, a moment later.
    virtual void find_start() = 0;
    virtual void find_add() = 0;
    // Everything off (or on): the matching buttons of the saved remotes, then every matching
    // code of the lookup list (ir_fire_codes), each once, one after another until done or
    // fire_cancel. State: fire, fire_done of fire_total, fire_now.
    virtual void fire(IrFire what) = 0;
    virtual void fire_cancel() = 0;
};

// `asset_roots`: where the app's assets may be (the lookup list is ir/irdb-index.txt in one of
// them).
std::unique_ptr<Ir> make_ir(const std::vector<std::string>& asset_roots = {});

}  // namespace velvet

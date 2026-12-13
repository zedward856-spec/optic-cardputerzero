#include "ir.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <mutex>
#include <sstream>
#include <tuple>
#include <utility>

#include "json_lite.h"

namespace velvet {
namespace {

// ================================================================ protocols
// Timings and frame layouts are the ones Flipper Zero's firmware uses, read from
// flipperdevices/flipperzero-firmware, lib/infrared/encoder_decoder/:
//   nec/infrared_protocol_nec_i.h, nec/infrared_encoder_nec.c, nec/infrared_decoder_nec.c
//   samsung/infrared_protocol_samsung_i.h, samsung/infrared_encoder_samsung.c
//   sirc/infrared_protocol_sirc_i.h, sirc/infrared_encoder_sirc.c
//   rc5/infrared_protocol_rc5_i.h, rc5/infrared_encoder_rc5.c, rc5/infrared_decoder_rc5.c
//   rc6/infrared_protocol_rc6_i.h, rc6/infrared_encoder_rc6.c, rc6/infrared_decoder_rc6.c
//   kaseikyo/infrared_protocol_kaseikyo_i.h, kaseikyo/infrared_encoder_kaseikyo.c
//   rca/infrared_protocol_rca_i.h, rca/infrared_encoder_rca.c
//   pioneer/infrared_protocol_pioneer_i.h, pioneer/infrared_encoder_pioneer.c
// Only the numbers and the bit layouts come from there (so a .ir file means the same thing
// here as on a Flipper); the code below is written for this app.

// Pulse-distance protocols: a long start mark and space, then one short mark per bit followed
// by a short (0) or long (1) space, least significant bit first, and a closing mark.
struct Pdm {
    uint32_t pre_mark, pre_space, bit_mark, space0, space1;
};
constexpr Pdm kNec{9000, 4500, 560, 560, 1690};
constexpr Pdm kSamsung{4500, 4500, 550, 550, 1650};
constexpr Pdm kKaseikyo{8 * 432, 4 * 432, 432, 432, 3 * 432};
constexpr Pdm kRca{4000, 4000, 500, 1000, 2000};
constexpr Pdm kPioneer{8500, 4225, 500, 500, 1500};
constexpr uint32_t kPioneerGap = 500 + 26000;   // the 33rd (zero) bit's space, then the silence
constexpr uint32_t kSircPreMark = 2400, kSircUnit = 600, kSircPeriod = 45000;
constexpr int kSircFrames = 3;                  // a Sony set wants the frame three times
constexpr uint32_t kRc5Half = 889;              // half a bit
constexpr uint32_t kRc6PreMark = 2666, kRc6PreSpace = 889, kRc6Half = 444;

// Collects marks and spaces; neighbours of the same kind merge, a leading space is dropped.
struct Wave {
    std::vector<uint32_t> v;
    bool last_mark{false};
    void add(bool mark, uint32_t us) {
        if (!us) return;
        if (v.empty()) {
            if (!mark) return;
            v.push_back(us);
        } else if (mark == last_mark) {
            v.back() += us;
            return;
        } else {
            v.push_back(us);
        }
        last_mark = mark;
    }
    void mark(uint32_t us) { add(true, us); }
    void space(uint32_t us) { add(false, us); }
    uint32_t total() const {
        uint32_t s = 0;
        for (uint32_t d : v) s += d;
        return s;
    }
    std::vector<uint32_t> done() {
        if (!v.empty() && !last_mark) v.pop_back();   // what is sent ends with a mark
        return v;
    }
};

void pdm_frame(Wave& w, const Pdm& p, uint64_t bits, int n) {
    w.mark(p.pre_mark);
    w.space(p.pre_space);
    for (int i = 0; i < n; ++i) {
        w.mark(p.bit_mark);
        w.space((bits >> i) & 1 ? p.space1 : p.space0);
    }
    w.mark(p.bit_mark);
}

// A received mark is often a little long and the space after it as much too short.
bool near(uint32_t v, uint32_t ref, uint32_t min_tol = 150) {
    const uint32_t tol = std::max(ref / 4, min_tol);
    return v + tol >= ref && v <= ref + tol;
}

// Reads the first frame of a pulse-distance signal. False if it does not fit `p`.
bool pdm_decode(const std::vector<uint32_t>& t, const Pdm& p, uint64_t& bits, int& n) {
    bits = 0;
    n = 0;
    if (t.size() < 4 || !near(t[0], p.pre_mark) || !near(t[1], p.pre_space)) return false;
    for (size_t i = 2;; i += 2) {
        if (i >= t.size() || !near(t[i], p.bit_mark, 220)) return false;
        if (i + 1 >= t.size() || t[i + 1] > p.space1 * 2 + 1000) break;   // that was the closing mark
        const uint32_t s = t[i + 1];
        const bool one = (s > p.space1 ? s - p.space1 : p.space1 - s) < (s > p.space0 ? s - p.space0 : p.space0 - s);
        if (!near(s, one ? p.space1 : p.space0) || n >= 64) return false;
        if (one) bits |= uint64_t{1} << n;
        ++n;
    }
    return n > 0;
}

uint8_t byte_of(uint64_t bits, int i) { return static_cast<uint8_t>(bits >> (8 * i)); }

uint64_t kaseikyo_bits(uint32_t address, uint32_t command) {
    // address: id (2 bits) << 24 | vendor (16) << 8 | genre1 (4) << 4 | genre2 (4); command: 10 bits
    const uint8_t id = (address >> 24) & 3, genre1 = (address >> 4) & 0xF, genre2 = address & 0xF;
    const uint16_t vendor = (address >> 8) & 0xFFFF;
    uint8_t d[6];
    d[0] = static_cast<uint8_t>(vendor & 0xFF);
    d[1] = static_cast<uint8_t>(vendor >> 8);
    uint8_t vp = d[0] ^ d[1];
    vp = (vp & 0xF) ^ (vp >> 4);
    d[2] = static_cast<uint8_t>((vp & 0xF) | (genre1 << 4));
    d[3] = static_cast<uint8_t>((genre2 & 0xF) | ((command & 0xF) << 4));
    d[4] = static_cast<uint8_t>((id << 6) | ((command >> 4) & 0x3F));
    d[5] = d[2] ^ d[3] ^ d[4];
    uint64_t bits = 0;
    for (int i = 0; i < 6; ++i) bits |= uint64_t{d[i]} << (8 * i);
    return bits;
}

// Manchester helpers: the signal as a row of half-bit levels (1 = mark).
// Each timing from t[start] on must be 1..max_k halves long; a longer space ends the frame.
bool to_halves(const std::vector<uint32_t>& t, size_t start, uint32_t half, uint32_t max_k, std::vector<uint8_t>& lv) {
    for (size_t i = start; i < t.size(); ++i) {
        const bool mark = (i % 2) == 0;
        const uint32_t d = t[i];
        if (!mark && d > half * (max_k + 1)) break;
        const uint32_t k = (d + half / 2) / half;
        const uint32_t fit = k * half;
        if (k < 1 || k > max_k || (d > fit ? d - fit : fit - d) > half * 2 / 5) return false;
        for (uint32_t j = 0; j < k; ++j) lv.push_back(mark ? 1 : 0);
    }
    return true;
}

bool decode_sirc(const std::vector<uint32_t>& t, IrSignal& out) {
    if (t.size() < 4 || !near(t[0], kSircPreMark) || !near(t[1], kSircUnit)) return false;
    uint32_t bits = 0;
    int n = 0;
    for (size_t i = 2; i < t.size(); i += 2) {
        const bool one = near(t[i], 2 * kSircUnit);
        if (!one && !near(t[i], kSircUnit)) return false;
        if (n >= 20) return false;
        if (one) bits |= 1u << n;
        ++n;
        if (i + 1 >= t.size() || t[i + 1] > 2000) break;   // the gap before the frame comes again
        if (!near(t[i + 1], kSircUnit)) return false;
    }
    if (n != 12 && n != 15 && n != 20) return false;
    out.protocol = n == 12 ? "SIRC" : n == 15 ? "SIRC15" : "SIRC20";
    out.command = bits & 0x7F;
    out.address = bits >> 7;
    return true;
}

bool decode_rc5(const std::vector<uint32_t>& t, IrSignal& out) {
    // 14 bits: start (1), field (1: RC5, 0: RC5X), toggle, 5 address, 6 command, each most
    // significant first. A one is space-then-mark, so the first start bit shows only its mark.
    std::vector<uint8_t> lv{0};
    if (!to_halves(t, 0, kRc5Half, 2, lv) || lv.size() > 28 || lv.size() < 26) return false;
    lv.resize(28, 0);
    uint32_t bits = 0;   // bit 13 = first sent
    for (int i = 0; i < 14; ++i) {
        if (lv[2 * i] == lv[2 * i + 1]) return false;
        bits = (bits << 1) | (lv[2 * i + 1] ? 1u : 0u);
    }
    if (!(bits & 0x2000)) return false;
    out.protocol = (bits & 0x1000) ? "RC5" : "RC5X";
    out.address = (bits >> 6) & 0x1F;
    out.command = bits & 0x3F;
    return true;
}

bool decode_rc6(const std::vector<uint32_t>& t, IrSignal& out) {
    // Mode 0: leader, start bit (1), three mode bits (000), a double-width toggle bit, 8 address
    // and 8 command bits, most significant first. A one is mark-then-space.
    if (t.size() < 8 || !near(t[0], kRc6PreMark) || !near(t[1], kRc6PreSpace)) return false;
    std::vector<uint8_t> lv;
    if (!to_halves(t, 2, kRc6Half, 3, lv) || lv.size() > 44 || lv.size() < 40) return false;
    lv.resize(44, 0);
    if (!(lv[0] == 1 && lv[1] == 0)) return false;
    for (int i = 1; i <= 3; ++i)
        if (!(lv[2 * i] == 0 && lv[2 * i + 1] == 1)) return false;
    if (!(lv[8] == lv[9] && lv[10] == lv[11] && lv[8] != lv[10])) return false;
    uint32_t bits = 0;
    for (int i = 0; i < 16; ++i) {
        const uint8_t a = lv[12 + 2 * i], b = lv[13 + 2 * i];
        if (a == b) return false;
        bits = (bits << 1) | (a ? 1u : 0u);
    }
    out.protocol = "RC6";
    out.address = bits >> 8;
    out.command = bits & 0xFF;
    return true;
}

std::string trim(std::string s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.pop_back();
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
    return s.substr(i);
}

// "04 00 00 00": up to four bytes, the least significant first.
uint32_t parse_hex_le(const std::string& s) {
    uint32_t v = 0;
    int n = 0;
    std::istringstream in(s);
    std::string b;
    while (n < 4 && in >> b) {
        v |= static_cast<uint32_t>(std::strtoul(b.c_str(), nullptr, 16) & 0xFF) << (8 * n);
        ++n;
    }
    return v;
}

std::string hex_le(uint32_t v) {
    char buf[16];
    std::snprintf(buf, sizeof buf, "%02X %02X %02X %02X", v & 0xFF, (v >> 8) & 0xFF, (v >> 16) & 0xFF, (v >> 24) & 0xFF);
    return buf;
}

// One real file from the online database (Flipper-IRDB, TVs/Sony/SonyTV.ir), shortened to
// seven of its thirteen buttons: what the self-test parses and what the demo "downloads".
const char kSonyTvFile[] =
    "Filetype: IR signals file\nVersion: 1\n"
    "# \nname: On_off\ntype: parsed\nprotocol: SIRC\naddress: 01 00 00 00\ncommand: 15 00 00 00\n"
    "# \nname: Netflix\ntype: parsed\nprotocol: SIRC15\naddress: 1A 00 00 00\ncommand: 7C 00 00 00\n"
    "# \nname: Up\ntype: parsed\nprotocol: SIRC\naddress: 01 00 00 00\ncommand: 74 00 00 00\n"
    "# \nname: Down\ntype: parsed\nprotocol: SIRC\naddress: 01 00 00 00\ncommand: 75 00 00 00\n"
    "# \nname: Ok\ntype: parsed\nprotocol: SIRC\naddress: 01 00 00 00\ncommand: 65 00 00 00\n"
    "# \nname: Back\ntype: parsed\nprotocol: SIRC15\naddress: 97 00 00 00\ncommand: 23 00 00 00\n"
    "# \nname: Vol_up\ntype: parsed\nprotocol: SIRC\naddress: 01 00 00 00\ncommand: 12 00 00 00\n";


// A small made-up corner of the database (seven LG remotes at NEC address 04, a Sony one): the
// demo's lookup list and what the self-test ranks.
std::vector<std::pair<std::string, std::string>> demo_db_files() {
    struct Spec {
        const char* path;
        std::vector<std::pair<const char*, uint32_t>> buttons;
        int digits;   // plus this many number buttons
    };
    const std::vector<Spec> specs = {
        {"Monitors/LG/LG_27GR95QE.ir", {{"Power", 0x08}, {"Input", 0x0B}, {"Menu", 0x43}}, 0},
        {"Projectors/LG/LG_PH550.ir", {{"Power", 0x08}, {"Vol_up", 0x02}, {"Vol_dn", 0x03}, {"Keystone", 0x5E}}, 0},
        {"SoundBars/LG/LG_SK8.ir", {{"Vol_up", 0x02}, {"Vol_dn", 0x03}, {"Mute", 0x09}}, 0},
        {"TVs/LG/LG.ir", {{"POWER", 0x08}, {"Vol_up", 0x02}, {"Vol_dn", 0x03}, {"Mute", 0x09}, {"Input", 0x0B}}, 0},
        {"TVs/LG/LG_32LN5406.ir", {{"Power", 0x08}, {"Vol_up", 0x02}, {"Vol_dn", 0x03}, {"Mute", 0x09}, {"Input", 0x0B}, {"Sleep", 0x1A}}, 10},
        {"TVs/LG/LG_AKB75095308.ir", {{"Power", 0x08}, {"Vol_up", 0x02}, {"Vol_dn", 0x03}, {"Mute", 0x09}, {"Input", 0x0B}, {"Home", 0x7C}, {"Netflix", 0x56}}, 10},
        {"TVs/LG/LG_webOS_Magic.ir", {{"Power", 0x08}, {"Vol_up", 0x02}, {"Vol_dn", 0x03}, {"Home", 0x7C}, {"Back", 0x28}}, 0},
    };
    std::vector<std::pair<std::string, std::string>> files;
    for (const Spec& sp : specs) {
        std::vector<IrSignal> b;
        auto add = [&](const std::string& name, uint32_t command) {
            IrSignal s;
            s.name = name;
            s.protocol = "NEC";
            s.address = 0x04;
            s.command = command;
            b.push_back(s);
        };
        for (const auto& kv : sp.buttons) add(kv.first, kv.second);
        for (int d = 0; d < sp.digits; ++d) add(std::to_string(d), 0x10 + static_cast<uint32_t>(d));
        files.emplace_back(sp.path, ir_file_write(b));
    }
    files.emplace_back("TVs/Sony/SonyTV.ir", kSonyTvFile);
    return files;
}

// A made-up air conditioner's signal, built the way Panasonic's are: a header, 8 bytes that never
// change, a gap, the header again and 19 bytes of state that end in their sum.
std::vector<uint32_t> demo_ac(uint8_t model, uint8_t mode, uint8_t degrees, uint8_t fan) {
    const uint8_t first[8] = {0x02, 0x20, 0xE0, 0x04, 0x00, 0x00, 0x00, 0x06};
    uint8_t state[19] = {0x02, 0x20, 0xE0, 0x04, 0x00, mode, static_cast<uint8_t>(degrees * 2), 0x80, fan, 0x00, 0x00, 0x06, 0x60, 0x00, 0x00, 0x80, 0x00, model, 0};
    for (int i = 0; i < 18; ++i) state[18] = static_cast<uint8_t>(state[18] + state[i]);
    std::vector<uint32_t> t;
    auto frame = [&](const uint8_t* b, int n) {
        t.push_back(3500);
        t.push_back(1750);
        for (int i = 0; i < n * 8; ++i) {
            t.push_back(435);
            t.push_back((b[i / 8] >> (i % 8)) & 1 ? 1300 : 435);
        }
        t.push_back(435);
    };
    frame(first, 8);
    t.push_back(10000);
    frame(state, 19);
    return t;
}

// The demo's air conditioners: three of one make (two of them all but the same), one of another.
std::vector<std::pair<std::string, std::string>> demo_ac_files() {
    struct State {
        const char* name;
        uint8_t mode, degrees, fan;
    };
    const std::vector<State> states = {{"Off", 0x30, 24, 0xAF}, {"Cool_24", 0x31, 24, 0xAF}, {"Cool_26", 0x31, 26, 0xAF}, {"Cool_26_low", 0x31, 26, 0x3F},
                                       {"Heat_22", 0x41, 22, 0xAF}, {"Dry_24", 0x21, 24, 0xAF}, {"Fan_high", 0x61, 27, 0x7F}};
    std::vector<std::pair<std::string, std::string>> files;
    auto add = [&](const char* path, uint8_t model, size_t count, uint32_t stretch) {
        std::vector<IrSignal> b;
        for (size_t i = 0; i < count && i < states.size(); ++i) {
            IrSignal s;
            s.name = states[i].name;
            s.raw = true;
            s.data = demo_ac(model, states[i].mode, states[i].degrees, states[i].fan);
            if (stretch != 100) {   // another make: the same idea, slower, and other bytes
                for (uint32_t& d : s.data) d = d * stretch / 100;
                for (size_t k = 2 + 2 * 8; k < 2 + 2 * 56; k += 2) s.data[k + 1] = s.data[k + 1] > 800 ? 435 * stretch / 100 : 1300 * stretch / 100;
            }
            b.push_back(std::move(s));
        }
        files.emplace_back(path, ir_file_write(b));
    };
    add("ACs/Daikin/Daikin_ARC480A53.ir", 0x21, 4, 104);
    add("ACs/Panasonic/Panasonic_A75C4187.ir", 0x00, 7, 100);
    add("ACs/Panasonic/Panasonic_CS-E9HKR.ir", 0x02, 6, 100);
    add("ACs/Panasonic/Panasonic_CWA75C4179.ir", 0x89, 5, 100);
    return files;
}

IrIndex demo_index() {
    IrIndexMaker maker;
    std::vector<std::pair<std::string, std::string>> files = demo_db_files();
    for (const auto& f : demo_ac_files()) files.push_back(f);
    std::sort(files.begin(), files.end());
    for (const auto& f : files) maker.add(f.first, f.second);
    return maker.finish("demo", "demo");
}

}  // namespace

// ================================================================ encode / decode
bool ir_can_send(const std::string& p) {
    for (const char* k : {"NEC", "NECext", "NEC42", "NEC42ext", "Samsung32", "SIRC", "SIRC15", "SIRC20", "RC5", "RC5X",
                          "RC6", "Kaseikyo", "RCA", "Pioneer"})
        if (p == k) return true;
    return false;
}

bool ir_encode(const IrSignal& s, std::vector<uint32_t>& out, uint32_t& carrier_hz, float& duty, std::string* why,
               bool toggle) {
    out.clear();
    carrier_hz = 38000;
    duty = 0.33f;
    Wave w;
    if (s.raw) {
        carrier_hz = s.frequency >= 20000 && s.frequency <= 500000 ? s.frequency : 38000;
        duty = s.duty > 0.01f && s.duty < 0.99f ? s.duty : 0.33f;
        for (size_t i = 0; i < s.data.size(); ++i) w.add(i % 2 == 0, s.data[i]);
        out = w.done();
        if (out.empty() && why) *why = "Nothing in this button to send";
        return !out.empty();
    }
    const std::string& p = s.protocol;
    const uint32_t a = s.address, c = s.command;
    if (p == "NEC") {
        pdm_frame(w, kNec, (a & 0xFF) | ((~a & 0xFF) << 8) | ((c & 0xFF) << 16) | ((~c & 0xFFu) << 24), 32);
    } else if (p == "NECext") {
        pdm_frame(w, kNec, (a & 0xFFFF) | ((c & 0xFFFF) << 16), 32);
    } else if (p == "NEC42") {   // 13 address bits, their inverse, 8 command bits, their inverse
        pdm_frame(w, kNec,
                  uint64_t{a & 0x1FFF} | (uint64_t{~a & 0x1FFF} << 13) | (uint64_t{c & 0xFF} << 26) | (uint64_t{~c & 0xFF} << 34), 42);
    } else if (p == "NEC42ext") {
        pdm_frame(w, kNec, uint64_t{a & 0x3FFFFFF} | (uint64_t{c & 0xFFFF} << 26), 42);
    } else if (p == "Samsung32") {
        pdm_frame(w, kSamsung, (a & 0xFF) | ((a & 0xFF) << 8) | ((c & 0xFF) << 16) | ((~c & 0xFFu) << 24), 32);
    } else if (p == "Kaseikyo") {
        pdm_frame(w, kKaseikyo, kaseikyo_bits(a, c), 48);
    } else if (p == "RCA") {     // 4 address bits, 8 command bits, then both inverted
        pdm_frame(w, kRca, (a & 0xF) | ((c & 0xFF) << 4) | ((~a & 0xF) << 12) | ((~c & 0xFFu) << 16), 24);
    } else if (p == "Pioneer") { // the frame twice, 40 kHz
        carrier_hz = 40000;
        const uint64_t bits = (a & 0xFF) | ((~a & 0xFF) << 8) | ((c & 0xFF) << 16) | ((~c & 0xFFu) << 24);
        pdm_frame(w, kPioneer, bits, 32);
        w.space(kPioneerGap);
        pdm_frame(w, kPioneer, bits, 32);
    } else if (p == "SIRC" || p == "SIRC15" || p == "SIRC20") {
        carrier_hz = 40000;
        const int n = p == "SIRC" ? 12 : p == "SIRC15" ? 15 : 20;
        const uint32_t bits = (c & 0x7F) | ((a & (n == 12 ? 0x1Fu : n == 15 ? 0xFFu : 0x1FFFu)) << 7);
        for (int f = 0; f < kSircFrames; ++f) {
            const uint32_t before = w.total();
            w.mark(kSircPreMark);
            w.space(kSircUnit);
            for (int i = 0; i < n; ++i) {
                w.mark((bits >> i) & 1 ? 2 * kSircUnit : kSircUnit);
                if (i + 1 < n) w.space(kSircUnit);
            }
            if (f + 1 < kSircFrames) w.space(kSircPeriod - (w.total() - before));
        }
    } else if (p == "RC5" || p == "RC5X") {
        carrier_hz = 36000;
        const uint32_t bits = (1u << 13) | (p == "RC5" ? 1u << 12 : 0u) | (toggle ? 1u << 11 : 0u) | ((a & 0x1F) << 6) | (c & 0x3F);
        for (int i = 13; i >= 0; --i) {
            const bool one = (bits >> i) & 1;
            w.add(!one, kRc5Half);
            w.add(one, kRc5Half);
        }
    } else if (p == "RC6") {
        carrier_hz = 36000;
        w.mark(kRc6PreMark);
        w.space(kRc6PreSpace);
        auto bit = [&](bool one, uint32_t half) {
            w.add(one, half);
            w.add(!one, half);
        };
        bit(true, kRc6Half);                                     // start
        for (int i = 0; i < 3; ++i) bit(false, kRc6Half);        // mode 0
        bit(toggle, 2 * kRc6Half);
        for (int i = 7; i >= 0; --i) bit((a >> i) & 1, kRc6Half);
        for (int i = 7; i >= 0; --i) bit((c >> i) & 1, kRc6Half);
    } else {
        if (why) *why = "Can't send this one (protocol " + (p.empty() ? std::string("?") : p.substr(0, 8)) + ")";
        return false;
    }
    out = w.done();
    return true;
}

bool ir_decode(const std::vector<uint32_t>& t, IrSignal& out) {
    uint64_t bits = 0;
    int n = 0;
    if (pdm_decode(t, kNec, bits, n)) {
        if (n == 32) {
            const uint8_t a = byte_of(bits, 0), ai = byte_of(bits, 1), c = byte_of(bits, 2), ci = byte_of(bits, 3);
            if (a == static_cast<uint8_t>(~ai) && c == static_cast<uint8_t>(~ci)) {
                out.protocol = "NEC";
                out.address = a;
                out.command = c;
            } else {
                out.protocol = "NECext";
                out.address = a | (uint32_t{ai} << 8);
                out.command = c | (uint32_t{ci} << 8);
            }
            return true;
        }
        if (n == 42) {
            const uint32_t a = bits & 0x1FFF, ai = (bits >> 13) & 0x1FFF, c = (bits >> 26) & 0xFF, ci = (bits >> 34) & 0xFF;
            if (a == (~ai & 0x1FFF) && c == (~ci & 0xFF)) {
                out.protocol = "NEC42";
                out.address = a;
                out.command = c;
            } else {
                out.protocol = "NEC42ext";
                out.address = a | (ai << 13);
                out.command = c | (ci << 8);
            }
            return true;
        }
    }
    if (pdm_decode(t, kSamsung, bits, n) && n == 32 && byte_of(bits, 0) == byte_of(bits, 1) &&
        byte_of(bits, 2) == static_cast<uint8_t>(~byte_of(bits, 3))) {
        out.protocol = "Samsung32";
        out.address = byte_of(bits, 0);
        out.command = byte_of(bits, 2);
        return true;
    }
    if (pdm_decode(t, kKaseikyo, bits, n) && n == 48) {
        const uint8_t d0 = byte_of(bits, 0), d1 = byte_of(bits, 1), d2 = byte_of(bits, 2), d3 = byte_of(bits, 3),
                      d4 = byte_of(bits, 4), d5 = byte_of(bits, 5);
        uint8_t vp = d0 ^ d1;
        vp = (vp & 0xF) ^ (vp >> 4);
        if (d5 == (d2 ^ d3 ^ d4) && (d2 & 0xF) == vp) {
            out.protocol = "Kaseikyo";
            out.address = (uint32_t{d4} >> 6 << 24) | (uint32_t{d1} << 16) | (uint32_t{d0} << 8) | (uint32_t{d2} >> 4 << 4) | (d3 & 0xFu);
            out.command = (uint32_t{d3} >> 4) | ((d4 & 0x3Fu) << 4);
            return true;
        }
    }
    if (pdm_decode(t, kRca, bits, n) && n == 24) {
        const uint32_t a = bits & 0xF, c = (bits >> 4) & 0xFF, ai = (bits >> 12) & 0xF, ci = (bits >> 16) & 0xFF;
        if (a == (~ai & 0xF) && c == (~ci & 0xFF)) {
            out.protocol = "RCA";
            out.address = a;
            out.command = c;
            return true;
        }
    }
    return decode_sirc(t, out) || decode_rc6(t, out) || decode_rc5(t, out);
}

std::string ir_describe(const IrSignal& s) {
    char buf[64];
    if (s.raw) std::snprintf(buf, sizeof buf, "raw, %zu pulses", (s.data.size() + 1) / 2);
    else std::snprintf(buf, sizeof buf, "%.10s %02X %02X", s.protocol.c_str(), s.address, s.command);
    return buf;
}

// ================================================================ the .ir file format
std::string ir_file_write(const std::vector<IrSignal>& signals, bool library) {
    std::string out = library ? "Filetype: IR library file\nVersion: 1\n" : "Filetype: IR signals file\nVersion: 1\n";
    char buf[64];
    for (const IrSignal& s : signals) {
        out += "#\nname: " + s.name + "\n";
        if (s.raw) {
            std::snprintf(buf, sizeof buf, "type: raw\nfrequency: %u\nduty_cycle: %.6f\ndata:", s.frequency,
                          static_cast<double>(s.duty));
            out += buf;
            for (uint32_t d : s.data) {
                std::snprintf(buf, sizeof buf, " %u", d);
                out += buf;
            }
            out += "\n";
        } else {
            out += "type: parsed\nprotocol: " + s.protocol + "\naddress: " + hex_le(s.address) + "\ncommand: " +
                   hex_le(s.command) + "\n";
        }
    }
    return out;
}

bool ir_file_parse(const std::string& text, std::vector<IrSignal>& out) {
    out.clear();
    bool header = false, have = false, typed = false;
    IrSignal cur;
    auto flush = [&] {
        if (have && typed && !cur.name.empty() && (cur.raw ? !cur.data.empty() : !cur.protocol.empty())) out.push_back(cur);
        cur = IrSignal{};
        have = typed = false;
    };
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        const size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        const std::string key = trim(line.substr(0, colon)), val = trim(line.substr(colon + 1));
        if (key == "Filetype") header = val.compare(0, 2, "IR") == 0;
        else if (key == "name") { flush(); cur.name = val.substr(0, 40); have = true; }
        else if (!have) continue;
        else if (key == "type") { cur.raw = val == "raw"; typed = cur.raw || val == "parsed"; }
        else if (key == "protocol") cur.protocol = val.substr(0, 24);
        else if (key == "address") cur.address = parse_hex_le(val);
        else if (key == "command") cur.command = parse_hex_le(val);
        else if (key == "frequency") cur.frequency = static_cast<uint32_t>(std::strtoul(val.c_str(), nullptr, 10));
        else if (key == "duty_cycle") cur.duty = static_cast<float>(std::strtod(val.c_str(), nullptr));
        else if (key == "data") {
            const char* p = val.c_str();
            char* e = nullptr;
            while (cur.data.size() < 8192) {
                const unsigned long d = std::strtoul(p, &e, 10);
                if (e == p) break;
                cur.data.push_back(static_cast<uint32_t>(std::min<unsigned long>(d, 0x00FFFFFF)));
                p = e;
            }
        }
    }
    flush();
    return header;
}

std::string ir_safe_name(const std::string& s) {
    std::string r;
    for (char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        if (std::isalnum(c) || c == ' ' || c == '_' || c == '-' || (c == '.' && !r.empty())) r += ch;
    }
    r = trim(r);
    if (r.size() > 28) r = trim(r.substr(0, 28));
    while (!r.empty() && r.back() == '.') r.pop_back();
    return r;
}

std::vector<std::vector<uint32_t>> ir_split_for_lirc(const std::vector<uint32_t>& t, std::vector<uint32_t>& gaps,
                                                     uint32_t max_us, size_t max_count) {
    std::vector<std::vector<uint32_t>> pieces;
    gaps.clear();
    const size_t n = t.size();
    size_t start = 0;
    while (start < n) {
        uint64_t sum = 0;
        size_t i = start;
        for (; i < n; ++i) {
            if (sum + t[i] > max_us || i - start + 1 > max_count) break;
            sum += t[i];
        }
        if (i >= n) {
            std::vector<uint32_t> piece(t.begin() + static_cast<std::ptrdiff_t>(start), t.end());
            if (piece.size() % 2 == 0) piece.pop_back();   // never ends with a space
            pieces.push_back(piece);
            gaps.push_back(0);
            break;
        }
        size_t cut = 0;   // the longest space up to where it stopped fitting
        for (size_t j = start + 1; j <= i; j += 2)
            if (!cut || t[j] >= t[cut]) cut = j;
        if (!cut) {       // one pulse longer than a whole write may be: clipped
            pieces.push_back({std::min(t[start], max_us)});
            gaps.push_back(start + 1 < n ? t[start + 1] : 0);
            start += 2;
            continue;
        }
        pieces.emplace_back(t.begin() + static_cast<std::ptrdiff_t>(start), t.begin() + static_cast<std::ptrdiff_t>(cut));
        gaps.push_back(t[cut]);
        start = cut + 1;
    }
    return pieces;
}

// ================================================================ the lookup list
namespace {
struct Width {
    const char* protocol;
    int address, command;   // bits a frame carries
};
constexpr Width kWidths[] = {{"NEC", 8, 8},     {"NECext", 16, 16}, {"NEC42", 13, 8}, {"NEC42ext", 26, 16}, {"Samsung32", 8, 8},
                             {"SIRC", 5, 7},    {"SIRC15", 8, 7},   {"SIRC20", 13, 7}, {"RC5", 5, 6},        {"RC5X", 5, 6},
                             {"RC6", 8, 8},     {"Kaseikyo", 26, 10}, {"RCA", 4, 8},   {"Pioneer", 8, 8}};
constexpr size_t kIndexNameMax = 20, kIndexMaxItems = 200000;
const char kDigits62[] = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";

std::string b62(uint32_t n) {
    std::string s;
    do {
        s.insert(s.begin(), kDigits62[n % 62]);
        n /= 62;
    } while (n);
    return s;
}

bool un62(const char* p, const char* end, uint32_t& v) {
    if (p == end || end - p > 5) return false;
    v = 0;
    for (; p != end; ++p) {
        const char* d = static_cast<const char*>(std::memchr(kDigits62, *p, 62));
        if (!d) return false;
        v = v * 62 + static_cast<uint32_t>(d - kDigits62);
    }
    return true;
}

bool unhex(const char* p, const char* end, uint32_t& v) {
    if (p == end || end - p > 8) return false;
    v = 0;
    for (; p != end; ++p) {
        const int c = *p;
        if (c >= '0' && c <= '9') v = v * 16 + static_cast<uint32_t>(c - '0');
        else if (c >= 'a' && c <= 'f') v = v * 16 + static_cast<uint32_t>(c - 'a' + 10);
        else return false;
    }
    return true;
}

bool undec(const std::string& s, int& v) {
    if (s.empty() || s.size() > 7) return false;
    v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + (c - '0');
    }
    return true;
}

std::vector<std::string> words(const std::string& line) {
    std::vector<std::string> w;
    size_t at = 0;
    while (at <= line.size()) {
        const size_t sp = std::min(line.find(' ', at), line.size());
        w.push_back(line.substr(at, sp - at));
        at = sp + 1;
    }
    return w;
}

// A button's name as the list holds it: printable ASCII, at most 20 long.
std::string index_name(const std::string& name) {
    std::string r;
    for (char ch : name) r += ch >= 32 && ch < 127 ? ch : '?';
    auto strip = [](std::string& s) {
        while (!s.empty() && s.back() == ' ') s.pop_back();
        s.erase(0, std::min(s.find_first_not_of(' '), s.size()));
    };
    strip(r);
    if (r.size() > kIndexNameMax) r.resize(kIndexNameMax);
    strip(r);
    return r.empty() ? "?" : r;
}

// "TVs/Sony" or "": every part a name this app will touch.
bool db_folder_ok(const std::string& path) {
    if (path.empty()) return true;
    size_t at = 0;
    while (at <= path.size()) {
        const size_t sl = std::min(path.find('/', at), path.size());
        if (!ir_db_name_ok(path.substr(at, sl - at))) return false;
        at = sl + 1;
    }
    return true;
}
}  // namespace

bool ir_db_name_ok(const std::string& name) {
    if (name.empty() || name.size() > 200 || name[0] == '.' || name[0] == '_') return false;
    for (char ch : name)
        if (ch < 32 || ch >= 127 || ch == '/' || ch == '\\' || ch == '"') return false;
    return true;
}

IrCode ir_canonical(const std::string& protocol, uint32_t address, uint32_t command) {
    for (const Width& w : kWidths) {
        if (protocol != w.protocol) continue;
        IrCode c{protocol, address & ((1u << w.address) - 1), command & ((1u << w.command) - 1)};
        if (protocol == "NECext" && (c.address >> 8) == (~c.address & 0xFF) && (c.command >> 8) == (~c.command & 0xFF))
            return {"NEC", c.address & 0xFF, c.command & 0xFF};
        if (protocol == "NEC42ext" && (c.address >> 13) == (~c.address & 0x1FFF) && (c.command >> 8) == (~c.command & 0xFF))
            return {"NEC42", c.address & 0x1FFF, c.command & 0xFF};
        return c;
    }
    return {};
}

std::vector<IrCode> ir_lookup_keys(const IrSignal& s) {
    std::vector<IrCode> keys;
    if (s.raw) return keys;
    const IrCode c = ir_canonical(s.protocol, s.address, s.command);
    if (c.protocol.empty()) return keys;
    keys.push_back(c);
    if (c.protocol == "NEC") keys.push_back({"Pioneer", c.address, c.command});
    return keys;
}

bool ir_index_parse(const std::string& text, IrIndex& out) {
    out = IrIndex{};
    size_t pos = 0;
    bool end = false;
    auto next = [&](std::string& line) {
        if (pos >= text.size()) { end = true; line.clear(); return false; }
        const size_t nl = std::min(text.find('\n', pos), text.size());
        line.assign(text, pos, nl - pos);
        pos = nl + 1;
        return true;
    };
    auto bad = [&] { out = IrIndex{}; return false; };
    std::string line;
    if (!next(line) || (line != "OPTIC-IRDB-INDEX 1" && line != "OPTIC-IRDB-INDEX 2")) return bad();
    out.version = line.back() - '0';   // 1: no raw recordings in it (made by an older app)
    if (!next(line) || line.compare(0, 7, "commit ") != 0) return bad();
    out.commit = line.substr(7, 40);
    if (!next(line) || line.compare(0, 5, "date ") != 0) return bad();
    out.date = line.substr(5, 32);
    int listed = 0, groups = 0, codes = 0, raws = 0, n = 0;
    {
        if (!next(line)) return bad();
        const auto w = words(line);
        if (w.size() != (out.version == 1 ? 5u : 6u) || w[0] != "count" || !undec(w[1], out.db_files) || !undec(w[2], listed) || !undec(w[3], groups) || !undec(w[4], codes)) return bad();
        if (out.version != 1 && (!undec(w[5], raws) || static_cast<size_t>(raws) > kIndexMaxItems)) return bad();
    }
    if (!next(line) || line.compare(0, 2, "N ") != 0 || !undec(line.substr(2), n) || static_cast<size_t>(n) > kIndexMaxItems) return bad();
    out.names.reserve(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) {
        if (!next(line) || line.empty() || line != index_name(line)) return bad();
        out.names.push_back(line);
    }
    if (!next(line) || line.compare(0, 2, "F ") != 0 || !undec(line.substr(2), n) || n != listed || static_cast<size_t>(n) > kIndexMaxItems) return bad();
    out.files.reserve(static_cast<size_t>(n));
    std::string folder;
    while (static_cast<int>(out.files.size()) < n) {
        if (!next(line) || line.empty()) return bad();
        if (line[0] == '/') {
            folder = line.substr(1);
            if (!db_folder_ok(folder)) return bad();
            continue;
        }
        const size_t tab = line.find('\t');
        IrIndex::File f;
        if (tab == std::string::npos || !undec(line.substr(tab + 1), f.buttons)) return bad();
        const std::string name = line.substr(0, tab) + ".ir";
        if (!ir_db_name_ok(name)) return bad();
        f.path = folder.empty() ? name : folder + "/" + name;
        out.files.push_back(std::move(f));
    }
    bool in_raws = false;
    while (next(line)) {
        const auto w = words(line);
        if (out.version != 1 && w.size() == 3 && w[0] == "R") {   // a file's raw recordings
            uint32_t file = 0;
            int count = 0;
            if (!un62(w[1].data(), w[1].data() + w[1].size(), file) || file >= out.files.size() || (in_raws && file <= out.raws.back().file) ||
                !undec(w[2], count) || count < 1 || out.raws.size() + static_cast<size_t>(count) > static_cast<size_t>(raws)) return bad();
            in_raws = true;
            std::string before;
            for (int i = 0; i < count; ++i) {
                if (!next(line)) return bad();
                const size_t tab = line.find('\t');
                uint32_t share = 0;
                if (tab == std::string::npos || tab < 1 || !un62(line.data(), line.data() + 1, share) || share > before.size()) return bad();
                IrIndex::Raw r;
                r.file = file;
                r.name = line.substr(tab + 1);
                before.resize(share);   // it starts like the one before it
                before.append(line, 1, tab - 1);
                if (r.name != index_name(r.name) || !ir_raw_from_signature(before, r.read)) return bad();
                out.raws.push_back(std::move(r));
            }
            continue;
        }
        if (in_raws) return bad();
        uint32_t address = 0;
        int nfiles = 0;
        if (w.size() != 4 || w[0] != "G" || w[1].empty() || w[1].size() > 12 || !unhex(w[2].data(), w[2].data() + w[2].size(), address) ||
            !undec(w[3], nfiles) || nfiles < 1 || nfiles > listed) return bad();
        if (ir_canonical(w[1], address, 0).protocol != w[1]) return bad();   // a protocol known here, in its own form
        const auto key = std::make_pair(w[1], address);
        if (out.groups.count(key)) return bad();
        IrIndex::Group g;
        if (!next(line)) return bad();
        for (const std::string& t : words(line)) {
            const size_t colon = t.find(':');
            uint32_t cmd = 0, name = 0;
            if (colon == std::string::npos || !unhex(t.data(), t.data() + colon, cmd) || !un62(t.data() + colon + 1, t.data() + t.size(), name) ||
                name >= out.names.size() || (!g.commands.empty() && cmd <= g.commands.back()) || g.commands.size() >= 65535) return bad();
            g.commands.push_back(cmd);
            g.names.push_back(name);
        }
        g.files.reserve(static_cast<size_t>(nfiles));
        for (int i = 0; i < nfiles; ++i) {
            if (!next(line)) return bad();
            const auto t = words(line);
            IrIndex::Entry e;
            if (t.size() < 2 || !un62(t[0].data(), t[0].data() + t[0].size(), e.file) || e.file >= out.files.size() ||
                (!g.files.empty() && e.file <= g.files.back().file)) return bad();
            for (size_t k = 1; k < t.size(); ++k) {
                uint32_t c = 0;
                if (!un62(t[k].data(), t[k].data() + t[k].size(), c) || c >= g.commands.size() || (!e.codes.empty() && c <= e.codes.back())) return bad();
                e.codes.push_back(static_cast<uint16_t>(c));
            }
            g.files.push_back(std::move(e));
        }
        out.codes += g.commands.size();
        out.groups.emplace(key, std::move(g));
    }
    if (!end || static_cast<int>(out.groups.size()) != groups || static_cast<int>(out.codes) != codes || static_cast<int>(out.raws.size()) != raws) return bad();
    return true;
}

std::string ir_index_write(const IrIndex& ix) {
    std::string out = "OPTIC-IRDB-INDEX 2\ncommit " + ix.commit + "\ndate " + ix.date + "\ncount " + std::to_string(ix.db_files) + " " +
                      std::to_string(ix.files.size()) + " " + std::to_string(ix.groups.size()) + " " + std::to_string(ix.codes) + " " +
                      std::to_string(ix.raws.size()) + "\nN " +
                      std::to_string(ix.names.size()) + "\n";
    for (const std::string& n : ix.names) out += n + "\n";
    out += "F " + std::to_string(ix.files.size()) + "\n";
    std::string last;
    bool first = true;
    for (const IrIndex::File& f : ix.files) {
        const size_t sl = f.path.rfind('/');
        const std::string folder = sl == std::string::npos ? "" : f.path.substr(0, sl);
        std::string name = sl == std::string::npos ? f.path : f.path.substr(sl + 1);
        if (name.size() > 3) name.resize(name.size() - 3);
        if (first || folder != last) out += "/" + folder + "\n";
        first = false;
        last = folder;
        out += name + "\t" + std::to_string(f.buttons) + "\n";
    }
    char buf[48];
    for (const auto& kv : ix.groups) {
        const IrIndex::Group& g = kv.second;
        std::snprintf(buf, sizeof buf, " %x %zu\n", kv.first.second, g.files.size());
        out += "G " + kv.first.first + buf;
        for (size_t i = 0; i < g.commands.size(); ++i) {
            std::snprintf(buf, sizeof buf, "%s%x:", i ? " " : "", g.commands[i]);
            out += buf + b62(g.names[i]);
        }
        out += "\n";
        for (const IrIndex::Entry& e : g.files) {
            out += b62(e.file);
            for (uint16_t c : e.codes) out += " " + b62(c);
            out += "\n";
        }
    }
    for (size_t at = 0; at < ix.raws.size();) {
        size_t end = at;
        while (end < ix.raws.size() && ix.raws[end].file == ix.raws[at].file) ++end;
        out += "R " + b62(ix.raws[at].file) + " " + std::to_string(end - at) + "\n";
        std::string before;
        for (; at < end; ++at) {
            const std::string word = ir_raw_signature(ix.raws[at].read);
            size_t share = 0;
            while (share < 61 && share < word.size() && share < before.size() && word[share] == before[share]) ++share;
            out += kDigits62[share] + word.substr(share) + "\t" + ix.raws[at].name + "\n";
            before = word;
        }
    }
    return out;
}

void IrIndexMaker::add(const std::string& path, const std::string& text) {
    ++seen_;
    std::vector<IrSignal> buttons;
    ir_file_parse(text, buttons);
    const auto number = static_cast<uint32_t>(files_.size());
    bool any = false;
    std::set<std::string> heard;
    for (const IrSignal& b : buttons) {
        if (b.raw) {   // looked up by likeness: what it reads as; once per file
            IrRawRead read = ir_raw_read(b.data);
            if (!read.kind || !heard.insert(ir_raw_signature(read)).second) continue;
            raws_.push_back({number, index_name(b.name), std::move(read)});
            any = true;
            continue;
        }
        const IrCode c = ir_canonical(b.protocol, b.address, b.command);
        if (c.protocol.empty()) continue;
        groups_[{c.protocol, c.address}][number].emplace(c.command, index_name(b.name));   // a code's first name in a file
        any = true;
    }
    if (any) files_.push_back({path, static_cast<int>(buttons.size())});
}

IrIndex IrIndexMaker::finish(const std::string& commit, const std::string& date) {
    IrIndex ix;
    ix.commit = commit;
    ix.date = date;
    ix.db_files = seen_;
    ix.files = std::move(files_);
    ix.raws = std::move(raws_);
    // the name a code mostly goes by among the files of its group (ties: the first in the alphabet)
    std::map<std::pair<std::string, uint32_t>, std::map<uint32_t, std::string>> usual;
    std::map<std::string, int> used;
    for (const auto& g : groups_) {
        std::map<uint32_t, std::map<std::string, int>> votes;
        for (const auto& f : g.second)
            for (const auto& c : f.second) ++votes[c.first][c.second];
        for (const auto& v : votes) {
            const std::string* best = nullptr;
            int most = 0;
            for (const auto& nv : v.second)
                if (nv.second > most) { most = nv.second; best = &nv.first; }
            usual[g.first][v.first] = *best;
            ++used[*best];
        }
    }
    std::vector<std::pair<std::string, int>> order(used.begin(), used.end());
    std::stable_sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    std::map<std::string, uint32_t> name_no;
    for (const auto& o : order) {
        name_no[o.first] = static_cast<uint32_t>(ix.names.size());
        ix.names.push_back(o.first);
    }
    for (const auto& g : groups_) {
        IrIndex::Group out;
        std::map<uint32_t, uint16_t> code_no;
        for (const auto& u : usual[g.first]) {
            if (out.commands.size() >= 65535) break;
            code_no[u.first] = static_cast<uint16_t>(out.commands.size());
            out.commands.push_back(u.first);
            out.names.push_back(name_no[u.second]);
        }
        for (const auto& f : g.second) {
            IrIndex::Entry e;
            e.file = f.first;
            for (const auto& c : f.second)
                if (code_no.count(c.first)) e.codes.push_back(code_no[c.first]);
            if (!e.codes.empty()) out.files.push_back(std::move(e));
        }
        ix.codes += out.commands.size();
        if (!out.files.empty()) ix.groups.emplace(g.first, std::move(out));
    }
    seen_ = 0;
    groups_.clear();
    files_.clear();
    raws_.clear();
    return ix;
}

namespace {
// The order of the candidates: code for code, and by likeness.
bool code_before(const IrMatch& a, const IrMatch& b) {
    if (a.matched != b.matched) return a.matched > b.matched;
    if (a.buttons != b.buttons) return a.buttons > b.buttons;
    return a.path < b.path;
}
bool like_before(const IrMatch& a, const IrMatch& b) {
    if (a.matched != b.matched) return a.matched > b.matched;
    if (a.distance != b.distance) return a.distance < b.distance;
    if (a.bits != b.bits) return a.bits < b.bits;
    if (a.buttons != b.buttons) return a.buttons > b.buttons;
    return a.path < b.path;
}
}  // namespace

std::vector<IrMatch> ir_index_match(const IrIndex& ix, const std::vector<IrSignal>& pressed, int* with_all) {
    struct Hit {
        int matched{0};
        size_t last{0};       // the last pressed button it has, + 1
        uint32_t name{0};
    };
    std::map<uint32_t, Hit> hits;
    for (size_t i = 0; i < pressed.size(); ++i) {
        for (const IrCode& key : ir_lookup_keys(pressed[i])) {
            const auto g = ix.groups.find({key.protocol, key.address});
            if (g == ix.groups.end()) continue;
            const auto& cmds = g->second.commands;
            const auto at = std::lower_bound(cmds.begin(), cmds.end(), key.command);
            if (at == cmds.end() || *at != key.command) continue;
            const auto code = static_cast<uint16_t>(at - cmds.begin());
            for (const IrIndex::Entry& e : g->second.files) {
                if (!std::binary_search(e.codes.begin(), e.codes.end(), code)) continue;
                Hit& h = hits[e.file];
                if (h.last == i + 1) continue;   // counted for this button already (under its other form)
                ++h.matched;
                h.last = i + 1;
                h.name = g->second.names[code];
            }
        }
    }
    std::vector<IrMatch> out;
    out.reserve(hits.size());
    int all = 0;
    for (const auto& h : hits) {
        const IrIndex::File& f = ix.files[h.first];
        out.push_back({f.path, f.buttons, h.second.matched, ix.names[h.second.name]});
        if (h.second.matched == static_cast<int>(pressed.size())) ++all;
    }
    std::sort(out.begin(), out.end(), code_before);
    if (with_all) *with_all = all;
    return out;
}

// ================================================================ raw recordings
// Reading a signal without knowing its protocol, for "Find my remote" by likeness. The same
// rules, in whole numbers, as raw_read in tools/make-ir-index.py: both must give the same
// signature for the same timings (the offline self-test compares the two lists byte for byte).
namespace {
constexpr size_t kRawMinTimings = 9, kRawMaxTimings = 1023;   // what IrCapture keeps of a button
constexpr size_t kRawMaxFrames = 4, kRawMinBits = 6, kRawMaxTimingSig = 48, kRawMaxBits = 4092;   // (1023 timings of up to 4 units)
constexpr int kRawHeaderSlack = 2;   // header buckets may be this far apart (a quarter octave each)
constexpr int kRawLevelSlack = 3;    // frames of levels end with a pulse of 1 to 4 units
constexpr int kRawReuse = 1;         // what it costs a file when two different presses fall on one recording
const char kDigits64[] = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ-_";

// One button as the device's receiver hands it over: zero-long entries joined away, cut at the
// first 75 ms of silence (a burst too short to count as a button is passed over).
std::vector<uint64_t> raw_as_heard(const std::vector<uint32_t>& t) {
    std::vector<uint64_t> v;
    bool last = false;
    for (size_t i = 0; i < t.size(); ++i) {
        const bool mark = i % 2 == 0;
        if (!t[i]) continue;
        if (v.empty()) {
            if (!mark) continue;
            v.push_back(t[i]);
        } else if (mark == last) {
            v.back() += t[i];
            continue;
        } else {
            v.push_back(t[i]);
        }
        last = mark;
    }
    if (!v.empty() && !last) v.pop_back();
    std::vector<uint64_t> best, cur;
    bool found = false;
    auto burst = [&] {
        if (found) return;
        if (cur.size() >= kRawMinTimings) { best = cur; found = true; }
        else if (cur.size() > best.size()) best = cur;
    };
    for (size_t i = 0; i < v.size() && !found; ++i) {
        if (i % 2 == 1 && v[i] >= IrCapture::kGapUs) { burst(); cur.clear(); }
        else cur.push_back(v[i]);
    }
    burst();
    if (best.size() > kRawMaxTimings) best.resize(kRawMaxTimings);
    return best;
}

uint64_t raw_short_of(std::vector<uint64_t> s) {
    std::sort(s.begin(), s.end());
    const uint64_t v0 = s[s.size() / 10];
    size_t n = 0;
    while (n < s.size() && s[n] * 5 <= v0 * 8) ++n;
    return s[n / 2];
}

uint64_t raw_long_of(const std::vector<uint64_t>& xs, uint64_t sh, uint64_t num, uint64_t den) {
    std::vector<uint64_t> c;
    for (uint64_t x : xs)
        if (x * 5 > sh * 7 && x * den <= sh * num) c.push_back(x);
    if (c.empty()) return 0;
    std::sort(c.begin(), c.end());
    return c[c.size() / 2];
}

// A receiver that is not made for long signals hears the pulses of an air conditioner's frame
// shrink as it goes on and each pause grow by as much: pulse and pause together stay true. Where
// exactly that is seen, every faded pulse gets its early length back at the cost of the pause
// after it. The same rules as raw_unfade in tools/make-ir-index.py; recordings in the databases
// do not fade, and for them nothing changes.
bool raw_unfade(std::vector<uint64_t>& v) {
    const size_t n = v.size() / 2;   // pairs of pulse and pause; pair 0 may be a header
    if (n < 48) return false;
    auto med = [](std::vector<uint64_t> xs) {
        std::sort(xs.begin(), xs.end());
        return xs[xs.size() / 2];
    };
    auto pulses = [&v](size_t from, size_t to) {
        std::vector<uint64_t> xs;
        for (size_t k = from; k < to; ++k) xs.push_back(v[2 * k]);
        return xs;
    };
    const uint64_t early = med(pulses(1, 17)), late = med(pulses(n - 16, n));
    if (late * 5 >= early * 3) return false;   // the last pulses are not under 60 % of the first
    uint64_t before = 0;
    for (size_t i = 0; i < 4; ++i) {           // little by little: quarter by quarter never longer
        const uint64_t q = med(pulses(1 + (n - 1) * i / 4, 1 + (n - 1) * (i + 1) / 4));
        if (i && q > before) return false;
        before = q;
    }
    for (size_t k = 1; k < n; ++k)
        if (v[2 * k] * 10 > early * 13) return false;   // pulses of more than one length: not a pulse-distance code
    std::vector<uint64_t> periods;
    for (size_t k = 1; k < n; ++k) periods.push_back(v[2 * k] + v[2 * k + 1]);
    const uint64_t sh = raw_short_of(periods), lg = raw_long_of(periods, sh, 11, 2);
    auto near_to = [](uint64_t p, uint64_t ref) { return ref && ref * 17 <= p * 20 && p * 20 <= ref * 23; };
    size_t fit = 0;
    std::vector<uint64_t> pauses;
    for (size_t k = 1; k < n; ++k) {
        const uint64_t p = v[2 * k] + v[2 * k + 1];
        fit += near_to(p, sh) || near_to(p, lg) ? 1 : 0;
        if (near_to(p, sh)) pauses.push_back(v[2 * k + 1]);
    }
    if (fit * 100 < periods.size() * 97) return false;   // pulse + pause is not one of two lengths throughout
    const size_t q = pauses.size() / 4;
    if (q < 4) return false;
    const uint64_t first = med(std::vector<uint64_t>(pauses.begin(), pauses.begin() + static_cast<std::ptrdiff_t>(q)));
    const uint64_t last = med(std::vector<uint64_t>(pauses.end() - static_cast<std::ptrdiff_t>(q), pauses.end()));
    if (last * 5 < first * 6) return false;    // the pauses did not grow as the pulses shrank
    for (size_t k = 1; k < n; ++k) {
        if (v[2 * k] >= early) continue;
        const uint64_t d = early - v[2 * k];
        if (v[2 * k + 1] > d + early / 2) {
            v[2 * k] += d;
            v[2 * k + 1] -= d;
        }
    }
    return true;
}

struct RawCut {   // a frame as it is cut out of the timings
    uint64_t hm{0}, hs{0}, tail{0};
    std::vector<std::pair<uint64_t, uint64_t>> syms;   // (pulse, pause)
};

std::vector<RawCut> raw_frames(const std::vector<uint64_t>& v, uint64_t ms, uint64_t ss, uint64_t ml, bool soft) {
    std::vector<RawCut> frames;
    RawCut cur;
    const size_t n_spaces = v.size() / 2;
    for (size_t k = 0; k < (v.size() + 1) / 2; ++k) {
        const uint64_t m = v[2 * k];
        const bool has_s = k < n_spaces;
        const uint64_t s = has_s ? v[2 * k + 1] : 0;
        const bool fresh = !cur.hm && cur.syms.empty();
        if (m * 5 > ms * 17 || (soft && fresh && ml && m * m > ms * ml)) {   // a header: 3.4 x the short pulse
            if (!fresh) frames.push_back(cur);
            cur = RawCut{};
            cur.hm = m;
            cur.hs = s;
            if (!has_s) { frames.push_back(cur); cur = RawCut{}; }
        } else if (has_s && s * 2 <= ss * 11) {                              // inside a frame: up to 5.5 x the short pause
            cur.syms.emplace_back(m, s);
        } else {
            cur.tail = m;
            frames.push_back(cur);
            cur = RawCut{};
        }
    }
    if (cur.hm || !cur.syms.empty()) frames.push_back(cur);
    return frames;
}

bool raw_bit(const IrRawFrame& f, size_t i) { return i < f.bits && ((f.data[i / 8] >> (7 - i % 8)) & 1); }

// Frame a is frame b once more, or its cut-off start.
bool raw_again(const IrRawFrame& a, const IrRawFrame& b) {
    if (a.bits > b.bits || std::abs(a.header_mark - b.header_mark) > 2 || std::abs(a.header_space - b.header_space) > 2) return false;
    for (size_t i = 0; i < a.bits; ++i)
        if (raw_bit(a, i) != raw_bit(b, i)) return false;
    return true;
}

int raw_total_bits(const IrRawRead& r) {
    int n = static_cast<int>(r.timing.size());
    for (const IrRawFrame& f : r.frames) n += f.bits;
    return n;
}

// (distance, differing bits) between two frames whose lengths are at most one bit apart (frames
// of levels: at most kRawLevelSlack, and the shorter one goes on with silence). The distance
// counts differing bytes, eight bits from the start of the frame; the frame's last byte is not
// counted when another one differs too (a checksum follows what it sums), and a missing last
// bit counts one.
void raw_frame_distance(const IrRawFrame& a, const IrRawFrame& b, bool levels, int& dist, int& bits) {
    const size_t n = levels ? std::max(a.bits, b.bits) : std::min(a.bits, b.bits);
    const int extra = !levels && a.bits != b.bits ? 1 : 0;
    const size_t nbytes = (n + 7) / 8;
    int others = 0, last = 0, ham = 0;
    for (size_t j = 0; j < nbytes; ++j) {
        uint8_t x = static_cast<uint8_t>((j < a.data.size() ? a.data[j] : 0) ^ (j < b.data.size() ? b.data[j] : 0));
        if (j + 1 == nbytes && n % 8) x &= static_cast<uint8_t>(0xFF << (8 - n % 8));
        if (!x) continue;
        for (uint8_t y = x; y; y &= static_cast<uint8_t>(y - 1)) ++ham;
        if (j + 1 == nbytes) last = 1;
        else ++others;
    }
    dist += others + (nbytes >= 3 && others ? 0 : last) + extra;
    bits += ham + extra;
}
}  // namespace

uint8_t ir_raw_bucket(uint32_t us) {
    if (us < 100) return 1;
    int e = 0;
    while (e < 15 && (uint64_t{200} << e) <= us) ++e;
    const uint64_t r = uint64_t{us} * 10 / (uint64_t{1} << e);   // 1000..1999: us against 100 << e
    return static_cast<uint8_t>(std::min(61, 1 + 4 * e + (r >= 1189) + (r >= 1414) + (r >= 1682)));
}

IrRawRead ir_raw_read(const std::vector<uint32_t>& timings) {
    IrRawRead out;
    std::vector<uint64_t> v = raw_as_heard(timings);
    if (v.empty()) return out;
    out.faded = raw_unfade(v);
    std::vector<uint64_t> marks, spaces;
    for (size_t i = 0; i < v.size(); ++i) (i % 2 == 0 ? marks : spaces).push_back(v[i]);
    const uint64_t ms = raw_short_of(marks), ss = spaces.empty() ? ms : raw_short_of(spaces);
    uint64_t ml = 0, sl = 0;
    std::vector<RawCut> frames;
    std::vector<uint64_t> am, asp;
    bool m_varies = false, s_varies = false;
    for (int soft = 0; soft < 2; ++soft) {
        frames = raw_frames(v, ms, ss, ml, soft != 0);
        am.clear();
        asp.clear();
        for (const RawCut& f : frames)
            for (const auto& sy : f.syms) am.push_back(sy.first);
        for (const RawCut& f : frames)
            if (f.tail) am.push_back(f.tail);
        for (const RawCut& f : frames)
            for (const auto& sy : f.syms) asp.push_back(sy.second);
        ml = am.empty() ? 0 : raw_long_of(am, ms, 17, 5);
        sl = asp.empty() ? 0 : raw_long_of(asp, ss, 11, 2);
        size_t n_ml = 0, n_sl = 0;
        for (uint64_t m : am) n_ml += ml && m * m > ms * ml ? 1 : 0;
        for (uint64_t s : asp) n_sl += sl && s * s > ss * sl ? 1 : 0;
        m_varies = n_ml >= 2 && n_ml * 16 > am.size();
        s_varies = n_sl >= 2 && n_sl * 16 > asp.size();
        if (soft || !m_varies) break;
        // long pulses only where a frame begins: they are its header, not bits
        size_t lead = 0;
        for (const RawCut& f : frames) {
            if (f.hm) continue;
            const uint64_t first = f.syms.empty() ? f.tail : f.syms[0].first;
            if (first * first > ms * ml) ++lead;
        }
        if (lead != n_ml) break;
    }
    char kind = 'D';
    if (m_varies && !s_varies) {
        kind = 'W';
    } else if (m_varies && s_varies) {
        auto on_grid = [](uint64_t d, uint64_t unit) {
            const uint64_t k = (d + unit / 2) / unit, fit = k * unit;
            return k >= 1 && k <= 4 && (d > fit ? d - fit : fit - d) * 10 <= unit * 3;
        };
        size_t fit = 0;
        for (uint64_t m : am) fit += on_grid(m, ms) ? 1 : 0;
        for (uint64_t s : asp) fit += on_grid(s, ss) ? 1 : 0;
        const uint64_t lo = std::min(ms, ss), hi = std::max(ms, ss);
        kind = hi * 5 <= lo * 8 && fit * 16 >= (am.size() + asp.size()) * 15 ? 'B' : 'M';
    }
    auto long_m = [&](uint64_t m) { return ml && m * m > ms * ml; };
    auto long_s = [&](uint64_t s) { return sl && s * s > ss * sl; };
    auto halves = [](uint64_t d, uint64_t unit) { return static_cast<size_t>(std::max<uint64_t>(1, std::min<uint64_t>(4, (d + unit / 2) / unit))); };
    for (const RawCut& f : frames) {
        std::vector<uint8_t> bits;
        if (kind == 'D') {
            for (const auto& sy : f.syms) bits.push_back(long_s(sy.second));
        } else if (kind == 'W') {
            for (const auto& sy : f.syms) bits.push_back(long_m(sy.first));
            if (f.tail) bits.push_back(long_m(f.tail));
        } else if (kind == 'M') {
            for (const auto& sy : f.syms) {
                bits.push_back(long_m(sy.first));
                bits.push_back(long_s(sy.second));
            }
            if (f.tail) bits.push_back(long_m(f.tail));
        } else {
            for (const auto& sy : f.syms) {
                bits.insert(bits.end(), halves(sy.first, ms), 1);
                bits.insert(bits.end(), halves(sy.second, ss), 0);
            }
            if (f.tail) bits.insert(bits.end(), halves(f.tail, ms), 1);
        }
        if (bits.empty()) continue;   // a repeat mark, a stray pulse
        if (bits.size() > kRawMaxBits) bits.resize(kRawMaxBits);
        IrRawFrame fr;
        fr.header_mark = f.hm ? ir_raw_bucket(static_cast<uint32_t>(std::min<uint64_t>(f.hm, 0xFFFFFFFFu))) : 0;
        fr.header_space = f.hs ? ir_raw_bucket(static_cast<uint32_t>(std::min<uint64_t>(f.hs, 0xFFFFFFFFu))) : 0;
        fr.bits = static_cast<uint16_t>(bits.size());
        fr.data.assign((bits.size() + 7) / 8, 0);
        for (size_t i = 0; i < bits.size(); ++i)
            if (bits[i]) fr.data[i / 8] = static_cast<uint8_t>(fr.data[i / 8] | (0x80 >> (i % 8)));
        out.frames.push_back(std::move(fr));
    }
    // what is sent over and over while the key is held counts once: the shortest run of frames
    // that the whole signal repeats (only the last frame may be cut off)
    for (size_t period = 1; period < out.frames.size(); ++period) {
        bool all = true;
        for (size_t i = period; i < out.frames.size() && all; ++i)
            all = raw_again(out.frames[i], out.frames[i - period]) && (out.frames[i].bits == out.frames[i - period].bits || i + 1 == out.frames.size());
        if (all) {
            out.frames.resize(period);
            break;
        }
    }
    if (out.frames.size() > kRawMaxFrames) out.frames.resize(kRawMaxFrames);
    size_t total = 0;
    for (const IrRawFrame& f : out.frames) total += f.bits;
    if (total < kRawMinBits) {   // not bit-coded: the durations themselves, coarsely
        out.frames.clear();
        out.kind = 'T';
        for (size_t i = 0; i < v.size() && i < kRawMaxTimingSig; ++i) out.timing.push_back(ir_raw_bucket(static_cast<uint32_t>(std::min<uint64_t>(v[i], 0xFFFFFFFFu))));
        return out;
    }
    out.kind = kind;
    return out;
}

std::string ir_raw_signature(const IrRawRead& r) {
    std::string w;
    if (!r.kind) return w;
    w += r.kind;
    if (r.kind == 'T') {
        for (uint8_t b : r.timing) w += kDigits62[std::min<int>(b, 61)];
        return w;
    }
    for (size_t k = 0; k < r.frames.size(); ++k) {
        const IrRawFrame& f = r.frames[k];
        if (k) w += ',';
        w += kDigits62[std::min<int>(f.header_mark, 61)];
        w += kDigits62[std::min<int>(f.header_space, 61)];
        w += b62(f.bits) + ":";
        for (size_t i = 0; i < f.bits; i += 6) {
            int six = 0;
            for (size_t j = 0; j < 6; ++j) six = (six << 1) | (raw_bit(f, i + j) ? 1 : 0);
            w += kDigits64[six];
        }
    }
    return w;
}

bool ir_raw_from_signature(const std::string& w, IrRawRead& out) {
    out = IrRawRead{};
    auto bad = [&] { out = IrRawRead{}; return false; };
    auto digit = [](char c, const char* set, size_t n) {
        const char* d = static_cast<const char*>(std::memchr(set, c, n));
        return d ? static_cast<int>(d - set) : -1;
    };
    if (w.size() < 2) return false;
    if (w[0] == 'T') {
        if (w.size() - 1 > kRawMaxTimingSig) return false;
        for (size_t i = 1; i < w.size(); ++i) {
            const int b = digit(w[i], kDigits62, 62);
            if (b < 1) return bad();
            out.timing.push_back(static_cast<uint8_t>(b));
        }
        out.kind = 'T';
        return true;
    }
    if (w[0] != 'D' && w[0] != 'W' && w[0] != 'M' && w[0] != 'B') return false;
    size_t at = 1;
    while (at < w.size()) {
        const size_t end = std::min(w.find(',', at), w.size()), colon = w.find(':', at);
        if (colon == std::string::npos || colon > end || colon < at + 3 || out.frames.size() >= kRawMaxFrames) return bad();
        IrRawFrame f;
        const int hm = digit(w[at], kDigits62, 62), hs = digit(w[at + 1], kDigits62, 62);
        uint32_t n = 0;
        if (hm < 0 || hs < 0 || !un62(w.data() + at + 2, w.data() + colon, n) || n < 1 || n > kRawMaxBits || end - colon - 1 != (n + 5) / 6) return bad();
        f.header_mark = static_cast<uint8_t>(hm);
        f.header_space = static_cast<uint8_t>(hs);
        f.bits = static_cast<uint16_t>(n);
        f.data.assign((n + 7) / 8, 0);
        for (size_t i = 0; i < end - colon - 1; ++i) {
            const int six = digit(w[colon + 1 + i], kDigits64, 64);
            if (six < 0) return bad();
            for (size_t j = 0; j < 6; ++j) {
                if (!((six >> (5 - j)) & 1)) continue;
                const size_t bit = i * 6 + j;
                if (bit >= n) return bad();   // (what pads the last letter is zero)
                f.data[bit / 8] = static_cast<uint8_t>(f.data[bit / 8] | (0x80 >> (bit % 8)));
            }
        }
        out.frames.push_back(std::move(f));
        at = end + 1;
        if (end + 1 == w.size()) return bad();   // (a ',' with nothing after it)
    }
    if (out.frames.empty()) return bad();
    out.kind = w[0];
    return true;
}

bool ir_raw_distance(const IrRawRead& a, const IrRawRead& b, int& distance, int& bits) {
    distance = bits = 0;
    if (!a.kind || a.kind != b.kind) return false;
    if (a.kind == 'T') {
        const size_t n = std::min(a.timing.size(), b.timing.size()), far = std::max(a.timing.size(), b.timing.size()) - n;
        if (far > 1) return false;
        for (size_t i = 0; i < n; ++i) distance += std::abs(a.timing[i] - b.timing[i]) > 1 ? 1 : 0;
        distance += static_cast<int>(far);
        bits = distance;
        return true;
    }
    if (a.faded && a.frames.size() <= b.frames.size()) {
        // a press whose end may not have been heard: its last frame against the start of b's
        const size_t last = a.frames.size() - 1;
        const IrRawFrame& fa = a.frames[last];
        const IrRawFrame& fb = b.frames[last];
        if (fa.bits + 1 < fb.bits || a.frames.size() < b.frames.size()) {
            const size_t whole = std::min<size_t>(fa.bits, fb.bits) / 8;
            if (a.kind == 'B' || whole < 8 || fa.bits > fb.bits + 1 || std::abs(fa.header_mark - fb.header_mark) > kRawHeaderSlack ||
                std::abs(fa.header_space - fb.header_space) > kRawHeaderSlack) return false;
            for (size_t i = 0; i < last; ++i) {
                const IrRawFrame& x = a.frames[i];
                const IrRawFrame& y = b.frames[i];
                if (x.bits != y.bits || std::abs(x.header_mark - y.header_mark) > kRawHeaderSlack || std::abs(x.header_space - y.header_space) > kRawHeaderSlack) return false;
                raw_frame_distance(x, y, false, distance, bits);
            }
            for (size_t j = 0; j < whole; ++j) {
                const auto x = static_cast<uint8_t>(fa.data[j] ^ fb.data[j]);
                if (!x) continue;
                ++distance;
                for (uint8_t y = x; y; y &= static_cast<uint8_t>(y - 1)) ++bits;
            }
            return true;
        }
    }
    if (a.frames.size() != b.frames.size()) return false;
    for (size_t i = 0; i < a.frames.size(); ++i) {
        const IrRawFrame& fa = a.frames[i];
        const IrRawFrame& fb = b.frames[i];
        if (std::abs(fa.header_mark - fb.header_mark) > kRawHeaderSlack || std::abs(fa.header_space - fb.header_space) > kRawHeaderSlack) return false;
        if (fa.bits != fb.bits && (i + 1 != a.frames.size() || std::abs(fa.bits - fb.bits) > (a.kind == 'B' ? kRawLevelSlack : 1))) return false;
    }
    for (size_t i = 0; i < a.frames.size(); ++i) raw_frame_distance(a.frames[i], b.frames[i], a.kind == 'B', distance, bits);
    return true;
}

const char* ir_like_word(IrLike like) {
    switch (like) {
        case IrLike::VeryClose: return "Very close";
        case IrLike::Close: return "Close";
        case IrLike::Family: return "Same family";
        default: return "";
    }
}

IrLike ir_raw_like(int presses, int missing, int distance, int bits, int of_bits) {
    if (missing == 0 && distance <= presses && bits * 10 <= of_bits) return IrLike::VeryClose;
    if (missing == 0 && distance <= 4 * presses && bits * 5 <= of_bits) return IrLike::Close;
    return IrLike::Family;
}

namespace {
// `skip` (for measuring): recordings to leave out, one flag per recording of the list.
std::vector<IrMatch> raw_match(const IrIndex& ix, const std::vector<IrRawRead>& presses, int* with_all, const std::vector<char>* skip) {
    struct Near {
        int d, h;
        uint32_t raw;
    };
    std::vector<IrMatch> out;
    int all = 0, of_bits = 0;
    const size_t k = presses.size();
    for (const IrRawRead& p : presses) of_bits += raw_total_bits(p);
    std::vector<std::vector<Near>> lists(k);
    std::vector<uint32_t> used(k);
    size_t at = 0;
    while (k && at < ix.raws.size()) {
        size_t end = at;
        while (end < ix.raws.size() && ix.raws[end].file == ix.raws[at].file) ++end;
        int missing = 0;
        for (size_t i = 0; i < k; ++i) {   // per press: its three nearest recordings of this file
            std::vector<Near>& l = lists[i];
            l.clear();
            for (size_t r = at; r < end; ++r) {
                Near n{0, 0, static_cast<uint32_t>(r)};
                if (skip && (*skip)[r]) continue;
                if (!ir_raw_distance(presses[i], ix.raws[r].read, n.d, n.h)) continue;
                l.push_back(n);
            }
            std::stable_sort(l.begin(), l.end(), [](const Near& a, const Near& b) { return a.d != b.d ? a.d < b.d : a.h < b.h; });
            if (l.size() > 3) l.resize(3);
            missing += l.empty() ? 1 : 0;
        }
        if (missing < static_cast<int>(k)) {
            // every press on its recording: two presses that differ should not both fall on one
            int best_d = -1, best_h = 0;
            uint32_t best_last = 0;
            auto take = [&](int d, int h) {
                if (best_d >= 0 && (d > best_d || (d == best_d && h >= best_h))) return;
                best_d = d;
                best_h = h;
                for (size_t i = k; i-- > 0;)
                    if (!lists[i].empty()) { best_last = used[i]; break; }
            };
            auto cost = [&](size_t i, const Near& n) {
                for (size_t j = 0; j < i; ++j)
                    if (!lists[j].empty() && used[j] == n.raw && !(presses[j] == presses[i])) return n.d + kRawReuse;
                return n.d;
            };
            if (k <= 5) {
                std::function<void(size_t, int, int)> walk = [&](size_t i, int d, int h) {
                    if (i == k) return take(d, h);
                    if (lists[i].empty()) return walk(i + 1, d, h);
                    for (const Near& n : lists[i]) {
                        const int c = cost(i, n);
                        used[i] = n.raw;
                        walk(i + 1, d + c, h + n.h);
                    }
                };
                walk(0, 0, 0);
            } else {   // many presses: each takes what is cheapest after the ones before it
                int d = 0, h = 0;
                for (size_t i = 0; i < k; ++i) {
                    if (lists[i].empty()) continue;
                    const Near* pick = nullptr;
                    int pc = 0;
                    for (const Near& n : lists[i]) {
                        const int c = cost(i, n);
                        if (!pick || c < pc) { pick = &n; pc = c; }
                    }
                    used[i] = pick->raw;
                    d += pc;
                    h += pick->h;
                }
                take(d, h);
            }
            const IrIndex::File& f = ix.files[ix.raws[at].file];
            IrMatch m;
            m.path = f.path;
            m.buttons = f.buttons;
            m.matched = static_cast<int>(k) - missing;
            m.button = ix.raws[best_last].name;
            m.distance = best_d;
            m.bits = best_h;
            m.like = ir_raw_like(static_cast<int>(k), missing, best_d, best_h, of_bits);
            if (!missing) ++all;
            out.push_back(std::move(m));
        }
        at = end;
    }
    std::sort(out.begin(), out.end(), like_before);
    if (with_all) *with_all = all;
    return out;
}
}  // namespace

std::vector<IrMatch> ir_raw_match(const IrIndex& ix, const std::vector<IrRawRead>& presses, int* with_all) {
    return raw_match(ix, presses, with_all, nullptr);
}

IrFinder::IrFinder(const std::vector<IrPress>& presses) : presses_(presses.size()) {
    for (const IrPress& p : presses) {
        codes_.push_back(p.code);
        codes_.back().raw = !p.decoded;
        if (p.raw.kind) raws_.push_back(p.raw);
    }
}

void IrFinder::add(const IrIndex& ix, const std::string& prefix) {
    auto take = [&prefix](IrFound& into, std::vector<IrMatch> more, int all) {
        for (IrMatch& m : more) {
            m.path = prefix + m.path;
            into.matches.push_back(std::move(m));
        }
        into.with_all += all;
    };
    int all = 0;
    std::vector<IrMatch> m = ir_index_match(ix, codes_, &all);
    take(by_code_, std::move(m), all);
    if (!by_code_.matches.empty()) return;   // some remote has a pressed button, code for code: likeness is not asked
    all = 0;
    m = ir_raw_match(ix, raws_, &all);
    take(by_like_, std::move(m), all);
}

IrFound IrFinder::finish() {
    if (!by_code_.matches.empty()) {
        std::sort(by_code_.matches.begin(), by_code_.matches.end(), code_before);
        return std::move(by_code_);
    }
    std::sort(by_like_.matches.begin(), by_like_.matches.end(), like_before);
    by_like_.closest = !by_like_.matches.empty();
    if (raws_.size() != presses_) by_like_.with_all = 0;
    return std::move(by_like_);
}

IrFound ir_find(const IrIndex& ix, const std::vector<IrPress>& presses) {
    IrFinder f(presses);
    f.add(ix);
    return f.finish();
}

// ================================================================ extra remotes: the manifest
namespace {
constexpr size_t kManifestMax = 256u << 10, kManifestPacks = 64;
constexpr long long kPackMaxBytes = 100ll << 20;   // GitHub serves files up to 100 MB

// A strict little JSON reader for the manifest (which comes from the network): bounded depth and
// size, false on anything that is not JSON.
struct JsonIn {
    const char* p;
    const char* end;
    size_t nodes{0};
    void ws() {
        while (p < end && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')) ++p;
    }
    bool lit(const char* word) {
        const size_t n = std::strlen(word);
        if (static_cast<size_t>(end - p) < n || std::memcmp(p, word, n) != 0) return false;
        p += n;
        return true;
    }
    bool str(std::string& out) {
        if (p >= end || *p != '"') return false;
        ++p;
        while (p < end && *p != '"') {
            const auto c = static_cast<unsigned char>(*p);
            if (c < 0x20) return false;
            if (c != '\\') { out += *p++; continue; }
            if (++p >= end) return false;
            switch (*p++) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': case 'f': case 'n': case 'r': case 't': out += ' '; break;
                case 'u': {
                    if (end - p < 4) return false;
                    uint32_t v = 0;
                    for (int i = 0; i < 4; ++i) {
                        const int h = std::isxdigit(static_cast<unsigned char>(p[i])) ? (std::isdigit(static_cast<unsigned char>(p[i])) ? p[i] - '0' : (p[i] | 0x20) - 'a' + 10) : -1;
                        if (h < 0) return false;
                        v = v * 16 + static_cast<uint32_t>(h);
                    }
                    p += 4;
                    out += v >= 0x20 && v < 0x7F ? static_cast<char>(v) : '?';
                    break;
                }
                default: return false;
            }
            if (out.size() > 4096) return false;
        }
        if (p >= end) return false;
        ++p;
        return true;
    }
    bool val(J& j, int depth) {
        if (depth > 8 || ++nodes > 20000) return false;
        ws();
        if (p >= end) return false;
        if (*p == '{') {
            j.t = J::Obj;
            ++p;
            ws();
            if (p < end && *p == '}') { ++p; return true; }
            for (;;) {
                ws();
                std::string key;
                if (!str(key)) return false;
                ws();
                if (p >= end || *p++ != ':') return false;
                J v;
                if (!val(v, depth + 1)) return false;
                j.o.emplace_back(std::move(key), std::move(v));
                ws();
                if (p < end && *p == ',') { ++p; continue; }
                if (p < end && *p == '}') { ++p; return true; }
                return false;
            }
        }
        if (*p == '[') {
            j.t = J::Arr;
            ++p;
            ws();
            if (p < end && *p == ']') { ++p; return true; }
            for (;;) {
                J v;
                if (!val(v, depth + 1)) return false;
                j.a.push_back(std::move(v));
                ws();
                if (p < end && *p == ',') { ++p; continue; }
                if (p < end && *p == ']') { ++p; return true; }
                return false;
            }
        }
        if (*p == '"') { j.t = J::Str; return str(j.s); }
        if (lit("true")) { j.t = J::Bool; j.b = true; return true; }
        if (lit("false")) { j.t = J::Bool; return true; }
        if (lit("null")) return true;
        char num[40];
        size_t n = 0;
        while (p < end && n + 1 < sizeof num && (std::isdigit(static_cast<unsigned char>(*p)) || *p == '-' || *p == '+' || *p == '.' || *p == 'e' || *p == 'E')) num[n++] = *p++;
        num[n] = 0;
        char* e = nullptr;
        j.n = std::strtod(num, &e);
        if (!n || e != num + n || !std::isfinite(j.n)) return false;
        j.t = J::Num;
        return true;
    }
};

bool json_strict(const std::string& text, J& out) {
    if (text.size() > kManifestMax) return false;
    JsonIn in{text.data(), text.data() + text.size()};
    if (!in.val(out, 0)) return false;
    in.ws();
    return in.p == in.end;
}

// A text of the manifest as it may be shown: printable ASCII, no '"', at most `max` long.
std::string shown_text(const std::string& s, size_t max) {
    std::string r;
    for (char ch : s) r += ch >= 32 && ch < 127 && ch != '"' ? ch : '?';
    r = trim(r);
    if (r.size() > max) r = trim(r.substr(0, max));
    return r;
}

bool whole_number(const J& j, long long max, long long& v) {
    if (j.t != J::Num || j.n < 0 || j.n > static_cast<double>(max) || j.n != std::floor(j.n)) return false;
    v = static_cast<long long>(j.n);
    return true;
}
}  // namespace

bool ir_pack_id_ok(const std::string& id) {
    if (id.empty() || id.size() > 24 || !(id[0] >= 'a' && id[0] <= 'z')) return false;
    for (char c : id)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return false;
    return true;
}

bool ir_pack_path_ok(const std::string& path) {
    if (path.empty() || path.size() > 200) return false;
    size_t at = 0;
    while (at <= path.size()) {
        const size_t sl = std::min(path.find('/', at), path.size());
        if (sl == at || path[at] == '.') return false;   // "", "//", "..", ".git"
        for (size_t i = at; i < sl; ++i) {
            const auto c = static_cast<unsigned char>(path[i]);
            if (!(std::isalnum(c) || c == '.' || c == '_' || c == '-')) return false;
        }
        at = sl + 1;
    }
    return true;
}

bool ir_pack_split(const std::string& path, std::string& id, std::string& rest) {
    id.clear();
    rest.clear();
    if (path.empty() || path[0] != '@') return false;
    const size_t sl = std::min(path.find('/'), path.size());
    const std::string name = path.substr(1, sl - 1);
    if (!ir_pack_id_ok(name)) return false;
    id = name;
    rest = sl < path.size() ? path.substr(sl + 1) : "";
    return true;
}

IrFire ir_fire_kind(const std::string& name, bool& toggle) {
    std::string n;   // "PWR OFF", "Power_off", "power-off" -> "pwroff", "poweroff"
    for (char c : name)
        if (std::isalnum(static_cast<unsigned char>(c))) n += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    toggle = false;
    for (const char* k : {"off", "poweroff", "pwroff", "offpower", "discreteoff", "turnoff", "switchoff", "standby", "powerstandby", "shutdown"})
        if (n == k) return IrFire::Off;
    for (const char* k : {"on", "poweron", "pwron", "onpower", "discreteon", "turnon", "switchon"})
        if (n == k) return IrFire::On;
    for (const char* k : {"power", "pwr", "onoff", "poweronoff", "powertoggle", "offon", "power1", "powerbutton"})
        if (n == k) toggle = true;
    return IrFire::None;
}

std::vector<IrSignal> ir_fire_codes(const IrIndex& ix, IrFire what) {
    struct Pick {
        IrSignal s;
        bool toggle{false};
        size_t remotes{0};
    };
    std::vector<Pick> picks;
    for (const auto& [key, g] : ix.groups) {
        if (!ir_can_send(key.first)) continue;
        std::vector<size_t> count(g.commands.size(), 0);
        std::vector<uint32_t> first(g.commands.size(), UINT32_MAX);   // a remote that has it: for its brand
        for (const IrIndex::Entry& e : g.files)
            for (uint16_t c : e.codes)
                if (c < count.size()) {
                    ++count[c];
                    if (first[c] == UINT32_MAX) first[c] = e.file;
                }
        for (size_t c = 0; c < g.commands.size(); ++c) {
            if (c >= g.names.size() || g.names[c] >= ix.names.size()) continue;
            const std::string& button = ix.names[g.names[c]];
            bool toggle = false;
            const IrFire kind = ir_fire_kind(button, toggle);
            if (kind != what && !toggle) continue;
            Pick p;
            p.s.protocol = key.first;
            p.s.address = key.second;
            p.s.command = g.commands[c];
            p.toggle = kind != what;
            p.remotes = count[c];
            std::string brand;   // "TVs/Sony/x.ir" -> "Sony"
            if (first[c] < ix.files.size()) {
                const std::string& path = ix.files[first[c]].path;
                const size_t a = path.find('/'), b = a == std::string::npos ? a : path.find('/', a + 1);
                if (b != std::string::npos) brand = path.substr(a + 1, b - a - 1);
                std::replace(brand.begin(), brand.end(), '_', ' ');
            }
            p.s.name = brand.empty() ? button : brand + " " + button;
            picks.push_back(std::move(p));
        }
    }
    std::stable_sort(picks.begin(), picks.end(), [](const Pick& a, const Pick& b) {
        if (a.toggle != b.toggle) return !a.toggle;
        return a.remotes > b.remotes;
    });
    std::vector<IrSignal> out;
    out.reserve(picks.size());
    for (Pick& p : picks) out.push_back(std::move(p.s));
    return out;
}

std::vector<IrMaker> ir_makers(const std::vector<std::string>& paths) {
    struct Seen {
        std::map<std::string, int> spelt;          // each way it is spelt, and how often (the main database's counting more)
        std::map<std::string, int> folders;        // its folders and their remotes
    };
    std::map<std::string, Seen> by_key;
    for (const std::string& path : paths) {
        // the company is the folder under the kind: "TVs/Sony/x.ir", "@smartir/ACs/Sony/x.ir"
        const size_t skip = !path.empty() && path[0] == '@' ? path.find('/') : std::string::npos;
        if (!path.empty() && path[0] == '@' && skip == std::string::npos) continue;
        const size_t kind_at = skip == std::string::npos ? 0 : skip + 1;
        const size_t a = path.find('/', kind_at);
        if (a == std::string::npos) continue;
        const size_t b = path.find('/', a + 1);
        if (b == std::string::npos || b == a + 1) continue;   // a model right in the kind's folder
        const std::string name = path.substr(a + 1, b - a - 1);
        std::string key;
        for (char c : name)
            if (c != '_' && c != ' ') key += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (key.empty()) continue;
        Seen& s = by_key[key];
        s.spelt[name] += skip == std::string::npos ? 1000 : 1;   // the main database's spelling first
        ++s.folders[path.substr(0, b)];
    }
    std::vector<IrMaker> out;
    for (auto& [key, s] : by_key) {
        IrMaker m;
        int best = 0;
        for (const auto& [spelling, n] : s.spelt)
            if (n > best) { best = n; m.name = spelling; }
        std::vector<std::pair<std::string, int>> f(s.folders.begin(), s.folders.end());
        std::stable_sort(f.begin(), f.end(), [](const auto& x, const auto& y) { return (x.first[0] == '@') < (y.first[0] == '@'); });
        for (auto& [folder, n] : f) {
            m.folders.push_back(folder);
            m.remotes.push_back(n);
        }
        out.push_back(std::move(m));
    }
    return out;   // (by key: by name, case and '_' not counting)
}

bool ir_manifest_parse(const std::string& text, std::vector<IrPackInfo>& out, std::string* why) {
    out.clear();
    auto no = [&](const char* w) {
        if (why) *why = w;
        return false;
    };
    J j;
    if (!json_strict(text, j) || j.t != J::Obj) return no("The list of packs made no sense");
    long long format = 0;
    if (!whole_number(j["format"], 1000, format) || j["packs"].t != J::Arr) return no("The list of packs made no sense");
    if (format != 1) return no("The list of packs is of a newer kind: update the app");
    for (const J& p : j["packs"].a) {
        if (out.size() >= kManifestPacks) break;
        if (p.t != J::Obj) continue;
        IrPackInfo k;
        k.id = p["id"].s;
        k.role = p["role"].s;
        bool ok = ir_pack_id_ok(k.id) && (k.role == "extra" || k.role == "base");
        for (const IrPackInfo& o : out) ok = ok && o.id != k.id;
        k.title = shown_text(p["title"].s, 24);
        if (k.title.empty()) k.title = k.id;
        k.description = shown_text(p["description"].s, 120);
        k.source = shown_text(p["source"]["name"].s, 32);
        k.source_url = shown_text(p["source"]["url"].s, 120);
        k.licence = shown_text(p["source"]["licence"].s, 20);
        k.version = p["version"].s;
        k.date = shown_text(p["date"].s, 32);
        ok = ok && !k.version.empty() && k.version.size() <= 48;
        for (char c : k.version) ok = ok && (std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_');
        long long v = 0;
        if (whole_number(p["counts"]["remotes"], 10000000, v)) k.remotes = static_cast<int>(v);
        if (whole_number(p["counts"]["buttons"], 100000000, v)) k.buttons = static_cast<int>(v);
        if (whole_number(p["size"]["download"], 1ll << 40, v)) k.download = v;
        if (whole_number(p["size"]["installed"], 1ll << 40, v)) k.installed = v;
        ok = ok && p["files"].t == J::Arr && p["files"].a.size() == 1;   // today: one archive a pack
        if (ok) {
            for (const J& f : p["files"].a) {
                IrPackFile pf;
                pf.path = f["path"].s;
                pf.sha256 = f["sha256"].s;
                const std::string tail = ".tar.gz";
                bool fok = ir_pack_path_ok(pf.path) && pf.path.size() > tail.size() && pf.path.compare(pf.path.size() - tail.size(), tail.size(), tail) == 0 &&
                           whole_number(f["bytes"], kPackMaxBytes, pf.bytes) && pf.bytes > 0 && pf.sha256.size() == 64;
                for (char c : pf.sha256) fok = fok && ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'));
                ok = ok && fok;
                k.files.push_back(std::move(pf));
            }
        }
        if (ok) out.push_back(std::move(k));
    }
    return true;
}

// ================================================================ SHA-256
namespace {
constexpr uint32_t kSha256K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be,
    0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa,
    0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85,
    0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
    0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f,
    0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
void sha256_block(uint32_t h[8], const uint8_t* b) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) w[i] = (uint32_t{b[4 * i]} << 24) | (uint32_t{b[4 * i + 1]} << 16) | (uint32_t{b[4 * i + 2]} << 8) | b[4 * i + 3];
    for (int i = 16; i < 64; ++i) {
        const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3), s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t v[8];
    std::memcpy(v, h, sizeof v);
    for (int i = 0; i < 64; ++i) {
        const uint32_t s1 = rotr(v[4], 6) ^ rotr(v[4], 11) ^ rotr(v[4], 25), ch = (v[4] & v[5]) ^ (~v[4] & v[6]);
        const uint32_t t1 = v[7] + s1 + ch + kSha256K[i] + w[i];
        const uint32_t s0 = rotr(v[0], 2) ^ rotr(v[0], 13) ^ rotr(v[0], 22), maj = (v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]);
        const uint32_t t2 = s0 + maj;
        v[7] = v[6]; v[6] = v[5]; v[5] = v[4]; v[4] = v[3] + t1;
        v[3] = v[2]; v[2] = v[1]; v[1] = v[0]; v[0] = t1 + t2;
    }
    for (int i = 0; i < 8; ++i) h[i] += v[i];
}
}  // namespace

IrSha256::IrSha256() : h_{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19}, buf_{} {}

void IrSha256::update(const void* data, size_t n) {
    const auto* p = static_cast<const uint8_t*>(data);
    total_ += n;
    while (n) {
        if (!fill_ && n >= 64) {
            sha256_block(h_, p);
            p += 64;
            n -= 64;
            continue;
        }
        const size_t take = std::min(n, sizeof buf_ - fill_);
        std::memcpy(buf_ + fill_, p, take);
        fill_ += take;
        p += take;
        n -= take;
        if (fill_ == 64) {
            sha256_block(h_, buf_);
            fill_ = 0;
        }
    }
}

std::string IrSha256::hex() {
    const uint64_t bits = total_ * 8;
    const uint8_t one = 0x80, zero = 0;
    update(&one, 1);
    while (fill_ != 56) update(&zero, 1);
    uint8_t len[8];
    for (int i = 0; i < 8; ++i) len[i] = static_cast<uint8_t>(bits >> (56 - 8 * i));
    update(len, 8);
    char out[65];
    for (int i = 0; i < 8; ++i) std::snprintf(out + 8 * i, 9, "%08x", h_[i]);
    return std::string(out, 64);
}

std::string ir_sha256_hex(const std::string& data) {
    IrSha256 s;
    s.update(data.data(), data.size());
    return s.hex();
}

// ================================================================ receiving
namespace {
// The kernel's MODE2 sample layout (linux/lirc.h; checked against that header further down).
constexpr uint32_t kMode2Space = 0x00000000, kMode2Pulse = 0x01000000, kMode2Frequency = 0x02000000,
                   kMode2Timeout = 0x03000000, kMode2Overflow = 0x04000000, kMode2Mask = 0xFF000000,
                   kMode2Value = 0x00FFFFFF;
}  // namespace

bool IrCapture::end_burst() {
    if (!t_.empty() && t_.size() % 2 == 0) t_.pop_back();   // it ends with a pulse
    if (t_.size() >= kMinTimings) done_ = true;
    else t_.clear();
    return done_;
}

bool IrCapture::quiet() { return done_ || (!t_.empty() && end_burst()); }

bool IrCapture::feed(uint32_t sample) {
    if (done_) return true;
    const uint32_t mode = sample & kMode2Mask, us = sample & kMode2Value;
    if (mode == kMode2Pulse) {
        if (t_.size() % 2 == 1) t_.back() += us;   // two pulses in a row: one pulse
        else t_.push_back(us);
    } else if (mode == kMode2Space) {
        if (t_.empty()) return false;              // the silence before the button
        if (us >= kGapUs) return end_burst();
        if (t_.size() % 2 == 0) t_.back() += us;
        else t_.push_back(us);
    } else if (mode == kMode2Timeout) {
        if (!t_.empty()) return end_burst();
    } else if (mode == kMode2Overflow) {
        t_.clear();                                // the kernel lost samples: start over
    } else if (mode != kMode2Frequency) {
        return false;                              // a kind of sample not known here
    }
    if (t_.size() >= kMaxTimings) return end_burst();
    return false;
}

// ================================================================ self-test (desktop)
#if defined(OPTIC_IR_SELFTEST) || (defined(USE_DESKTOP) && USE_DESKTOP)
int ir_self_test() {
    int pass = 0, fail = 0;
    auto check = [&](bool ok, const std::string& what) {
        std::printf("  %s  %s\n", ok ? "ok  " : "FAIL", what.c_str());
        ok ? ++pass : ++fail;
    };
    auto parsed = [](const char* proto, uint32_t a, uint32_t c) {
        IrSignal s;
        s.protocol = proto;
        s.address = a;
        s.command = c;
        return s;
    };
    // encode -> decode gives the same protocol, address and command; also with timings bent the
    // way a receiver bends them (marks longer, spaces shorter)
    auto round_trip = [&](const char* proto, uint32_t a, uint32_t c, bool toggle = false) {
        const IrSignal s = parsed(proto, a, c);
        std::vector<uint32_t> t;
        uint32_t hz = 0;
        float duty = 0;
        std::string why;
        char what[96];
        std::snprintf(what, sizeof what, "%s %X/%X%s", proto, a, c, toggle ? " (toggle)" : "");
        if (!ir_encode(s, t, hz, duty, &why, toggle)) { check(false, std::string(what) + ": encode: " + why); return; }
        IrSignal d;
        const bool ok = ir_decode(t, d) && d.protocol == proto && d.address == a && d.command == c;
        check(ok, std::string(what) + ": encode -> decode" + (ok ? "" : " gave " + ir_describe(d)));
        std::vector<uint32_t> bent = t;
        for (size_t i = 0; i < bent.size(); ++i) bent[i] = i % 2 == 0 ? bent[i] + 90 : bent[i] - 90;
        IrSignal e;
        const bool ok2 = ir_decode(bent, e) && e.protocol == proto && e.address == a && e.command == c;
        check(ok2, std::string(what) + ": decode with marks +90 us, spaces -90 us");
        check(t.size() % 2 == 1 && std::find(t.begin(), t.end(), 0u) == t.end(), std::string(what) + ": odd count, no zero");
    };
    std::printf("[ir self-test] round trips\n");
    round_trip("NEC", 0x04, 0x08);
    round_trip("NEC", 0xFF, 0x00);
    round_trip("NECext", 0x7F00, 0x6A95);
    round_trip("NEC42", 0x1A5, 0x3C);
    round_trip("NEC42ext", 0x2ABCDEF, 0x1234);
    round_trip("Samsung32", 0x07, 0x02);
    round_trip("Samsung32", 0xE0, 0xF1);
    round_trip("SIRC", 0x01, 0x15);
    round_trip("SIRC15", 0x1A, 0x7C);
    round_trip("SIRC20", 0x103A, 0x2B);
    round_trip("RC5", 0x00, 0x01);
    round_trip("RC5", 0x1F, 0x3F, true);
    round_trip("RC5", 0x05, 0x2A, true);
    round_trip("RC5X", 0x13, 0x0C);
    round_trip("RC6", 0x00, 0x0C);
    round_trip("RC6", 0x04, 0xA5, true);
    round_trip("RC6", 0xFF, 0xFF);
    round_trip("RC6", 0x00, 0x00, true);
    round_trip("Kaseikyo", 0x02200280, 0x13D);
    round_trip("RCA", 0x0F, 0x54);

    std::printf("[ir self-test] known waveforms\n");
    std::vector<uint32_t> t;
    uint32_t hz = 0;
    float duty = 0;
    {   // NEC 04/08: the address byte 0x04 goes out least significant bit first
        ir_encode(parsed("NEC", 0x04, 0x08), t, hz, duty);
        const std::vector<uint32_t> head{9000, 4500, 560, 560, 560, 560, 560, 1690, 560, 560};
        check(t.size() == 67 && std::equal(head.begin(), head.end(), t.begin()) && hz == 38000, "NEC 04/08: 67 timings, 38 kHz, starts 9000 4500 0 0 1 0");
        uint32_t sum = 0;
        for (uint32_t d : t) sum += d;
        check(sum == 9000 + 4500 + 32 * 560 + 16 * 560 + 16 * 1690 + 560, "NEC 04/08: lasts 67.98 ms");
    }
    {   // RC5 address 0, command 1, toggle 0, worked out by hand from the RC5 bit rules
        ir_encode(parsed("RC5", 0, 1), t, hz, duty);
        std::vector<uint32_t> want{889, 889, 1778};
        for (int i = 0; i < 20; ++i) want.push_back(889);
        want.push_back(1778);
        want.push_back(889);
        check(t == want && hz == 36000, "RC5 00/01: the hand-made waveform, 36 kHz");
    }
    {   // RC6 address 0, command 0, toggle 0: leader, start, then the double-width toggle
        ir_encode(parsed("RC6", 0, 0), t, hz, duty);
        const std::vector<uint32_t> head{2666, 889, 444, 888, 444, 444, 444, 444, 444, 888, 888, 444};
        check(t.size() >= head.size() && std::equal(head.begin(), head.end(), t.begin()) && hz == 36000, "RC6 00/00: leader, start, mode, wide toggle");
    }
    {   // SIRC: three frames 45 ms apart, 40 kHz
        ir_encode(parsed("SIRC", 0x01, 0x15), t, hz, duty);
        uint32_t first = 0;
        for (size_t i = 0; i < 26; ++i) first += t[i];
        check(t.size() == 3 * 26 - 1 && first == 45000 && hz == 40000 && t[0] == 2400 && t[2] == 1200, "SIRC 01/15: 3 frames, 45 ms period, 40 kHz");
    }
    {   // Pioneer: the frame twice
        ir_encode(parsed("Pioneer", 0xA5, 0x1C), t, hz, duty);
        check(t.size() == 2 * 67 + 1 && t[67] == 26500 && hz == 40000, "Pioneer A5/1C: 2 frames, 26.5 ms apart, 40 kHz");
    }
    {   // codes that are widely published, to check the bit order against something other than
        // this file's own decoder: Samsung TV power E0E040BF, Panasonic TV power 40040100BCBD
        // (both written most significant bit first), Sony TV power A90
        uint64_t bits = 0;
        int n = 0;
        auto msb_first = [](uint64_t v, int count) {
            uint64_t r = 0;
            for (int i = 0; i < count; ++i) r = (r << 1) | ((v >> i) & 1);
            return r;
        };
        ir_encode(parsed("Samsung32", 0x07, 0x02), t, hz, duty);
        check(pdm_decode(t, kSamsung, bits, n) && n == 32 && msb_first(bits, 32) == 0xE0E040BFull, "Samsung32 07/02 is the well-known E0E040BF");
        ir_encode(parsed("Kaseikyo", 0x00200280, 0x3D0), t, hz, duty);
        check(pdm_decode(t, kKaseikyo, bits, n) && n == 48 && msb_first(bits, 48) == 0x40040100BCBDull, "Kaseikyo 200280/3D0 is Panasonic's 40040100BCBD");
        ir_encode(parsed("SIRC", 0x01, 0x15), t, hz, duty);
        uint32_t sony = 0;
        for (size_t i = 2; i < 25; i += 2) sony = (sony << 1) | (t[i] == 1200 ? 1u : 0u);
        check(sony == 0xA90, "SIRC 01/15 is Sony's A90");
    }
    {
        std::string why;
        const bool refused = !ir_encode(parsed("Denon", 1, 2), t, hz, duty, &why);
        check(refused && why == "Can't send this one (protocol Denon)", "unknown protocol: \"" + why + "\"");
        check(ir_can_send("Kaseikyo") && !ir_can_send("Denon"), "ir_can_send");
        IrSignal junk;
        check(!ir_decode({9000, 2250, 560}, junk) && !ir_decode({300, 400, 300, 5000, 800, 120, 90, 2000, 1000}, junk), "noise and an NEC repeat mark do not decode");
    }

    std::printf("[ir self-test] .ir files\n");
    {
        std::vector<IrSignal> in;
        in.push_back(parsed("NEC", 0x04, 0x08));
        in.back().name = "Power";
        in.push_back(parsed("Kaseikyo", 0x02200280, 0x13D));
        in.back().name = "Vol up";
        IrSignal raw;
        raw.name = "Swing";
        raw.raw = true;
        raw.frequency = 36000;
        raw.duty = 0.25f;
        raw.data = {3400, 1700, 420, 1280, 420, 430, 420, 12000, 3400};
        in.push_back(raw);
        const std::string text = ir_file_write(in);
        std::vector<IrSignal> back;
        const bool ok = ir_file_parse(text, back) && back.size() == 3;
        check(ok, "write -> read: 3 signals");
        if (ok) {
            check(back[0].name == "Power" && !back[0].raw && back[0].protocol == "NEC" && back[0].address == 0x04 && back[0].command == 0x08, "parsed signal comes back the same");
            check(back[1].address == 0x02200280 && back[1].command == 0x13D, "4-byte address comes back the same");
            check(back[2].name == "Swing" && back[2].raw && back[2].frequency == 36000 && std::fabs(back[2].duty - 0.25f) < 1e-4f && back[2].data == raw.data, "raw signal comes back the same");
        }
        check(text.find("address: 80 02 20 02\n") != std::string::npos && text.find("data: 3400 1700 420") != std::string::npos, "the text is Flipper's layout");
    }
    {
        std::vector<IrSignal> sony;
        const bool ok = ir_file_parse(kSonyTvFile, sony);
        check(ok && sony.size() == 7, "Flipper-IRDB TVs/Sony/SonyTV.ir (excerpt): 7 buttons");
        if (sony.size() == 7) {
            check(sony[0].name == "On_off" && sony[0].protocol == "SIRC" && sony[0].address == 1 && sony[0].command == 0x15, "its first button is On_off, SIRC 01/15");
            check(sony[1].name == "Netflix" && sony[1].protocol == "SIRC15" && sony[1].address == 0x1A && sony[1].command == 0x7C, "its second is Netflix, SIRC15 1A/7C");
            bool all = true;
            for (const IrSignal& s : sony) all = all && ir_encode(s, t, hz, duty);
            check(all, "every button in it can be sent");
        }
        std::vector<IrSignal> none;
        check(!ir_file_parse("<html>404</html>", none) && none.empty(), "something that is not a .ir file is refused");
        const char lib[] = "Filetype: IR library file\r\nVersion: 1\r\n#\r\nname: Power\r\ntype: raw\r\nfrequency: 38000\r\nduty_cycle: 0.330000\r\ndata: 100 200 300\r\n";
        check(ir_file_parse(lib, none) && none.size() == 1 && none[0].data.size() == 3, "a library file with Windows line ends");
    }

    std::printf("[ir self-test] writing to the kernel in pieces\n");
    {
        std::vector<uint32_t> gaps;
        ir_encode(parsed("SIRC", 0x01, 0x15), t, hz, duty);
        check(ir_split_for_lirc(t, gaps).size() == 1 && gaps.size() == 1 && gaps[0] == 0, "a 3-frame Sony signal goes in one write");
        std::vector<uint32_t> big;
        for (int f = 0; f < 12; ++f) {
            for (int i = 0; i < 40; ++i) big.push_back(i % 2 == 0 ? 600 : 1200);
            big.push_back(500);
            big.push_back(90000);
        }
        big.pop_back();
        const auto pieces = ir_split_for_lirc(big, gaps);
        uint64_t sum = 0, want = 0;
        bool ok = pieces.size() == gaps.size() && pieces.size() > 1;
        for (size_t i = 0; i < pieces.size(); ++i) {
            uint64_t s = 0;
            for (uint32_t d : pieces[i]) s += d;
            ok = ok && pieces[i].size() % 2 == 1 && s <= 400000 && (i + 1 == pieces.size() ? gaps[i] == 0 : gaps[i] == 90000);
            sum += s + gaps[i];
        }
        for (uint32_t d : big) want += d;
        check(ok && sum == want, "1.4 s of signal: cut at the long gaps, nothing lost, each piece odd and under 0.4 s");
    }
    std::printf("[ir self-test] samples from the receiver\n");
    {
        ir_encode(parsed("NEC", 0x04, 0x08), t, hz, duty);
        auto frame = [&](IrCapture& c) {   // the NEC frame as the kernel would hand it over
            bool got = false;
            for (size_t i = 0; i < t.size(); ++i) got = c.feed((i % 2 == 0 ? kMode2Pulse : kMode2Space) | t[i]) || got;
            return got;
        };
        IrCapture a;
        a.feed(kMode2Space | 500000);              // the silence before
        check(!a.started(), "the silence before a button is not part of it");
        check(!frame(a) && a.started() && !a.done(), "a frame alone is not finished yet");
        check(a.feed(kMode2Timeout | 75000) && a.done() && a.timings() == t, "a timeout sample ends it: the same 67 timings");
        IrSignal d;
        check(ir_decode(a.timings(), d) && d.protocol == "NEC" && d.address == 4 && d.command == 8, "and they decode as NEC 04/08");

        IrCapture b;                               // noise first, then the button, then a held-key repeat
        b.feed(kMode2Pulse | 300);
        b.feed(kMode2Space | 200);
        b.feed(kMode2Pulse | 100);
        check(!b.feed(kMode2Timeout | 75000) && !b.started(), "a 3-sample burst is dropped as noise");
        frame(b);
        check(b.feed(kMode2Space | 96000) && b.timings() == t, "a long space ends it too");
        check(b.feed(kMode2Pulse | 9000) && b.timings() == t, "what comes after is left out");

        IrCapture c;                               // samples lost half way: start again
        for (size_t i = 0; i < 20; ++i) c.feed((i % 2 == 0 ? kMode2Pulse : kMode2Space) | t[i]);
        c.feed(kMode2Overflow);
        check(!c.started(), "an overflow sample throws the half frame away");
        frame(c);
        c.feed(kMode2Frequency | 38000);
        check(!c.done() && c.quiet() && c.timings() == t, "no more samples for a while ends it as well");

        IrCapture e;                               // pulses split in two, a space split in two
        e.feed(kMode2Pulse | 4000);
        e.feed(kMode2Pulse | 5000);
        e.feed(kMode2Space | 2000);
        e.feed(kMode2Space | 2500);
        for (size_t i = 2; i < t.size(); ++i) e.feed((i % 2 == 0 ? kMode2Pulse : kMode2Space) | t[i]);
        check(e.quiet() && e.timings() == t, "split pulses and spaces are joined");

        IrCapture f;                               // something that never stops
        bool full = false;
        for (int i = 0; i < 3000 && !full; ++i) full = f.feed((i % 2 == 0 ? kMode2Pulse : kMode2Space) | 500);
        check(full && f.timings().size() % 2 == 1 && f.timings().size() <= IrCapture::kMaxTimings, "an endless signal is cut at 1024 timings");
    }
    check(ir_safe_name("../../etc/passwd") == "etcpasswd" && ir_safe_name("  Sony_Bravia.ir ") == "Sony_Bravia.ir" && ir_safe_name("...").empty(), "file names are made safe");


    std::printf("[ir self-test] find my remote: what a heard button is called in the database\n");
    auto same = [](const IrCode& k, const char* proto, uint32_t a, uint32_t c) { return k.protocol == proto && k.address == a && k.command == c; };
    {
        check(same(ir_canonical("NECext", 0xFB04, 0xF708), "NEC", 0x04, 0x08), "NECext FB04/F708 is plain NEC 04/08");
        check(same(ir_canonical("NECext", 0x7F00, 0x6A95), "NECext", 0x7F00, 0x6A95), "NECext 7F00/6A95 stays NECext, both 16 bits");
        check(same(ir_canonical("NECext", 0x7F00, 0x15), "NECext", 0x7F00, 0x15), "NECext with a one-byte command is not the same button as 15/EA");
        check(same(ir_canonical("SIRC15", 0x1A1A, 0xFC), "SIRC15", 0x1A, 0x7C) && same(ir_canonical("RC5X", 0x25, 0x4C), "RC5X", 0x05, 0x0C),
              "addresses and commands are cut to what a frame carries");
        check(ir_canonical("Denon", 1, 2).protocol.empty(), "a protocol not known here has no form");
        // lines as they stand in Flipper-IRDB, through the file parser, out as timings, back
        // through the decoder: the heard button must be called what the file calls it
        const char real[] =
            "Filetype: IR signals file\nVersion: 1\n"
            "#\nname: Power\ntype: parsed\nprotocol: NEC\naddress: 04 00 00 00\ncommand: 08 00 00 00\n"             // TVs/LG/LG.ir
            "#\nname: Power\ntype: parsed\nprotocol: Samsung32\naddress: 07 00 00 00\ncommand: 02 00 00 00\n"       // TVs/Samsung/Samsung.ir
            "#\nname: Power\ntype: parsed\nprotocol: Kaseikyo\naddress: 80 02 20 00\ncommand: D0 03 00 00\n"        // TVs/Panasonic/Panasonic_TC-P50S2.ir
            "#\nname: Power\ntype: parsed\nprotocol: SIRC\naddress: 01 00 00 00\ncommand: 15 00 00 00\n"            // TVs/Sony/Sony_Bravia.ir
            "#\nname: Power\ntype: parsed\nprotocol: NECext\naddress: BA 4B 00 00\ncommand: 4C B3 00 00\n";         // Audio_and_Video_Receivers/Philips/Bose_LifestyleV35.ir
        std::vector<IrSignal> lines;
        ir_file_parse(real, lines);
        bool ok = lines.size() == 5;
        std::string said;
        for (const IrSignal& b : lines) {
            IrSignal heard;
            const bool one = ir_encode(b, t, hz, duty) && ir_decode(t, heard) && !ir_lookup_keys(heard).empty() &&
                             same(ir_lookup_keys(heard)[0], b.protocol.c_str(), b.address, b.command);
            ok = ok && one;
            said += (said.empty() ? "" : ", ") + ir_describe(b);
        }
        check(ok, "real database lines come back from the decoder under the same name: " + said);
        IrSignal heard;
        ir_encode(parsed("Pioneer", 0xA5, 0x1C), t, hz, duty);
        const bool nec = ir_decode(t, heard) && heard.protocol == "NEC";
        const auto keys = ir_lookup_keys(heard);
        check(nec && keys.size() == 2 && same(keys[0], "NEC", 0xA5, 0x1C) && same(keys[1], "Pioneer", 0xA5, 0x1C),
              "a Pioneer remote is heard as NEC: looked up under both");
        IrSignal raw;
        raw.raw = true;
        check(ir_lookup_keys(raw).empty() && ir_lookup_keys(parsed("XMP-1", 1, 2)).empty(), "raw timings and unknown protocols can't be looked up");
    }
    std::printf("[ir self-test] find my remote: the lookup list\n");
    {
        const IrIndex ix = demo_index();
        check(ix.files.size() == 12 && ix.db_files == 12 && ix.groups.size() == 4 && ix.codes == 21 + 5 + 1 + 1 && ix.raws.size() == 4 + 7 + 6 + 5,
              "a list made from 12 files: 4 groups, 28 codes, 22 raw recordings");
        const std::string text = ir_index_write(ix);
        IrIndex back;
        check(ir_index_parse(text, back) && ir_index_write(back) == text && back.files.size() == 12 && back.files[8].path == "TVs/LG/LG_32LN5406.ir" && back.files[8].buttons == 16 &&
                  back.version == 2 && back.raws.size() == 22 && back.raws[4].name == "Off" && back.files[back.raws[4].file].path == "ACs/Panasonic/Panasonic_A75C4187.ir",
              "written and read back: the same list");
        IrIndex none;
        check(!ir_index_parse(text.substr(0, text.size() - 9), none) && none.files.empty() && !ir_index_parse("", none) && !ir_index_parse("<html>404</html>", none),
              "a cut-off list and something that is no list are refused");
        std::string wrong = text;
        const size_t g = wrong.find("\nG NEC 4 7\n");
        if (g != std::string::npos) wrong.replace(g, 11, "\nG NEC 4 6\n");
        check(g != std::string::npos && !ir_index_parse(wrong, none), "a list whose counts do not add up is refused");
        wrong = text;
        const size_t up = wrong.find("\n/TVs/LG\n");
        if (up != std::string::npos) wrong.replace(up, 9, "\n/../etc\n");
        check(up != std::string::npos && !ir_index_parse(wrong, none), "a list with a path that climbs out is refused");

        int all = 0;
        std::vector<IrSignal> pressed{parsed("NEC", 0x04, 0x08)};
        std::vector<IrMatch> m = ir_index_match(back, pressed, &all);
        check(m.size() == 6 && all == 6 && m[0].path == "TVs/LG/LG_AKB75095308.ir" && m[0].buttons == 17 && m[1].path == "TVs/LG/LG_32LN5406.ir" &&
                  m[5].path == "Monitors/LG/LG_27GR95QE.ir" && m[0].button == "Power" && m[2].path == "TVs/LG/LG.ir" && m[2].button == "Power",
              "NEC 04/08: six remotes, the one with most buttons first, the button is Power");
        pressed.push_back(parsed("NEC", 0x04, 0x7C));
        m = ir_index_match(back, pressed, &all);
        check(m.size() == 6 && all == 2 && m[0].path == "TVs/LG/LG_AKB75095308.ir" && m[0].matched == 2 && m[0].button == "Home" &&
                  m[1].path == "TVs/LG/LG_webOS_Magic.ir" && m[1].matched == 2 && m[2].path == "TVs/LG/LG_32LN5406.ir" && m[2].matched == 1 && m[2].button == "Power",
              "then NEC 04/7C: two have both and come first (5 buttons before 16), the rest follow");
        pressed.push_back(parsed("NEC", 0x04, 0xE3));
        m = ir_index_match(back, pressed, &all);
        check(m.size() == 6 && all == 0 && m[0].path == "TVs/LG/LG_AKB75095308.ir" && m[0].matched == 2, "a third button no remote has: none has all, the order stays");
        check(ir_index_match(back, {parsed("NECext", 0xFB04, 0xF708)}, &all).size() == 6 && ir_index_match(back, {parsed("NEC", 0x55, 0x01)}, &all).empty() && all == 0,
              "the same button under its long name finds the same six; an unknown one finds none");
        m = ir_index_match(back, {parsed("SIRC15", 0x1A, 0x7C)});
        check(m.size() == 1 && m[0].path == "TVs/Sony/SonyTV.ir" && m[0].button == "Netflix" && m[0].buttons == 7, "SIRC15 1A/7C is SonyTV's Netflix");
    }
    std::printf("[ir self-test] raw recordings: reading them without their protocol\n");
    auto bits_of = [](const IrRawFrame& f) {
        std::string b;
        for (size_t i = 0; i < f.bits; ++i) b += raw_bit(f, i) ? '1' : '0';
        return b;
    };
    // the timings as a receiver might hand them over: all of them scaled, marks longer and spaces
    // shorter by `bias`, and each one off by up to `jitter` percent (a fixed pseudo-random row)
    auto heard = [](std::vector<uint32_t> t, uint32_t percent, int bias, uint32_t jitter = 0) {
        uint32_t seed = 12345;
        for (size_t i = 0; i < t.size(); ++i) {
            seed = seed * 1103515245u + 12345u;
            const uint32_t j = jitter ? 100 - jitter + (seed >> 16) % (2 * jitter + 1) : 100;
            t[i] = static_cast<uint32_t>(std::max<int64_t>(50, static_cast<int64_t>(uint64_t{t[i]} * percent / 100 * j / 100) + (i % 2 == 0 ? bias : -bias)));
        }
        return t;
    };
    auto alike = [](const IrRawRead& a, const IrRawRead& b, int want_distance) {
        int d = 0, h = 0;
        return ir_raw_distance(a, b, d, h) && d == want_distance;
    };
    {
        // pulse distance: a 48-bit frame of this file's own making, bits 1010 0110 ...
        const uint64_t code = 0x8F12C3A55A65ull;
        Wave w;
        pdm_frame(w, kNec, code, 48);
        const std::vector<uint32_t> pd = w.done();
        const IrRawRead r = ir_raw_read(pd);
        std::string want;
        for (int i = 0; i < 48; ++i) want += (code >> i) & 1 ? '1' : '0';
        check(r.kind == 'D' && r.frames.size() == 1 && r.frames[0].bits == 48 && bits_of(r.frames[0]) == want &&
                  r.frames[0].header_mark == ir_raw_bucket(9000) && r.frames[0].header_space == ir_raw_bucket(4500),
              "pulse distance, 48 bits: one frame, its header and every bit (" + ir_raw_signature(r) + ")");
        check(ir_raw_bucket(99) == 1 && ir_raw_bucket(100) == 1 && ir_raw_bucket(119) == 2 && ir_raw_bucket(200) == 5 && ir_raw_bucket(9000) == 26 && ir_raw_bucket(0xFFFFFF) == 61,
              "durations on the quarter-octave scale: 100 us is 1, 200 us is 5, 9 ms is 26");
        bool same = true;
        for (uint32_t pc : {75u, 90u, 110u, 125u}) same = same && alike(ir_raw_read(heard(pd, pc, 0)), r, 0);
        check(same, "the same frame 25 % faster and 25 % slower reads the same");
        check(alike(ir_raw_read(heard(pd, 100, 120)), r, 0) && alike(ir_raw_read(heard(pd, 100, -100)), r, 0), "and with marks 120 us longer, spaces as much shorter (and the other way)");
        check(alike(ir_raw_read(heard(pd, 100, 0, 25)), r, 0) && alike(ir_raw_read(heard(pd, 110, 60, 15)), r, 0), "and with every timing off by up to 25 % on its own");
        std::vector<uint32_t> clipped = pd;
        clipped.resize(clipped.size() - 2);   // the closing mark was lost: the last bit's space is silence
        const IrRawRead c = ir_raw_read(clipped);
        check(c.frames.size() == 1 && c.frames[0].bits == 47 && alike(c, r, 1) && alike(r, c, 1), "its last pulse clipped away: 47 bits, one bit away from the whole frame");
        std::vector<uint32_t> merged = pd;
        merged.back() += 6000;                // the closing mark ran into something else
        check(alike(ir_raw_read(merged), r, 0), "its last pulse merged with a long one: still the same");
        std::vector<uint32_t> zeros = pd;
        zeros.insert(zeros.begin() + 10, {0u, 0u});
        check(ir_raw_read(zeros) == r && ir_raw_read({}).kind == 0 && ir_raw_read({0, 500, 0}).kind == 0, "zero-long entries change nothing; nothing reads as nothing");

        // held down: the frame three times, 40 ms apart, the last one cut off; then A B A B
        std::vector<uint32_t> held = pd;
        for (int i = 0; i < 2; ++i) {
            held.push_back(40000);
            held.insert(held.end(), pd.begin(), i == 0 ? pd.end() : pd.begin() + 41);
        }
        check(ir_raw_read(held) == r, "sent three times while the key is held (the last one cut off): counted once");
        Wave w2;
        pdm_frame(w2, kNec, code ^ 0xFF00, 48);
        const std::vector<uint32_t> other = w2.done();
        std::vector<uint32_t> abab;
        for (int i = 0; i < 4; ++i) {
            if (i) abab.push_back(30000);
            abab.insert(abab.end(), i % 2 ? other.begin() : pd.begin(), i % 2 ? other.end() : pd.end());
        }
        const IrRawRead two = ir_raw_read(abab);
        check(two.kind == 'D' && two.frames.size() == 2 && two.frames[0] == r.frames[0] && two.frames[1] == ir_raw_read(other).frames[0], "two frames sent twice over (A B A B): two frames");
        std::vector<uint32_t> later = pd;
        later.push_back(90000);
        later.insert(later.end(), other.begin(), other.end());
        check(ir_raw_read(later) == r, "what comes after 75 ms of silence is not part of the button (as the receiver cuts it)");
        std::vector<uint32_t> noise{300, 200, 100, 80000};
        noise.insert(noise.end(), pd.begin(), pd.end());
        check(ir_raw_read(noise) == r, "a burst of noise before it is passed over");

        // pulse width: Sony's 20-bit frame (three times, as it is sent)
        ir_encode(parsed("SIRC20", 0x103A, 0x2B), t, hz, duty);
        const IrRawRead sony = ir_raw_read(t);
        const uint32_t sbits = 0x2B | (0x103Au << 7);
        want.clear();
        for (int i = 0; i < 20; ++i) want += (sbits >> i) & 1 ? '1' : '0';
        check(sony.kind == 'W' && sony.frames.size() == 1 && bits_of(sony.frames[0]) == want && sony.frames[0].header_mark == ir_raw_bucket(2400),
              "pulse width (Sony, 20 bits, sent three times): one frame, every bit (" + ir_raw_signature(sony) + ")");
        check(alike(ir_raw_read(heard(t, 80, 0)), sony, 0) && alike(ir_raw_read(heard(t, 120, 50)), sony, 0) && alike(ir_raw_read(heard(t, 100, 0, 12)), sony, 0),
              "the same 20 % faster, slower and with jitter");
        std::vector<uint32_t> cut(t.begin(), t.begin() + 39);   // the last (data) pulse lost
        check(alike(ir_raw_read(cut), sony, 1), "pulse width with its last pulse lost: one bit away");

        // bi-phase: RC5 and RC6; one command bit changed is the same structure, a little away
        ir_encode(parsed("RC5", 0x05, 0x2A), t, hz, duty);
        const IrRawRead rc5 = ir_raw_read(t);
        std::vector<uint32_t> t2;
        ir_encode(parsed("RC5", 0x05, 0x2B), t2, hz, duty);
        int d = 0, h = 0;
        check(rc5.kind == 'B' && rc5.frames.size() == 1 && rc5.frames[0].header_mark == 0 && rc5.frames[0].bits >= 26 && rc5.frames[0].bits <= 28 &&
                  ir_raw_distance(rc5, ir_raw_read(t2), d, h) && d == 1 && h == 2 && alike(ir_raw_read(heard(t, 115, 40)), rc5, 0) && alike(ir_raw_read(heard(t, 85, -40, 8)), rc5, 0),
              "bi-phase (RC5): the levels, half bit by half bit; another command is 2 half bits away (" + ir_raw_signature(rc5) + ")");
        ir_encode(parsed("RC6", 0x04, 0xA5), t, hz, duty);
        const IrRawRead rc6 = ir_raw_read(t);
        check(rc6.kind == 'B' && rc6.frames.size() == 1 && rc6.frames[0].header_mark == ir_raw_bucket(2666) && alike(ir_raw_read(heard(t, 110, 30)), rc6, 0),
              "bi-phase with a leader (RC6) (" + ir_raw_signature(rc6) + ")");

        // pulse and pause both carry a bit (not on one grid)
        std::vector<uint32_t> both;
        const char* mb = "1001110100101100";
        for (int i = 0; mb[i]; ++i) {
            both.push_back(mb[i] == '1' ? 1000 : 400);
            both.push_back(i % 3 == 0 ? 1250 : 500);
        }
        both.push_back(400);
        const IrRawRead m = ir_raw_read(both);
        want.clear();
        for (int i = 0; mb[i]; ++i) want += std::string(1, mb[i]) + (i % 3 == 0 ? "1" : "0");
        check(m.kind == 'M' && m.frames.size() == 1 && bits_of(m.frames[0]) == want + "0" && alike(ir_raw_read(heard(both, 90, 30)), m, 0), "pulse and pause both carry a bit: two bits a pair (" + ir_raw_signature(m) + ")");

        // not bit-coded: a short toggle keeps its durations, coarsely
        const std::vector<uint32_t> toggle{6500, 3400, 850, 3400, 850, 850, 850};
        const IrRawRead tg = ir_raw_read(toggle);
        check(tg.kind == 'T' && tg.frames.empty() && tg.timing.size() == 7 && tg.timing[0] == ir_raw_bucket(6500) && alike(ir_raw_read(heard(toggle, 108, 20)), tg, 0) &&
                  alike(ir_raw_read({6500, 3400, 850, 850, 850, 3400, 850}), tg, 2) && !ir_raw_distance(tg, ir_raw_read({6500, 3400, 850, 3400, 850}), d, h),
              "a short toggle: seven durations; the same one again is 0 away, another 2, a shorter one is not alike (" + ir_raw_signature(tg) + ")");

        // the signature: every read above, out and back
        bool round = true;
        for (const IrRawRead* x : {&r, &c, &two, &sony, &rc5, &rc6, &m, &tg}) {
            IrRawRead back;
            round = round && ir_raw_from_signature(ir_raw_signature(*x), back) && back == *x;
        }
        IrRawRead junk;
        check(round && ir_raw_signature(r) == "DqmM:" + ir_raw_signature(r).substr(5) && ir_raw_signature(r).size() == 5 + 8, "signatures read back the same; 48 bits take 8 letters");
        check(!ir_raw_from_signature("", junk) && !ir_raw_from_signature("Xrn8:00", junk) && !ir_raw_from_signature("Drn8:0", junk) && !ir_raw_from_signature("Drn8:000", junk) &&
                  !ir_raw_from_signature("Drn8:0f", junk) && !ir_raw_from_signature("Drn8:00,", junk) && !ir_raw_from_signature("Drn0:", junk) && !ir_raw_from_signature("T0", junk) &&
                  !ir_raw_from_signature("Drn8:0!", junk) && junk.kind == 0 && ir_raw_from_signature("Drn8:f0", junk) && junk.frames[0].data[0] == 0x3C,
              "damaged signatures are refused (unknown kind, letters missing or too many, bits past the end)");
    }
    std::printf("[ir self-test] raw recordings: how far apart, and which remote\n");
    {
        // air-conditioner frames: 8 fixed bytes, then 19 of state ending in their sum
        const IrRawRead cool24 = ir_raw_read(demo_ac(0x00, 0x31, 24, 0xAF)), cool25 = ir_raw_read(demo_ac(0x00, 0x31, 25, 0xAF)),
                        heat20 = ir_raw_read(demo_ac(0x00, 0x41, 20, 0xAF)), model2 = ir_raw_read(demo_ac(0x02, 0x31, 24, 0xAF));
        int d = 0, h = 0;
        check(cool24.kind == 'D' && cool24.frames.size() == 2 && cool24.frames[0].bits == 64 && cool24.frames[1].bits == 152, "an air conditioner's signal: two frames, 64 and 152 bits");
        const bool one = ir_raw_distance(cool24, cool25, d, h) && d == 1;
        const int h1 = h;
        check(one && h1 >= 2, "one degree warmer: 1 byte away (the checksum changes too and is not counted), " + std::to_string(h1) + " bits");
        check(ir_raw_distance(cool24, heat20, d, h) && d == 2 && ir_raw_distance(cool24, model2, d, h) && d == 1 && ir_raw_distance(cool24, cool24, d, h) && d == 0 && h == 0,
              "mode and degrees changed: 2 bytes; another model byte: 1; itself: 0");
        IrRawRead sum = cool24;   // only the last byte differs: that does count
        sum.frames[1].data[18] ^= 0x10;
        IrRawRead head = cool24;  // a different header: not alike at all
        head.frames[0].header_mark = ir_raw_bucket(9000);
        IrRawRead longer = cool24;
        longer.frames[0].bits = 65;
        longer.frames[0].data.push_back(0);
        check(ir_raw_distance(cool24, sum, d, h) && d == 1 && h == 1 && !ir_raw_distance(cool24, head, d, h) && !ir_raw_distance(cool24, longer, d, h) && !ir_raw_distance(cool24, IrRawRead{}, d, h),
              "a wrong last byte alone counts; another header, or a first frame of another length, is another structure");
        check(ir_raw_like(1, 0, 0, 0, 216) == IrLike::VeryClose && ir_raw_like(1, 0, 1, 5, 216) == IrLike::VeryClose && ir_raw_like(1, 0, 2, 5, 216) == IrLike::Close &&
                  ir_raw_like(2, 0, 2, 9, 432) == IrLike::VeryClose && ir_raw_like(1, 0, 1, 4, 16) == IrLike::Family && ir_raw_like(1, 0, 5, 9, 216) == IrLike::Family &&
                  ir_raw_like(2, 1, 0, 0, 432) == IrLike::Family && std::string(ir_like_word(IrLike::Close)) == "Close" && std::string(ir_like_word(IrLike::Exact)).empty(),
              "the words: very close (a byte a press, a tenth of the bits), close (four bytes, a fifth), else same family");

        // which remote: the demo's list, an air conditioner set to a state no file has
        const IrIndex ix = demo_index();
        int all = 0;
        const IrRawRead press1 = ir_raw_read(heard(demo_ac(0x00, 0x31, 25, 0xAF), 100, 60));
        std::vector<IrMatch> m = ir_raw_match(ix, {press1}, &all);
        check(m.size() == 4 && all == 4 && m[0].path == "ACs/Panasonic/Panasonic_A75C4187.ir" && m[0].like == IrLike::VeryClose && m[0].distance == 1 && m[0].button == "Cool_24" &&
                  m[1].path == "ACs/Panasonic/Panasonic_CS-E9HKR.ir" && m[1].like == IrLike::Close && m[1].distance == 2 && m[2].path == "ACs/Panasonic/Panasonic_CWA75C4179.ir" &&
                  m[2].distance == 2 && m[2].bits > m[1].bits && m[3].path == "ACs/Daikin/Daikin_ARC480A53.ir" && m[3].like == IrLike::Family,
              "cool 25: the same model first (very close, nearest to its Cool_24), its two cousins (close), the other make last (same family)");
        const IrRawRead press2 = ir_raw_read(heard(demo_ac(0x00, 0x41, 20, 0xAF), 100, 60));
        m = ir_raw_match(ix, {press1, press2}, &all);
        check(m.size() == 4 && m[0].path == "ACs/Panasonic/Panasonic_A75C4187.ir" && m[0].matched == 2 && m[0].button == "Heat_22" && m[0].distance == 2 && m[0].like == IrLike::VeryClose && m[1].distance > m[0].distance,
              "then heat 20: still first, 2 bytes over both presses, the others further");
        IrFound f = ir_find(ix, {{parsed("NEC", 0x04, 0x08), true, {}}});
        check(!f.closest && f.matches.size() == 6 && f.matches[0].like == IrLike::Exact, "the rule: a button that decodes and is in the list is looked up code for code");
        Wave w;
        pdm_frame(w, kNec, 0x55 | (0xAAu << 8) | (0x01u << 16) | (0xFEu << 24), 32);
        f = ir_find(ix, {{parsed("NEC", 0x55, 0x01), true, ir_raw_read(w.done())}});
        check(!f.closest && f.matches.empty(), "one that decodes, is in no list and is like no recording: no match");
        f = ir_find(ix, {{IrSignal{}, false, press1}});
        check(f.closest && f.matches.size() == 4 && f.with_all == 4 && f.matches[0].like == IrLike::VeryClose, "one that does not decode: by likeness");
        f = ir_find(ix, {{IrSignal{}, false, press1}, {parsed("NEC", 0x04, 0x08), true, {}}});
        check(!f.closest && f.matches.size() == 6 && f.with_all == 0, "then a button that is in the list: code for code again (no remote has both)");

        // two presses that differ should not both lean on one recording
        IrIndexMaker maker;
        auto file_of = [](std::vector<std::vector<uint32_t>> signals) {
            std::vector<IrSignal> b;
            for (auto& t3 : signals) {
                IrSignal s;
                s.name = "S" + std::to_string(b.size());
                s.raw = true;
                s.data = std::move(t3);
                b.push_back(std::move(s));
            }
            return ir_file_write(b);
        };
        maker.add("A/One.ir", file_of({demo_ac(0x00, 0x31, 24, 0xAF)}));
        maker.add("B/Two.ir", file_of({demo_ac(0x00, 0x31, 23, 0xAF), demo_ac(0x00, 0x31, 26, 0xAF)}));
        const IrIndex small = maker.finish("t", "t");
        m = ir_raw_match(small, {ir_raw_read(demo_ac(0x00, 0x31, 22, 0xAF)), ir_raw_read(demo_ac(0x00, 0x31, 25, 0xAF))});
        check(m.size() == 2 && m[0].path == "B/Two.ir" && m[0].distance == 2 && m[1].path == "A/One.ir" && m[1].distance == 3,
              "two different presses: the file with a recording near each comes before the one with a single recording near both");
        m = ir_raw_match(small, {ir_raw_read(demo_ac(0x00, 0x31, 22, 0xAF)), ir_raw_read({6500, 3400, 850, 3400, 850, 850, 850})});
        check(m.size() == 2 && m[0].matched == 1 && m[0].like == IrLike::Family && m[1].matched == 1 && m[1].like == IrLike::Family, "a press like nothing in a file: the file stays, as same family");

        // the list with raw recordings: out and back, and a list of the kind before (version 1)
        const std::string text = ir_index_write(small);
        IrIndex back;
        check(ir_index_parse(text, back) && ir_index_write(back) == text && back.raws.size() == 3 && back.raws[2].read == small.raws[2].read && back.raws[1].name == "S0" &&
                  text.find("\nR 0 1\n0D") != std::string::npos && text.find("\nR 1 2\n0D") != std::string::npos,
              "a list with raw recordings is written and read back the same (" + std::to_string(text.size()) + " bytes)");
        IrIndex none;
        std::string wrong = text;
        const size_t rr = wrong.find("\nR 1 2\n");
        wrong.replace(rr, 7, "\nR 1 3\n");
        std::string wrong2 = text;
        wrong2.replace(wrong2.find("count 2 2 0 0 3"), 15, "count 2 2 0 0 4");
        std::string wrong3 = text;
        wrong3.replace(wrong3.find("\nR 1 2\n") + 7, 1, "z");   // "it starts like the one before it" where there is none
        check(!ir_index_parse(wrong, none) && !ir_index_parse(wrong2, none) && !ir_index_parse(wrong3, none) && none.raws.empty(), "one whose raw counts do not add up, or whose lines lean on nothing, is refused");
        IrIndexMaker old;
        for (const auto& df : demo_db_files()) old.add(df.first, df.second);
        std::string v1 = ir_index_write(old.finish("demo", "demo"));
        const size_t cnt = v1.find("\ncount 8 8 4 28 0\n");
        if (cnt != std::string::npos) v1.replace(cnt, 18, "\ncount 8 8 4 28\n");
        v1.replace(0, 18, "OPTIC-IRDB-INDEX 1");
        check(cnt != std::string::npos && ir_index_parse(v1, back) && back.version == 1 && back.files.size() == 8 && back.raws.empty() && ir_index_match(back, {parsed("NEC", 0x04, 0x08)}).size() == 6 &&
                  ir_raw_match(back, {press1}).empty(),
              "a list of the kind before (version 1) still reads: codes are looked up, nothing is found by likeness");
    }
#ifdef OPTIC_IR_INDEX_FILE
    {   // the list that ships with the app, if this build tree has it
        std::string text;
        if (FILE* f = std::fopen(OPTIC_IR_INDEX_FILE, "rb")) {
            char buf[8192];
            size_t n;
            while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, n);
            std::fclose(f);
        }
        if (text.empty()) {
            std::printf("  --    no %s: its checks are skipped\n", OPTIC_IR_INDEX_FILE);
        } else {
            std::printf("[ir self-test] the shipped lookup list (%zu bytes)\n", text.size());
            IrIndex ix;
            const auto t0 = std::chrono::steady_clock::now();
            const bool ok = ir_index_parse(text, ix);
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            char what[160];
            std::snprintf(what, sizeof what, "it reads (%.1f ms): %zu remotes of %d, %zu groups, %zu codes, database %.12s", ms, ix.files.size(), ix.db_files, ix.groups.size(), ix.codes, ix.commit.c_str());
            check(ok && ix.files.size() > 1000 && text.size() < 400000, what);
            check(ir_index_write(ix) == text, "written out again it is the same bytes");
            {   // everything off / on: how many codes, how long, nothing twice
                const std::vector<IrSignal> off = ir_fire_codes(ix, IrFire::Off), on = ir_fire_codes(ix, IrFire::On);
                std::set<std::tuple<std::string, uint32_t, uint32_t>> seen;
                bool twice = false;
                for (const IrSignal& c : off) twice |= !seen.insert({c.protocol, c.address, c.command}).second;
                char line[200];
                std::snprintf(line, sizeof line, "everything off: %zu codes (first %.24s, %.24s); on: %zu codes; none twice",
                              off.size(), off.empty() ? "" : off[0].name.c_str(), off.size() > 1 ? off[1].name.c_str() : "", on.size());
                check(off.size() > 100 && on.size() > 100 && !twice, line);
            }
            // every code in it: sent, heard, looked up: found in its own group
            size_t codes = 0, lost = 0;
            std::string first_lost;
            for (const auto& g : ix.groups) {
                for (uint32_t c : g.second.commands) {
                    ++codes;
                    IrSignal heard;
                    bool found = ir_encode(parsed(g.first.first.c_str(), g.first.second, c), t, hz, duty) && ir_decode(t, heard);
                    if (found) {
                        found = false;
                        for (const IrCode& k : ir_lookup_keys(heard)) found = found || same(k, g.first.first.c_str(), g.first.second, c);
                    }
                    if (!found && !lost++) first_lost = ir_describe(parsed(g.first.first.c_str(), g.first.second, c)) + " heard as " + ir_describe(heard);
                }
            }
            std::snprintf(what, sizeof what, "all %zu codes: sent, heard and looked up, each is found again%s%s", codes, lost ? "; first lost: " : "", first_lost.c_str());
            check(lost == 0 && codes == ix.codes, what);
            int all = 0;
            std::vector<IrMatch> m = ir_index_match(ix, {parsed("NEC", 0x04, 0x08)}, &all);
            int lg = 0;
            for (size_t i = 0; i < m.size() && i < 5; ++i) lg += m[i].path.find("/LG/") != std::string::npos ? 1 : 0;
            std::snprintf(what, sizeof what, "NEC 04/08: %d remotes, %d of the first five are LG's (first %s), the button is \"%s\"", all, lg,
                          m.empty() ? "" : m[0].path.c_str(), m.empty() ? "" : m[0].button.c_str());
            check(lg >= 4 && all > 20 && m[0].button == "Power", what);
            m = ir_index_match(ix, {parsed("Samsung32", 0x07, 0x02), parsed("Samsung32", 0x07, 0x07)}, &all);
            std::snprintf(what, sizeof what, "Samsung32 07/02 + 07/07: %d have both, first %s", all, m.empty() ? "" : m[0].path.c_str());
            check(all > 10 && m[0].matched == 2 && m[0].path.find("Samsung") != std::string::npos, what);

            // the rule, over every code of the list: each goes the whole way through the search
            // and is found code for code, never by likeness
            size_t by_code = 0, by_likeness = 0;
            for (const auto& g : ix.groups) {
                for (uint32_t c : g.second.commands) {
                    IrPress p;
                    p.code = parsed(g.first.first.c_str(), g.first.second, c);
                    p.decoded = true;
                    ir_encode(p.code, t, hz, duty);
                    p.raw = ir_raw_read(t);
                    std::vector<IrPress> one;
                    one.push_back(std::move(p));
                    const IrFound f = ir_find(ix, one);
                    by_code += !f.closest && !f.matches.empty() ? 1 : 0;
                    by_likeness += f.closest ? 1 : 0;
                }
            }
            std::snprintf(what, sizeof what, "all %zu codes through the whole search: %zu found code for code, %zu by likeness", codes, by_code, by_likeness);
            check(by_code == codes && by_likeness == 0, what);
            std::snprintf(what, sizeof what, "%zu raw recordings in it, each of a file of the list", ix.raws.size());
            bool raws_ok = ix.raws.size() > 5000;
            for (const IrIndex::Raw& r : ix.raws) raws_ok = raws_ok && r.file < ix.files.size() && r.read.kind;
            check(raws_ok, what);
#ifdef OPTIC_IR_SAMPLE_FILE
            // a remote as this app saved it from the database (a Panasonic air conditioner's): each
            // of its signals, as recorded and as a receiver would bend it, finds Panasonic's files
            std::string sample;
            if (FILE* f = std::fopen(OPTIC_IR_SAMPLE_FILE, "rb")) {
                char buf[8192];
                size_t n;
                while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) sample.append(buf, n);
                std::fclose(f);
            }
            std::vector<IrSignal> buttons;
            ir_file_parse(sample, buttons);
            if (buttons.empty()) {
                std::printf("  --    no %s: its checks are skipped\n", OPTIC_IR_SAMPLE_FILE);
            } else {
                const std::string own = "ACs/Panasonic/Panasonic_A75C4187.ir";
                std::vector<char> skip(ix.raws.size(), 0);
                for (size_t i = 0; i < ix.raws.size(); ++i) skip[i] = ix.files[ix.raws[i].file].path == own;
                size_t first = 0, bent_first = 0, brand5 = 0, without = 0, without5 = 0, shape = 0;
                double ms_sum = 0;
                std::string seen;
                for (const IrSignal& b : buttons) {
                    const IrRawRead r = ir_raw_read(b.data);
                    shape += r.kind == 'D' && r.frames.size() == 2 && r.frames[0].bits == 64 && r.frames[1].bits == 64 && r.frames[0].header_mark == ir_raw_bucket(3498) ? 1 : 0;
                    const auto t0 = std::chrono::steady_clock::now();
                    m = ir_raw_match(ix, {r}, &all);
                    ms_sum += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                    first += !m.empty() && m[0].path == own && m[0].distance == 0 && m[0].like == IrLike::VeryClose ? 1 : 0;
                    size_t brand = 0;
                    for (size_t i = 0; i < m.size() && i < 5; ++i) brand += m[i].path.compare(0, 14, "ACs/Panasonic/") == 0 ? 1 : 0;
                    brand5 += brand >= 3 ? 1 : 0;
                    m = ir_raw_match(ix, {ir_raw_read(heard(b.data, 108, 70, 6))}, &all);
                    bent_first += !m.empty() && m[0].path == own && m[0].distance == 0 ? 1 : 0;
                    m = raw_match(ix, {r}, &all, &skip);   // and were this very remote not in the database
                    without += !m.empty() && m[0].path.compare(0, 14, "ACs/Panasonic/") == 0 ? 1 : 0;
                    for (size_t i = 0; i < m.size() && i < 5; ++i)
                        if (m[i].path.compare(0, 14, "ACs/Panasonic/") == 0) { ++without5; break; }
                    if (seen.empty() && !m.empty()) seen = m[0].path + ", " + ir_like_word(m[0].like);
                }
                std::snprintf(what, sizeof what, "the Panasonic sample, %zu signals: %zu read as two frames of 64 bits, each behind a 3.5 ms header", buttons.size(), shape);
                check(buttons.size() == 9 && shape == buttons.size(), what);
                std::snprintf(what, sizeof what, "each finds its own file first, 0 bytes away: %zu of %zu; bent like a receiver bends them: %zu; three of the first five are Panasonic's: %zu (%.2f ms a lookup)",
                              first, buttons.size(), bent_first, brand5, ms_sum / static_cast<double>(buttons.size()));
                check(first == buttons.size() && bent_first == buttons.size() && brand5 == buttons.size(), what);
                std::snprintf(what, sizeof what, "without that file in the list: another Panasonic file first for %zu, among the first five for %zu (the first: %s)", without, without5, seen.c_str());
                check(without5 == buttons.size(), what);
            }
#endif
        }
    }
#endif

    std::printf("[ir self-test] raw recordings: a press that faded as it went on\n");
    {
        // a 37-byte air conditioner state (Hitachi's layout) as a good receiver hears it, and as
        // one whose gain backs off does: pulses from 440 us down to 90, each pause longer by as much
        const uint8_t state[37] = {0x01, 0x10, 0x00, 0x40, 0xBF, 0xFF, 0x00, 0xCC, 0x33, 0x92, 0x6D, 0x13, 0xEC, 0x60, 0x9F, 0x00, 0xFF, 0x00, 0xFF,
                                   0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x53, 0xAC, 0xE1, 0x1E, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x03, 0xFC};
        auto wave = [&](size_t n_bits, bool fade, uint8_t flip_byte = 255) {
            std::vector<uint32_t> t{3350, 1680};
            for (size_t i = 0; i < n_bits; ++i) {
                uint8_t byte = state[i / 8];
                if (i / 8 == flip_byte) byte ^= 0x10;
                const uint32_t pulse = fade ? 440 - static_cast<uint32_t>(350 * i / 296) : 440;
                t.push_back(pulse);
                t.push_back(((byte >> (i % 8)) & 1 ? 1700 : 920) - pulse);
            }
            t.push_back(fade ? 90 : 440);
            return t;
        };
        const IrRawRead whole = ir_raw_read(wave(296, false)), faded = ir_raw_read(wave(296, true)), cut = ir_raw_read(wave(216, true)), cut_short = ir_raw_read(wave(213, true));
        check(whole.kind == 'D' && !whole.faded && whole.frames.size() == 1 && whole.frames[0].bits == 296, "37 bytes, heard well: pulse distance, 296 bits, not faded");
        check(faded.faded && faded == whole, "the same with pulses fading from 440 to 90 us: reads as the very same bits (and is marked as faded)");
        int d = -1, h = -1;
        check(cut.faded && cut.frames.size() == 1 && cut.frames[0].bits == 216 && ir_raw_distance(cut, whole, d, h) && d == 0 && h == 0, "cut off after 27 bytes: nothing away from the whole recording's start");
        check(ir_raw_distance(cut_short, whole, d, h) && d == 0 && h == 0, "cut off in the middle of a byte: the whole bytes heard are compared");
        check(ir_raw_distance(cut, ir_raw_read(wave(296, false, 13)), d, h) && d == 1 && h == 1, "a recording that differs in one bit of what was heard: one byte, one bit away");
        check(ir_raw_distance(cut, ir_raw_read(wave(296, false, 30)), d, h) && d == 0, "one that differs only after where the press ends: nothing away (that part was not heard)");
        check(!ir_raw_distance(whole, ir_raw_read(wave(216, false)), d, h) && !ir_raw_distance(ir_raw_read(wave(216, false)), whole, d, h), "a press that did not fade is never compared with a part of a longer recording");
        check(!ir_raw_distance(faded, ir_raw_read(wave(216, false)), d, h), "nor a faded one with a recording that is shorter than it");
        const IrRawRead tiny = ir_raw_read(wave(56, true));
        check(!ir_raw_distance(tiny, whole, d, h), "under 64 bits heard: too little to go by");
        // signals that must not be taken for faded ones: pulses of two lengths (a pulse-width code whose long pulses come first), a steady one
        std::vector<uint32_t> pw;
        for (int i = 0; i < 120; ++i) { pw.push_back(i < 60 ? 1200 : 600); pw.push_back(600); }
        pw.push_back(600);
        check(!ir_raw_read(pw).faded && !ir_raw_read(demo_ac(0x00, 0x31, 25, 0xAF)).faded, "a pulse-width code with its long pulses first, and a steady air conditioner signal, are not taken for faded");
#ifdef OPTIC_IR_FADED_FILE
        {   // two presses of a real remote as this device's receiver heard them (`ir-ctl -r`)
            std::vector<std::vector<uint32_t>> caps;
            if (FILE* f = std::fopen(OPTIC_IR_FADED_FILE, "rb")) {
                std::string text;
                char buf[4096];
                size_t n;
                while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, n);
                std::fclose(f);
                std::istringstream lines(text);
                std::string line;
                while (std::getline(lines, line)) {
                    std::vector<uint32_t> t;
                    std::istringstream ws(line);
                    std::string w;
                    while (ws >> w && (w[0] == '+' || w[0] == '-')) t.push_back(static_cast<uint32_t>(std::strtoul(w.c_str() + 1, nullptr, 10)));
                    if (t.size() % 2 == 0 && !t.empty()) t.pop_back();
                    if (t.size() > 100) caps.push_back(std::move(t));
                }
            }
            if (caps.size() == 2) {
                const IrRawRead a = ir_raw_read(caps[0]), b = ir_raw_read(caps[1]);
                // (the signatures are what tools/make-ir-index.py's raw_read gives for the same lines)
                check(a.faded && b.faded && ir_raw_signature(a) == "Dlh3p:w0w00LT_03fcirr8dMrV0fY0_M3_0fY0_YEw" && ir_raw_signature(b) == "Dlh3u:w0w00LT_03fcirr8dMrV0fY0_M3_0fY0_YER",
                      "two real presses whose pulses fade from 438 to 81 us: read as pulse distance, 211 and 216 bits, the same words the Python reader gives");
                bool same_start = b.frames.size() == 1 && b.frames[0].data.size() >= 27;
                for (size_t i = 0; same_start && i < 26; ++i) {
                    uint8_t msb = 0;
                    for (int j = 0; j < 8; ++j) msb = static_cast<uint8_t>(msb | (((state[i] >> j) & 1) << (7 - j)));
                    same_start = b.frames[0].data[i] == msb;
                }
                check(same_start && ir_raw_distance(a, whole, d, h) && d == 0 && ir_raw_distance(b, whole, d, h) && d == 0, "they say 01 10 00 40 BF FF 00 CC 33 92 6D 13 EC 60 9F ...: nothing away from a 37-byte state that starts so");
            } else {
                check(false, "the faded captures could not be read: " OPTIC_IR_FADED_FILE);
            }
        }
#endif
    }
    std::printf("[ir self-test] extra remotes: the manifest, the checksum, paths\n");
    {
        // FIPS 180-4's own examples, and one that crosses the block boundary in pieces
        check(ir_sha256_hex("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", "sha256 of nothing");
        check(ir_sha256_hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "sha256 of \"abc\"");
        check(ir_sha256_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") == "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1", "sha256 of the 56-letter example");
        IrSha256 sh;
        const std::string chunk(1000, 'a');
        for (size_t left = 1000000; left;) {   // in pieces of 997, 61 and 1 bytes by turns
            const size_t n = std::min(left, left % 3 == 0 ? size_t{997} : left % 3 == 1 ? size_t{61} : size_t{1});
            sh.update(chunk.data(), n);
            left -= n;
        }
        check(sh.hex() == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0", "sha256 of a million 'a', fed in pieces");
        IrSha256 odd;
        const std::string text = "The quick brown fox jumps over the lazy dog";
        for (char ch : text) odd.update(&ch, 1);
        check(odd.hex() == "d7a8fbb307d7809469ca9abcb0082e4f8d5651e46d3cdb762d02d0bf37c9e592", "sha256 fed a byte at a time");

        const std::string sha(64, 'a');
        auto pack = [&](const std::string& id, const std::string& more, const std::string& path = "packs/x/x.tar.gz") {
            return "{\"id\":\"" + id + "\",\"role\":\"extra\",\"title\":\"X pack\",\"description\":\"d\",\"source\":{\"name\":\"X\",\"url\":\"https://x\",\"licence\":\"MIT\"},"
                   "\"version\":\"2026-01-01.abc.1\",\"counts\":{\"remotes\":5,\"buttons\":70},\"size\":{\"download\":1000,\"installed\":9000},"
                   "\"files\":[{\"path\":\"" + path + "\",\"bytes\":1000,\"sha256\":\"" + sha + "\"}]" + more + "}";
        };
        auto manifest = [](const std::string& packs) { return "{\"format\":1,\"updated\":\"2026-01-01\",\"packs\":[" + packs + "]}"; };
        std::vector<IrPackInfo> packs;
        std::string why;
        check(ir_manifest_parse(manifest(pack("smartir", "")), packs, &why) && packs.size() == 1 && packs[0].id == "smartir" && packs[0].title == "X pack" && packs[0].licence == "MIT" &&
              packs[0].version == "2026-01-01.abc.1" && packs[0].remotes == 5 && packs[0].buttons == 70 && packs[0].download == 1000 && packs[0].installed == 9000 &&
              packs[0].files.size() == 1 && packs[0].files[0].path == "packs/x/x.tar.gz" && packs[0].files[0].bytes == 1000 && packs[0].files[0].sha256 == sha,
              "a manifest with one pack: every field read");
        check(ir_manifest_parse(manifest(pack("a", "") + "," + pack("b", ",\"new\":[1,2,{\"x\":null}]") + "," + pack("a", "")), packs) && packs.size() == 2 && packs[1].id == "b",
              "unknown keys are passed over; a second pack of the same name is left out");
        struct Bad { const char* what; std::string text; };
        const std::vector<Bad> one_bad = {
            {"a name with capitals", pack("SmartIR", "")}, {"a name that climbs out", pack("../x", "")}, {"a name with a slash", pack("a/b", "")}, {"no name", pack("", "")},
            {"a file path that climbs out", pack("x", "", "packs/../../etc/passwd.tar.gz")}, {"an absolute file path", pack("x", "", "/etc/x.tar.gz")},
            {"a file path with a URL in it", pack("x", "", "https://evil.example/x.tar.gz")}, {"a hidden file path", pack("x", "", "packs/.git/x.tar.gz")},
            {"a file that is no archive", pack("x", "", "packs/x/x.sh")}, {"a path with a query", pack("x", "", "packs/x/x.tar.gz?a=b.tar.gz")},
        };
        for (const Bad& b : one_bad)
            check(ir_manifest_parse(manifest(pack("good", "") + "," + b.text), packs) && packs.size() == 1 && packs[0].id == "good", std::string("a pack with ") + b.what + " is left out, the good one beside it kept");
        auto with = [&](const std::string& from, const std::string& to) {
            std::string t = manifest(pack("x", ""));
            const size_t at = t.find(from);
            return at == std::string::npos ? t : t.replace(at, from.size(), to);
        };
        check(ir_manifest_parse(with("\"sha256\":\"" + sha, "\"sha256\":\"" + std::string(63, 'a') + "G"), packs) && packs.empty(), "a checksum that is not 64 hex digits: the pack is left out");
        check(ir_manifest_parse(with("\"bytes\":1000", "\"bytes\":200000000"), packs) && packs.empty(), "a file of 200 MB: left out (GitHub serves 100)");
        check(ir_manifest_parse(with("\"bytes\":1000", "\"bytes\":-5"), packs) && packs.empty() && ir_manifest_parse(with("\"bytes\":1000", "\"bytes\":\"1000\""), packs) && packs.empty(), "a size that is negative or not a number: left out");
        check(ir_manifest_parse(with("\"role\":\"extra\"", "\"role\":\"plugin\""), packs) && packs.empty(), "a kind of pack not known here: left out");
        const bool titled = ir_manifest_parse(with("X pack", "X\\u0007\\n pack \\u00e9 with a very long title that goes on"), packs) && packs.size() == 1;
        check(titled && packs[0].title == "X?  pack ? with a very l", "a title is cut to printable ASCII and 24 letters: \"" + (packs.empty() ? std::string() : packs[0].title) + "\"");
        check(!ir_manifest_parse(with("\"format\":1", "\"format\":2"), packs, &why) && why == "The list of packs is of a newer kind: update the app", "a manifest of a newer format is refused: \"" + why + "\"");
        const std::vector<Bad> no_manifest = {
            {"nothing", ""}, {"a web page", "<!DOCTYPE html><html><body>404</body></html>"}, {"a list", "[1,2,3]"}, {"a cut-off one", manifest(pack("x", "")).substr(0, 200)},
            {"one with something after it", manifest(pack("x", "")) + "{}"}, {"one that ends in a backslash", "{\"format\":1,\"packs\":[],\"x\":\"abc\\"},
            {"one that ends inside \\u", "{\"format\":1,\"packs\":[],\"x\":\"\\u00"}, {"brackets a thousand deep", std::string(1000, '[')},
            {"one of half a megabyte", "{\"format\":1,\"packs\":[],\"x\":\"" + std::string(600000, 'x') + "\"}"}, {"one without packs", "{\"format\":1}"},
            {"a number that is no number", "{\"format\":1e,\"packs\":[]}"},
        };
        for (const Bad& b : no_manifest) check(!ir_manifest_parse(b.text, packs, &why) && packs.empty() && !why.empty(), std::string("not a manifest: ") + b.what);

        std::string id, rest;
        {   // companies across kinds and packs, spelt either way
            const std::vector<IrMaker> mk = ir_makers({"TVs/Sony/Sony_Bravia.ir", "TVs/Sony/Sony_XBR.ir", "Projectors/SONY/a.ir", "ACs/Mitsubishi_Electric/m.ir",
                                                       "@smartir/ACs/Mitsubishi Electric/1.ir", "@smartir/ACs/Sony/2.ir", "Misc/loose.ir", "@bad", "TVs//x.ir"});
            bool t = false;
            check(ir_fire_kind("PWR OFF", t) == IrFire::Off && !t && ir_fire_kind("Power_on", t) == IrFire::On && ir_fire_kind("POWER", t) == IrFire::None && t &&
                      ir_fire_kind("On/Off", t) == IrFire::None && t && ir_fire_kind("Offset", t) == IrFire::None && !t,
                  "what a button's name says: off, on, a power toggle, or none of them");
            check(mk.size() == 2 && mk[0].name == "Mitsubishi_Electric" && mk[0].folders.size() == 2 && mk[0].folders[1] == "@smartir/ACs/Mitsubishi Electric" &&
                      mk[1].name == "Sony" && mk[1].folders.size() == 3 && mk[1].folders[0] == "Projectors/SONY" && mk[1].remotes[1] == 2 && mk[1].folders[2] == "@smartir/ACs/Sony",
                  "companies are gathered across kinds and packs, main database first");
        }
        check(ir_pack_split("@smartir/ACs/Hitachi/x.ir", id, rest) && id == "smartir" && rest == "ACs/Hitachi/x.ir" && ir_pack_split("@smartir", id, rest) && id == "smartir" && rest.empty(),
              "\"@smartir/ACs/Hitachi/x.ir\" is the pack smartir's ACs/Hitachi/x.ir");
        check(!ir_pack_split("TVs/Sony/x.ir", id, rest) && !ir_pack_split("@../x.ir", id, rest) && !ir_pack_split("@/x", id, rest) && !ir_pack_split("@Smart/x", id, rest) && !ir_pack_split("", id, rest),
              "a path of the main database, \"@../x.ir\", \"@/x\" and \"@Smart/x\" are no pack's");
        check(ir_pack_path_ok("packs/smartir/smartir.tar.gz") && !ir_pack_path_ok("") && !ir_pack_path_ok("/x") && !ir_pack_path_ok("a//b") && !ir_pack_path_ok("a/../b") && !ir_pack_path_ok("a/.b") &&
              !ir_pack_path_ok("a b") && !ir_pack_path_ok("a%2e%2e/b") && !ir_pack_path_ok("a\\b") && !ir_pack_path_ok("a/b/") && !ir_pack_path_ok(std::string(201, 'a')),
              "file paths: plain relative ones only (no \"..\", \"//\", hidden parts, spaces, '%', '\\', a slash at either end)");
        check(db_folder_ok("ACs/Hitachi") && !db_folder_ok("ACs/../..") && !db_folder_ok("ACs//x") && !db_folder_ok("/etc") && !db_folder_ok("ACs/_x") && !ir_db_name_ok("..") && !ir_db_name_ok("a/b"),
              "database folders: \"..\", an empty part, a leading '/' and hidden names are refused");
    }
    std::printf("[ir self-test] extra remotes: several lookup lists searched as one\n");
    {
        // the demo's database cut in two lists: what is found is what the one list finds
        std::vector<std::pair<std::string, std::string>> files = demo_db_files();
        for (const auto& f : demo_ac_files()) files.push_back(f);
        std::sort(files.begin(), files.end());
        IrIndexMaker whole, first, second;
        for (size_t i = 0; i < files.size(); ++i) {
            whole.add(files[i].first, files[i].second);
            (i % 2 ? second : first).add(files[i].first, files[i].second);
        }
        const IrIndex all = whole.finish("t", "t"), a = first.finish("t", "t"), b = second.finish("t", "t");
        auto same = [](const IrFound& x, const IrFound& y, const std::string& prefix) {
            bool ok = x.matches.size() == y.matches.size() && x.with_all == y.with_all && x.closest == y.closest;
            for (size_t i = 0; ok && i < x.matches.size(); ++i)
                ok = prefix + x.matches[i].path == y.matches[i].path && x.matches[i].matched == y.matches[i].matched && x.matches[i].distance == y.matches[i].distance &&
                     x.matches[i].bits == y.matches[i].bits && x.matches[i].button == y.matches[i].button && x.matches[i].like == y.matches[i].like;
            return ok;
        };
        auto code = [](uint32_t command) {
            IrPress p;
            p.decoded = true;
            p.code.protocol = "NEC";
            p.code.address = 0x04;
            p.code.command = command;
            uint32_t hz = 0;
            float duty = 0;
            std::vector<uint32_t> t;
            ir_encode(p.code, t, hz, duty);
            p.raw = ir_raw_read(t);
            return p;
        };
        auto heard = [](uint8_t mode, uint8_t degrees) {
            IrPress p;
            p.raw = ir_raw_read(demo_ac(0x00, mode, degrees, 0xAF));
            return p;
        };
        const std::vector<std::vector<IrPress>> cases = {{code(0x08)}, {code(0x08), code(0x7C)}, {code(0x08), code(0x7C), code(0xE3)}, {heard(0x31, 25)}, {heard(0x31, 25), heard(0x41, 20)},
                                                         {code(0xE3)}, {code(0x08), heard(0x31, 25)}};
        size_t agree = 0, found = 0;
        for (const auto& presses : cases) {
            const IrFound one = ir_find(all, presses);
            IrFinder two(presses), swapped(presses);
            two.add(a);
            two.add(b);
            swapped.add(b);
            swapped.add(a);
            agree += same(one, two.finish(), "") && same(one, swapped.finish(), "") ? 1 : 0;
            found += one.matches.empty() ? 0 : 1;
        }
        check(agree == cases.size() && found >= 5, "seven searches (by code, by likeness, mixed, nothing): two lists give what one gives, in either order (" + std::to_string(agree) + " of " + std::to_string(cases.size()) + ")");
        IrFinder labelled(cases[3]);
        labelled.add(a);
        labelled.add(b, "@smartir/");
        const IrFound l = labelled.finish();
        size_t from_pack = 0;
        for (const IrMatch& m : l.matches) from_pack += m.path.compare(0, 9, "@smartir/") == 0 ? 1 : 0;
        check(l.closest && from_pack >= 1 && from_pack < l.matches.size(), "remotes of a pack's list carry the pack's name before their path (" + std::to_string(from_pack) + " of " + std::to_string(l.matches.size()) + ")");
        IrFinder codes_win(cases[6]);
        codes_win.add(b);   // (b has the air conditioners first... whichever: a code match anywhere is the answer)
        codes_win.add(a);
        const IrFound cw = codes_win.finish(), cw1 = ir_find(all, cases[6]);
        check(!cw.closest && same(cw1, cw, ""), "a code that some list has is the answer even when a list before it only had likenesses");
    }
    std::printf("[ir self-test] %d passed, %d failed\n", pass, fail);
    return fail;
}
#endif

// ================================================================ the backend
namespace {

using Clock = std::chrono::steady_clock;

// What the real and the demo backend share: the snapshot and everything that only moves
// buttons between it and the store of saved remotes.
class IrBase : public Ir {
public:
    IrState state() override {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        tick();
        return st_;
    }
    uint32_t generation() override {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        tick();
        return st_.gen;
    }
    void open(const std::string& remote) override {
        Change lk(*this);
        st_.open.clear();
        st_.buttons.clear();
        finding_ = false;
        if (!remote.empty() && store_load(remote, st_.buttons)) st_.open = remote;
    }
    void delete_button(int i) override {
        Change lk(*this);
        if (st_.open.empty() || i < 0 || i >= static_cast<int>(st_.buttons.size())) return;
        const std::string name = st_.buttons[i].name;
        st_.buttons.erase(st_.buttons.begin() + i);
        const bool ok = store_save(st_.open, st_.buttons);
        st_.remotes = store_list();
        note(ok ? "Deleted " + name : "Couldn't write the file");
    }
    void delete_remote(const std::string& remote) override {
        Change lk(*this);
        store_remove(remote);
        if (st_.open == remote) open("");
        st_.remotes = store_list();
        note("Deleted " + remote);
    }
    bool exists(const std::string& remote) override {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        for (const auto& r : store_list())
            if (r.name == remote) return true;
        return false;
    }
    void record_keep(const std::string& remote, const std::string& button, bool as_raw) override {
        Change lk(*this);
        if (st_.rec != IrRec::Caught || remote.empty()) return;
        std::vector<IrSignal> all;
        store_load(remote, all);
        IrSignal s = st_.caught;
        s.name = button.empty() ? "Button" : button;
        s.raw = as_raw || !st_.caught_decoded;
        if (!s.raw) s.data.clear();
        all.push_back(s);
        if (!store_save(remote, all)) {
            note("Couldn't write the file");
            return;
        }
        st_.rec = IrRec::Idle;
        st_.remotes = store_list();
        open(remote);
        note("Saved " + s.name);
    }
    void fire(IrFire what) override {
        Change lk(*this);
        if (st_.fire != IrFire::None || what == IrFire::None) return;
        // the saved remotes first (named for it, then their power toggles), then the database;
        // a code goes once, however many remotes have it
        std::vector<IrSignal> codes, toggles;
        std::set<std::tuple<std::string, uint32_t, uint32_t>> sent;
        std::set<std::vector<uint32_t>> sent_raw;
        auto take = [&](const IrSignal& b, std::vector<IrSignal>& into) {
            if (b.raw) {
                if (b.data.size() < 4 || !sent_raw.insert(b.data).second) return;
            } else {
                if (!ir_can_send(b.protocol)) return;
                const IrCode c = ir_canonical(b.protocol, b.address, b.command);
                if (!sent.insert({c.protocol, c.address, c.command}).second) return;
            }
            into.push_back(b);
        };
        for (const IrRemoteInfo& r : store_list()) {
            std::vector<IrSignal> buttons;
            if (!store_load(r.name, buttons)) continue;
            for (IrSignal& b : buttons) {
                bool toggle = false;
                const IrFire kind = ir_fire_kind(b.name, toggle);
                if (kind != what && !toggle) continue;
                b.name = r.name + " " + b.name;
                take(b, kind == what ? codes : toggles);
            }
        }
        codes.insert(codes.end(), toggles.begin(), toggles.end());
        if (const IrIndex* ix = index())
            for (const IrSignal& c : ir_fire_codes(*ix, what)) take(c, codes);
        if (codes.empty()) {
            note("No codes to send");
            return;
        }
        st_.fire = what;
        st_.fire_done = 0;
        st_.fire_total = static_cast<int>(codes.size());
        st_.fire_now.clear();
        fire_run(std::move(codes));
    }
    std::vector<IrMaker> db_makers() override {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        const IrIndex* ix = index();
        const std::string key = std::to_string(reinterpret_cast<uintptr_t>(ix)) + "/" + std::to_string(ix ? ix->files.size() : 0) + "|" + makers_key();
        if (key != makers_made_for_) {
            std::vector<std::string> paths;
            if (ix)
                for (const IrIndex::File& f : ix->files) paths.push_back(f.path);
            for (std::string& p : extra_db_paths()) paths.push_back(std::move(p));
            makers_ = ir_makers(paths);
            makers_made_for_ = key;
        }
        return makers_;
    }
    void find_start() override {
        Change lk(*this);
        finding_ = true;
        presses_.clear();
        st_.find_pressed.clear();
        st_.find.clear();
        st_.find_closest = false;
        st_.find_bits = 0;
        st_.find_faded = false;
        st_.find_busy = false;
        st_.find_total = st_.find_all = st_.find_listed = 0;
        st_.find_error.clear();
        if (const IrIndex* ix = index()) st_.find_listed = static_cast<int>(ix->files.size()) + find_extra_listed();
        else st_.find_error = "The lookup list is missing";
    }
    void find_add() override {
        Change lk(*this);
        if (st_.rec != IrRec::Caught || st_.find_busy) return;
        const IrIndex* ix = index();
        if (!ix) return;
        IrPress p;
        p.raw = ir_raw_read(st_.caught.data);
        const std::vector<IrCode> keys = st_.caught_decoded ? ir_lookup_keys(st_.caught) : std::vector<IrCode>{};
        if (!keys.empty()) {   // in the list's form
            p.decoded = true;
            p.code.protocol = keys[0].protocol;
            p.code.address = keys[0].address;
            p.code.command = keys[0].command;
        }
        if (!p.decoded && !p.raw.kind) return;
        for (const IrPress& q : presses_) {
            const bool same = p.decoded ? q.decoded && q.code.protocol == p.code.protocol && q.code.address == p.code.address && q.code.command == p.code.command
                                        : !q.decoded && q.raw == p.raw;
            if (same) {
                note("You pressed that one already");
                return;
            }
        }
        IrSignal s = p.code;   // what the page shows of it: no timings, but for a raw one their count
        s.raw = !p.decoded;
        if (s.raw) s.data.assign(st_.caught.data.size(), 0);
        st_.find_pressed.push_back(std::move(s));
        st_.find_bits = raw_total_bits(p.raw);
        st_.find_faded = p.raw.faded;
        presses_.push_back(std::move(p));
        find_run(*ix);
    }

protected:
    // Everything that changes the snapshot holds one of these: it locks, and when it lets go the
    // snapshot counts as changed (state().gen), which is all the page looks at while it idles.
    class Change {
    public:
        explicit Change(IrBase& b) : b_(b), lk_(b.mu_) {}
        ~Change() { ++b_.st_.gen; }
        Change(const Change&) = delete;
        Change& operator=(const Change&) = delete;

    private:
        IrBase& b_;
        std::lock_guard<std::recursive_mutex> lk_;
    };
    virtual void tick() {}   // with mu_ held; what it changes it counts itself (++st_.gen)
    virtual const IrIndex* index() = 0;   // the lookup list; null if there is none. Called with mu_ held.
    virtual int find_extra_listed() { return 0; }   // the remotes in the installed packs' lookup lists
    // For db_makers: the installed packs' remotes ("@smartir/ACs/Sony/x.ir"), and what changes
    // when those change (an install or a removal). With mu_ held.
    virtual std::vector<std::string> extra_db_paths() { return {}; }
    // Sends these one after another (st_.fire is set; it is set back to None when done). With mu_ held.
    virtual void fire_run(std::vector<IrSignal> codes) = 0;
    virtual std::string makers_key() { return ""; }
    // Looks presses_ up and shows what was found. With mu_ held. Here: in the app's list, at
    // once. (With packs installed the real backend reads their lists too, on its worker.)
    virtual void find_run(const IrIndex& ix) { find_show(ir_find(ix, presses_)); }
    void find_show(IrFound found) {
        st_.find_closest = found.closest;
        st_.find_all = found.with_all;
        st_.find_total = static_cast<int>(found.matches.size());
        if (found.matches.size() > kIrFindShown) found.matches.resize(kIrFindShown);
        st_.find = std::move(found.matches);
    }
    virtual std::vector<IrRemoteInfo> store_list() = 0;
    virtual bool store_load(const std::string& name, std::vector<IrSignal>& out) = 0;
    virtual bool store_save(const std::string& name, const std::vector<IrSignal>& buttons) = 0;
    virtual void store_remove(const std::string& name) = 0;

    void note(const std::string& s) {
        st_.note = s;
        ++st_.note_id;
    }
    // Puts `packs` (installed ones and listed ones, in any order) into the snapshot. With mu_ held.
    void show_packs(std::vector<IrPack> packs) {
        std::stable_sort(packs.begin(), packs.end(), [](const IrPack& a, const IrPack& b) {
            if (a.have.empty() != b.have.empty()) return !a.have.empty();
            return a.title < b.title;
        });
        st_.packs_installed = 0;
        for (const IrPack& p : packs) st_.packs_installed += p.have.empty() ? 0 : 1;
        st_.packs = std::move(packs);
    }
    // Saves a downloaded remote under a name that is free, opens it. Call with mu_ held.
    void keep_download(const std::string& file_name, const std::vector<IrSignal>& buttons) {
        std::string base = file_name;
        if (base.size() > 3 && base.compare(base.size() - 3, 3, ".ir") == 0) base.resize(base.size() - 3);
        std::replace(base.begin(), base.end(), '_', ' ');
        base = ir_safe_name(base);
        if (base.size() > 24) base = ir_safe_name(base.substr(0, 24));
        if (base.empty()) base = "Remote";
        std::string name = base;
        for (int k = 2; exists(name) && k < 100; ++k) name = base + " " + std::to_string(k);
        if (!store_save(name, buttons)) {
            st_.db_error = "Couldn't write the file";
            return;
        }
        st_.remotes = store_list();
        open(name);
        ++st_.saved_id;
        note("Saved as " + name);
    }

    std::recursive_mutex mu_;
    IrState st_;
    bool finding_{false};   // between find_start and the next open(): the buttons heard are for the search
    std::vector<IrPress> presses_;   // those buttons
    std::vector<IrMaker> makers_;    // db_makers, as made for
    std::string makers_made_for_;
};

// ---------------------------------------------------------------- demo
// Made-up remotes, a made-up recording and canned database folders: for screenshots, for trying
// the page on a PC (OPTIC_IR_DEMO=1) and for the web build. Touches no device, file or network.
class DemoIr final : public IrBase {
public:
    DemoIr() {
        auto b = [](const char* name, const char* proto, uint32_t a, uint32_t c) {
            IrSignal s;
            s.name = name;
            s.protocol = proto;
            s.address = a;
            s.command = c;
            return s;
        };
        store_["Living room TV"] = {b("Power", "NEC", 0x04, 0x08), b("Vol +", "NEC", 0x04, 0x02), b("Vol -", "NEC", 0x04, 0x03),
                                    b("Mute", "NEC", 0x04, 0x09), b("Input", "NEC", 0x04, 0x0B),
                                    b("Netflix", "NECext", 0xFB04, 0x56A9), b("Ambilight", "XMP-1", 0x10, 0x44)};
        IrSignal fan;
        fan.name = "Power";
        fan.raw = true;
        fan.data = {1280, 400, 1280, 400, 440, 1240, 1280, 400, 1280, 400, 440, 1240, 440, 1240, 440, 1240, 440, 1240, 440, 1240, 440, 1240, 1280};
        IrSignal fan2 = fan;
        fan2.name = "Speed";
        std::swap(fan2.data[4], fan2.data[6]);
        store_["Desk fan"] = {fan, fan2};
        store_["Projector"] = {b("On", "Kaseikyo", 0x02200280, 0x13D), b("Off", "Kaseikyo", 0x02200280, 0x13E),
                               b("Source", "RC6", 0x00, 0x38)};
        st_.demo = true;
        st_.scanned = true;
        st_.tx = "lirc1";
        st_.rx = "lirc0";
        st_.devices = "send: lirc1  receive: lirc0";
        st_.remotes = store_list();
    }
    // The one pack there is, as the manifest has it.
    static IrPack demo_pack(bool installed) {
        IrPack p;
        p.id = "smartir";
        p.title = "SmartIR";
        p.description = "Air conditioners by model, fans, media players, lights";
        p.source = "SmartIR";
        p.licence = "MIT";
        p.version = "2026-11-05.3dca407.1";
        p.have = installed ? p.version : "";
        p.remotes = 541;
        p.buttons = 142946;
        p.download = 10066992;
        p.disk = 201000000;
        return p;
    }
    void packs_refresh(bool) override {
        Change lk(*this);
        st_.packs_busy = false;
        st_.packs_listed = true;
        st_.packs_error.clear();
        show_packs({demo_pack(pack_here_)});
    }
    void pack_install(const std::string& id) override {
        Change lk(*this);
        if (id != "smartir" || st_.pack_job != IrPackJob::None || st_.db_job != IrDbJob::None) return;
        st_.pack_job = IrPackJob::Downloading;
        st_.pack_job_id = id;
        st_.pack_bytes = 0;
        st_.pack_total = demo_pack(false).download;
        pack_at_ = Clock::now();
    }
    void pack_cancel() override {
        Change lk(*this);
        if (st_.pack_job == IrPackJob::None) return;
        st_.pack_job = IrPackJob::None;
        note("Stopped. Nothing was changed");
    }
    void pack_remove(const std::string& id) override {
        Change lk(*this);
        if (id != "smartir" || !pack_here_ || st_.pack_job != IrPackJob::None) return;
        pack_here_ = false;
        show_packs({demo_pack(false)});
        note("Removed SmartIR");
    }
    void send(int i) override {
        Change lk(*this);
        if (i < 0 || i >= static_cast<int>(st_.buttons.size())) return;
        std::vector<uint32_t> t;
        uint32_t hz = 0;
        float duty = 0;
        std::string why;
        note(ir_encode(st_.buttons[i], t, hz, duty, &why) ? "Sent " + st_.buttons[i].name : why);
    }
    void record_start() override {
        Change lk(*this);
        st_.rec = IrRec::Waiting;
        st_.rec_left_s = 30;
        rec_at_ = Clock::now() + std::chrono::milliseconds(1500);
    }
    void find_start() override {
        Change lk(*this);
        IrBase::find_start();
        ++find_round_;
    }
    void db_download() override {
        Change lk(*this);
        if (st_.db_job != IrDbJob::None || st_.pack_job != IrPackJob::None) return;
        st_.db_job = IrDbJob::Downloading;
        st_.db_bytes = 0;
        st_.db_total = kDemoDbBytes;
        job_at_ = Clock::now();
    }
    void db_download_cancel() override {
        Change lk(*this);
        if (st_.db_job == IrDbJob::None) return;
        st_.db_job = IrDbJob::None;
        note("Stopped. Nothing was changed");
    }
    void db_remove() override {
        Change lk(*this);
        if (!st_.db_local || st_.db_job != IrDbJob::None) return;
        st_.db_local = false;
        st_.db_count = 0;
        note("Removed the offline remotes");
    }
    void record_cancel() override {
        Change lk(*this);
        st_.rec = IrRec::Idle;
    }
    void db_list(const std::string& path) override {
        Change lk(*this);
        st_.db_path = path;
        st_.db_error.clear();
        st_.db_busy = false;
        st_.db.clear();
        const size_t depth = path.empty() ? 0 : 1 + static_cast<size_t>(std::count(path.begin(), path.end(), '/'));
        std::string pack, rest;
        if (ir_pack_split(path, pack, rest)) {   // the pack's own folders: kinds, makes, models
            if (!pack_here_ || pack != "smartir") {
                st_.db_error = "That is not in the database any more";
            } else if (depth == 1) {
                for (const char* k : {"ACs", "Fans", "Lights", "Media_Players"}) st_.db.push_back({k, true, ""});
            } else if (depth == 2) {
                for (const char* k : {"Daikin", "Fujitsu", "Gree", "Hitachi", "LG", "Midea", "Mitsubishi_Electric", "Panasonic", "Samsung", "Toshiba"})
                    st_.db.push_back({k, true, ""});
            } else {
                const std::string brand = path.substr(path.rfind('/') + 1);
                for (const char* k : {"_RAC-10EH1+RAC-18EH1+RAS-10EH1_1081.ir", "_RAC-28NK1+RAC-36NK1_1086.ir", "_RAC-50HK1_1080.ir", "_RAK-35RXE_1089.ir",
                                      "_RAS-25YHA+RAS-35YHA_1082.ir", "_RAS-E14HB_1092.ir", "_RMC324EAD_1093.ir"})
                    st_.db.push_back({brand + k, false, ""});
            }
            return;
        }
        if (depth == 0) {
            for (const char* k : {"ACs", "Audio_and_Video_Receivers", "Blu-Ray", "Cable_Boxes", "Fans", "LED_Lighting",
                                  "Projectors", "SoundBars", "Streaming_Devices", "TVs"})
                st_.db.push_back({k, true, ""});
            if (pack_here_) st_.db.push_back({"@smartir", true, "SmartIR"});   // an installed pack, beside the kinds
        } else if (depth == 1) {
            for (const char* k : {"Hisense", "LG", "Panasonic", "Philips", "Samsung", "Sharp", "Sony", "TCL", "Toshiba", "Vizio"})
                st_.db.push_back({k, true, ""});
        } else {
            const std::string brand = path.substr(path.rfind('/') + 1);
            for (const char* k : {"TV.ir", "_Bravia.ir", "_Bravia_KDL-46W905A.ir", "_RM-YD092.ir", "_RMT_TX200U.ir", "_XBR.ir"})
                st_.db.push_back({brand + k, false, ""});
        }
    }
    void db_fetch(const std::string& path) override {
        Change lk(*this);
        std::vector<IrSignal> b;
        std::string pack, rest;
        if (ir_pack_split(path, pack, rest)) {   // an air conditioner as a pack has it: every state a button
            const std::pair<const char*, uint8_t> modes[] = {{"Cool", 0x31}, {"Heat", 0x41}, {"Dry", 0x21}};
            const std::pair<const char*, uint8_t> fans[] = {{"Auto", 0xAF}, {"Low", 0x3F}, {"High", 0x7F}};
            IrSignal off;
            off.name = "Off";
            off.raw = true;
            off.data = demo_ac(0x40, 0x30, 24, 0xAF);
            b.push_back(off);
            for (const auto& m : modes)
                for (uint8_t t = 16; t <= 30; ++t)
                    for (const auto& f : fans) {
                        IrSignal s;
                        s.name = std::string(m.first) + " " + std::to_string(t) + " " + f.first;
                        s.raw = true;
                        s.data = demo_ac(0x40, m.second, t, f.second);
                        b.push_back(std::move(s));
                    }
            keep_download(path.substr(path.rfind('/') + 1), b);
            return;
        }
        ir_file_parse(kSonyTvFile, b);
        for (const auto& f : demo_db_files())   // a remote "Find my remote" offered: its own buttons
            if (f.first == path) ir_file_parse(f.second, b);
        for (const auto& f : demo_ac_files())
            if (f.first == path) ir_file_parse(f.second, b);
        keep_download(path.substr(path.rfind('/') + 1), b);
    }

protected:
    const IrIndex* index() override { return &index_; }
    std::vector<std::string> extra_db_paths() override {   // the made-up pack's air conditioners
        std::vector<std::string> v;
        if (!pack_here_) return v;
        for (const char* k : {"Daikin", "Fujitsu", "Gree", "Hitachi", "LG", "Midea", "Mitsubishi_Electric", "Panasonic", "Samsung", "Toshiba"})
            v.push_back(std::string("@smartir/ACs/") + k + "/" + k + "_1.ir");
        return v;
    }
    std::string makers_key() override { return pack_here_ ? "smartir" : ""; }
    void fire_run(std::vector<IrSignal> codes) override {
        fire_codes_ = std::move(codes);
        fire_at_ = Clock::now();
    }
    void fire_cancel() override {
        Change lk(*this);
        if (st_.fire == IrFire::None) return;
        st_.fire = IrFire::None;
        note("Stopped after " + std::to_string(st_.fire_done) + " of " + std::to_string(st_.fire_total));
    }
    void tick() override {
        const auto now = Clock::now();
        if (st_.fire != IrFire::None) {   // a made-up transmitter: one code each 600 ms (the demo has few)
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - fire_at_).count();
            const int done = static_cast<int>(std::min<long long>(st_.fire_total, ms / 600));
            if (done != st_.fire_done || st_.fire_now.empty()) {
                ++st_.gen;
                st_.fire_done = done;
                st_.fire_now = fire_codes_[std::min<size_t>(done, fire_codes_.size() - 1)].name;
            }
            if (done >= st_.fire_total) {
                st_.fire = IrFire::None;
                note("Sent all " + std::to_string(st_.fire_total) + " codes");
            }
        }
        if (st_.pack_job != IrPackJob::None) {   // 10 MB in 2 s, then a moment each of checking and unpacking
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - pack_at_).count();
            ++st_.gen;
            st_.pack_bytes = std::min<long long>(st_.pack_total, ms * (st_.pack_total / 2000));
            st_.pack_job = ms < 2000 ? IrPackJob::Downloading : ms < 2600 ? IrPackJob::Checking : ms < 3400 ? IrPackJob::Unpacking : IrPackJob::None;
            if (st_.pack_job == IrPackJob::None) {
                pack_here_ = true;
                show_packs({demo_pack(true)});
                note("SmartIR: 541 remotes installed");
            }
        }
        if (st_.db_job != IrDbJob::None) {   // 1.2 MB in 2.4 s, then a moment each of unpacking and listing
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - job_at_).count();
            ++st_.gen;
            st_.db_bytes = std::min<long long>(kDemoDbBytes, ms * (kDemoDbBytes / 2400));
            st_.db_job = ms < 2400 ? IrDbJob::Downloading : ms < 3000 ? IrDbJob::Unpacking : ms < 3400 ? IrDbJob::Indexing : IrDbJob::None;
            if (st_.db_job == IrDbJob::None) {
                st_.db_local = true;
                st_.db_count = 1957;
                note("1957 remotes are on this device now");
            }
        }
        if (st_.rec != IrRec::Waiting) return;
        if (now < rec_at_) {
            if (st_.rec_left_s != 29) ++st_.gen;
            st_.rec_left_s = 29;
            return;
        }
        // What the made-up remote sends. Recording a button: always NEC 04/1A. Find my remote,
        // by turns: an LG remote (Power, then Home, then a button no list has), an air conditioner
        // (no known protocol, and states no file has: cool 25, then heat 20, then fan), a remote
        // that is in no list.
        IrSignal s;
        s.protocol = "NEC";
        s.address = 0x04;
        s.command = 0x1A;
        bool decoded = true;
        if (finding_) {
            const int turn = (find_round_ + 2) % 3;
            const size_t n = st_.find_pressed.size();
            if (turn == 0) s.command = n == 0 ? 0x08 : n == 1 ? 0x7C : 0xE3;
            else if (turn == 1) decoded = false;
            else { s.address = 0x55; s.command = 0x01; }
        }
        uint32_t hz = 0;
        float duty = 0;
        ir_encode(s, s.data, hz, duty);
        if (!decoded) {
            const size_t n = st_.find_pressed.size();
            s = IrSignal{};
            s.data = n == 0 ? demo_ac(0x00, 0x31, 25, 0xAF) : n == 1 ? demo_ac(0x00, 0x41, 20, 0xAF) : demo_ac(0x00, 0x61, 25 + static_cast<uint8_t>(n), 0x7F);
            for (size_t i = 0; i < s.data.size(); ++i) s.data[i] = i % 2 == 0 ? s.data[i] + 60 : s.data[i] - 60;   // as a receiver hears it
        }
        st_.caught = s;
        st_.caught_decoded = decoded;
        st_.rec = IrRec::Caught;
        ++st_.gen;
    }
    std::vector<IrRemoteInfo> store_list() override {
        std::vector<IrRemoteInfo> v;
        for (const auto& kv : store_) v.push_back({kv.first, static_cast<int>(kv.second.size())});
        return v;
    }
    bool store_load(const std::string& name, std::vector<IrSignal>& out) override {
        const auto it = store_.find(name);
        if (it == store_.end()) return false;
        out = it->second;
        return true;
    }
    bool store_save(const std::string& name, const std::vector<IrSignal>& buttons) override {
        store_[name] = buttons;
        return true;
    }
    void store_remove(const std::string& name) override { store_.erase(name); }

private:
    std::map<std::string, std::vector<IrSignal>> store_;
    static constexpr long long kDemoDbBytes = 1171239;
    Clock::time_point rec_at_{}, job_at_{}, pack_at_{};
    bool pack_here_{false};
    IrIndex index_{demo_index()};
    std::vector<IrSignal> fire_codes_;
    Clock::time_point fire_at_{};
    int find_round_{0};
};

}  // namespace
}  // namespace velvet

// ================================================================ the real thing (Linux)
#if defined(__linux__) && !defined(__EMSCRIPTEN__)

#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <csignal>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <linux/lirc.h>
#include <poll.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

#include "json_lite.h"

namespace velvet {
namespace {

namespace fs = std::filesystem;

static_assert(kMode2Space == LIRC_MODE2_SPACE && kMode2Pulse == LIRC_MODE2_PULSE && kMode2Frequency == LIRC_MODE2_FREQUENCY &&
              kMode2Timeout == LIRC_MODE2_TIMEOUT && kMode2Mask == LIRC_MODE2_MASK && kMode2Value == LIRC_VALUE_MASK,
              "the MODE2 layout above is the kernel's");
#ifdef LIRC_MODE2_OVERFLOW
static_assert(kMode2Overflow == LIRC_MODE2_OVERFLOW, "the MODE2 layout above is the kernel's");
#endif
constexpr int kRecSeconds = 30;
constexpr long kDbCacheSeconds = 24 * 3600;
const char kDbApi[] = "https://api.github.com/repos/Lucaslhm/Flipper-IRDB/contents/";
const char kDbRaw[] = "https://raw.githubusercontent.com/Lucaslhm/Flipper-IRDB/main/";
// The whole database in one request (about 18 MB), for "Download all remotes for offline use".
const char kDbArchive[] = "https://codeload.github.com/Lucaslhm/Flipper-IRDB/tar.gz/refs/heads/main";
constexpr long long kDbArchiveBytes = 17540631;
// Optic's own repository of remotes (made by tools/make-ir-packs.py): packs.json lists the packs
// of extra remotes and the trimmed copy of Flipper-IRDB that "Download all remotes" takes first.
// The one place this address is written. OPTIC_REMOTES_URL names another (a folder served by
// `python3 -m http.server`, or file:///...), for trying things out before they are published.
const char kPacksBase[] = "https://raw.githubusercontent.com/zedward856-spec/optic-remotes/main/";
constexpr long kPacksCacheSeconds = 600;

std::string packs_base() {
    const char* e = std::getenv("OPTIC_REMOTES_URL");
    std::string b = e && *e ? e : kPacksBase;
    if (b.back() != '/') b += '/';
    return b;
}

std::string home_dir() {
    const char* h = std::getenv("HOME");
    return h && *h ? h : "/tmp";
}

std::string read_text(const std::string& path, size_t max = 4u << 20) {
    std::string out;
    if (FILE* f = std::fopen(path.c_str(), "rb")) {
        char buf[8192];
        size_t n;
        while (out.size() < max && (n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
        std::fclose(f);
    }
    return out;
}

// The names of the kernel's LIRC devices ("lirc0", ...), from /sys/class/rc/rc*/ and /dev.
// Only directory listings: nothing is opened.
std::vector<std::string> lirc_names() {
    std::vector<std::string> names;
    auto is_lirc = [](const char* n) {
        if (std::strncmp(n, "lirc", 4) != 0 || !n[4]) return false;
        for (const char* p = n + 4; *p; ++p)
            if (!std::isdigit(static_cast<unsigned char>(*p))) return false;
        return true;
    };
    auto add = [&](const char* n) {
        if (is_lirc(n) && std::find(names.begin(), names.end(), n) == names.end()) names.emplace_back(n);
    };
    if (DIR* rc = opendir("/sys/class/rc")) {
        while (const dirent* e = readdir(rc)) {
            if (std::strncmp(e->d_name, "rc", 2) != 0) continue;
            if (DIR* one = opendir((std::string("/sys/class/rc/") + e->d_name).c_str())) {
                while (const dirent* l = readdir(one)) add(l->d_name);
                closedir(one);
            }
        }
        closedir(rc);
    }
    if (DIR* dev = opendir("/dev")) {
        while (const dirent* e = readdir(dev)) add(e->d_name);
        closedir(dev);
    }
    std::sort(names.begin(), names.end());
    return names;
}

// Percent-encodes a database path for a URL ('/' stays).
std::string url_path(const std::string& s) {
    std::string r;
    char buf[4];
    for (char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' || c == '/') r += ch;
        else {
            std::snprintf(buf, sizeof buf, "%%%02X", c);
            r += buf;
        }
    }
    return r;
}

// Every .ir file under `root` as its path in the database ("TVs/Sony/SonyTV.ir"), sorted.
// Only real folders and files with names this app will touch; links are not followed.
std::vector<std::string> local_ir_files(const std::string& root) {
    std::vector<std::string> found;
    std::vector<std::string> todo{""};
    std::error_code ec;
    while (!todo.empty()) {
        const std::string rel = todo.back();
        todo.pop_back();
        for (const auto& e : fs::directory_iterator(rel.empty() ? root : root + "/" + rel, ec)) {
            const std::string name = e.path().filename().string();
            if (!ir_db_name_ok(name)) continue;
            const std::string sub = rel.empty() ? name : rel + "/" + name;
            const fs::file_status st = e.symlink_status(ec);
            if (fs::is_directory(st)) {
                if (sub.size() < 200) todo.push_back(sub);
            } else if (fs::is_regular_file(st) && name.size() > 3 && name.compare(name.size() - 3, 3, ".ir") == 0 && sub.size() <= 240 &&
                       e.file_size(ec) <= (4u << 20)) {
                found.push_back(sub);
            }
        }
    }
    std::sort(found.begin(), found.end());
    return found;
}

class LinuxIr final : public IrBase {
public:
    explicit LinuxIr(std::vector<std::string> asset_roots) : roots_(std::move(asset_roots)) {
        dir_ = home_dir() + "/.local/share/optic-suite/remotes";
        cache_ = home_dir() + "/.cache/optic-suite/irdb";
        data_ = home_dir() + "/.local/share/optic-suite/irdb";
        st_.remotes = store_list();
        local_probe();
        installed_ = scan_installed();   // (a look into one folder; the manifest is asked for when the page wants it)
        compose_packs();
        worker_ = std::thread([this] { run(); });
        post([this] { scan(); });
    }
    ~LinuxIr() override {
        {
            std::lock_guard<std::mutex> lk(qmu_);
            stop_ = true;
            q_.clear();
        }
        ++rec_gen_;
        dl_cancel_ = true;
        if (const pid_t c = child_.load(); c > 0) kill(c, SIGTERM);
        if (const pid_t c = dl_child_.load(); c > 0) kill(c, SIGTERM);
        cv_.notify_all();
        quit_ = true;
        if (worker_.joinable()) worker_.join();
        if (dl_thread_.joinable()) dl_thread_.join();
        if (reindex_thread_.joinable()) reindex_thread_.join();
    }

    // The whole database, on its own thread (sending and recording go on meanwhile).
    void db_download() override {
        {
            Change lk(*this);
            if (st_.db_job != IrDbJob::None || st_.pack_job != IrPackJob::None) return;
            st_.db_job = IrDbJob::Downloading;
            st_.db_bytes = 0;
            st_.db_total = 0;
        }
        if (dl_thread_.joinable()) dl_thread_.join();   // the last one: over, or it would still be the job
        dl_cancel_ = false;
        dl_thread_ = std::thread([this] { download_all(); });
    }
    void db_download_cancel() override {
        dl_cancel_ = true;
        if (const pid_t c = dl_child_.load(); c > 0) kill(c, SIGTERM);
    }
    void db_remove() override {
        {
            Change lk(*this);
            if (st_.db_job != IrDbJob::None || local_root_.empty() || local_root_ != data_ + "/db") return;
        }
        post([this] {
            std::error_code ec;
            {
                std::lock_guard<std::mutex> fl(fs_mu_);
                const std::string old = data_ + "/tmp-old";
                fs::remove_all(old, ec);
                fs::rename(data_ + "/db", old, ec);
                fs::remove_all(old, ec);
                fs::remove(data_ + "/index.txt", ec);
            }
            Change lk(*this);
            local_root_.clear();
            st_.db_local = false;
            st_.db_count = 0;
            index_.reset();
            index_tried_ = false;
            note("Removed the offline remotes");
        });
    }

    // ---- extra remotes ----
    void packs_refresh(bool force) override {
        {
            Change lk(*this);
            if (st_.packs_busy) return;
            st_.packs_busy = true;
            st_.packs_error.clear();
        }
        post([this, force] {
            std::vector<IrPackInfo> listed;
            std::string warn;
            const bool ok = manifest_load(force, nullptr, listed, warn);
            std::vector<Installed> here = scan_installed();
            Change lk(*this);
            installed_ = std::move(here);
            manifest_ = ok ? std::move(listed) : std::vector<IrPackInfo>{};
            st_.packs_listed = ok;
            st_.packs_error = warn;
            st_.packs_busy = false;
            compose_packs();
        });
    }
    void pack_install(const std::string& id) override {
        IrPackInfo info;
        {
            Change lk(*this);
            if (st_.db_job != IrDbJob::None || st_.pack_job != IrPackJob::None) return;
            for (const IrPackInfo& m : manifest_)
                if (m.id == id && m.role == "extra" && !m.files.empty()) info = m;
            if (info.id.empty()) {
                note("That pack is not in the list any more");
                return;
            }
            st_.pack_job = IrPackJob::Downloading;
            st_.pack_job_id = id;
            st_.pack_bytes = 0;
            st_.pack_total = info.files[0].bytes;
        }
        if (dl_thread_.joinable()) dl_thread_.join();   // the last one: over, or it would still be the job
        dl_cancel_ = false;
        dl_thread_ = std::thread([this, info] { install_pack(info); });
    }
    void pack_cancel() override { db_download_cancel(); }
    void find_start() override {
        ++find_gen_;   // a lookup still on its way is for the search before
        IrBase::find_start();
    }
    void pack_remove(const std::string& id) override {
        std::string title;
        {
            Change lk(*this);
            if (st_.db_job != IrDbJob::None || st_.pack_job != IrPackJob::None) return;
            for (const Installed& in : installed_)
                if (in.pack.id == id) title = in.pack.title;
            if (title.empty()) return;
        }
        post([this, id, title] {
            std::error_code ec;
            const std::string old = data_ + "/tmp-pack-old";
            fs::remove_all(old, ec);
            {
                std::lock_guard<std::mutex> pl(packs_mu_);
                fs::rename(data_ + "/packs/" + id, old, ec);
            }
            fs::remove_all(old, ec);   // (a couple of hundred megabytes: not while anything waits for the lock)
            fs::remove(data_ + "/packs", ec);   // (when it was the last one)
            std::vector<Installed> here = scan_installed();
            Change lk(*this);
            installed_ = std::move(here);
            compose_packs();
            note("Removed " + title);
        });
    }

#ifdef OPTIC_IR_SELFTEST_MAIN
    // For the tests: the search find_add makes, for presses that no receiver heard.
    IrFound find_presses(const std::vector<IrPress>& presses) {
        std::shared_ptr<IrIndex> main;
        std::vector<std::pair<std::string, std::string>> pieces;
        {
            std::lock_guard<std::recursive_mutex> lk(mu_);
            if (!index()) return IrFound{};
            main = index_;
            pieces = piece_list();
        }
        return search_all(*main, pieces, presses, -1);
    }
    // For the tests: as if the receiver had just heard these timings.
    void heard_for_test(const std::vector<uint32_t>& timings) {
        Change lk(*this);
        IrSignal s;
        st_.caught_decoded = ir_decode(timings, s);
        s.data = timings;
        st_.caught = s;
        st_.rec = IrRec::Caught;
    }
#endif

    void send(int i) override {
        IrSignal s;
        {
            Change lk(*this);
            if (i < 0 || i >= static_cast<int>(st_.buttons.size()) || st_.sending) return;
            s = st_.buttons[i];
            st_.sending = true;
        }
        post([this, s] {
            const std::string result = transmit(s);
            Change lk(*this);
            st_.sending = false;
            note(result);
        });
    }
    void record_start() override {
        {
            Change lk(*this);
            if (st_.rec == IrRec::Waiting) return;
            st_.rec = IrRec::Waiting;
            st_.rec_left_s = kRecSeconds;
            st_.rec_error.clear();
        }
        const int gen = ++rec_gen_;
        post([this, gen] { record(gen); });
    }
    void record_cancel() override {
        ++rec_gen_;
        Change lk(*this);
        st_.rec = IrRec::Idle;
    }
    void db_list(const std::string& path) override {
        {
            Change lk(*this);
            st_.db_busy = true;
            st_.db_path = path;
            st_.db.clear();
            st_.db_error.clear();
        }
        post([this, path] { list_folder(path); });
    }
    void db_fetch(const std::string& path) override {
        {
            Change lk(*this);
            if (st_.db_busy) return;
            st_.db_busy = true;
            st_.db_error.clear();
        }
        post([this, path] { fetch_file(path); });
    }

protected:
    void tick() override {
        struct stat sb {};
        if (st_.db_job == IrDbJob::Downloading && stat((data_ + "/tmp-download.tar.gz").c_str(), &sb) == 0 && st_.db_bytes != static_cast<long long>(sb.st_size)) {
            st_.db_bytes = static_cast<long long>(sb.st_size);
            ++st_.gen;
        }
        if (st_.pack_job == IrPackJob::Downloading && stat((data_ + "/tmp-pack.tar.gz").c_str(), &sb) == 0 && st_.pack_bytes != static_cast<long long>(sb.st_size)) {
            st_.pack_bytes = static_cast<long long>(sb.st_size);
            ++st_.gen;
        }
    }
    // The installed packs' lookup lists as (file, what goes before its remotes' paths). With mu_ held.
    std::vector<std::pair<std::string, std::string>> piece_list() {
        std::vector<std::pair<std::string, std::string>> v;
        for (const Installed& in : installed_)
            for (const std::string& piece : in.pieces) v.emplace_back(data_ + "/packs/" + in.pack.id + "/index/" + piece, "@" + in.pack.id + "/");
        return v;
    }
    // The search over the app's list and the packs' lists, the latter read from the device a
    // piece at a time: what is in memory is one piece (some hundred kilobytes), however many
    // packs there are. `gen`: given up when a newer search has begun (-1: never).
    IrFound search_all(const IrIndex& main, const std::vector<std::pair<std::string, std::string>>& pieces, const std::vector<IrPress>& presses, int gen) {
        IrFinder finder(presses);
        finder.add(main);
        for (const auto& piece : pieces) {
            if (gen >= 0 && gen != find_gen_) break;
            std::string text;
            {
                std::lock_guard<std::mutex> pl(packs_mu_);
                text = read_text(piece.first, 16u << 20);
            }
            IrIndex ix;
            if (ir_index_parse(text, ix)) finder.add(ix, piece.second);
        }
        return finder.finish();
    }
    // With packs installed the lookup takes a moment (their lists are megabytes): it runs on the
    // worker, the page shows "Looking it up..." until find_busy is off again.
    void find_run(const IrIndex& ix) override {
        if (installed_.empty() || !index_) return IrBase::find_run(ix);
        st_.find_busy = true;
        const int gen = ++find_gen_;
        post([this, gen, main = index_, pieces = piece_list(), presses = presses_] {
            IrFound found = search_all(*main, pieces, presses, gen);
            Change lk(*this);
            if (gen != find_gen_) return;   // the search was begun anew meanwhile
            find_show(std::move(found));
            st_.find_busy = false;
        });
    }
    std::vector<std::string> extra_db_paths() override {   // the packs' folders, walked (no lists read)
        std::vector<std::string> v;
        std::lock_guard<std::mutex> pl(packs_mu_);
        for (const Installed& in : installed_) {
            const fs::path root = data_ + "/packs/" + in.pack.id + "/db";
            std::error_code ec;
            for (fs::recursive_directory_iterator it(root, fs::directory_options::none, ec), end; !ec && it != end; it.increment(ec)) {
                if (it.depth() > 3) { it.disable_recursion_pending(); continue; }
                const std::string name = it->path().filename().string();
                if (name.size() > 3 && name.compare(name.size() - 3, 3, ".ir") == 0 && it->is_regular_file(ec))
                    v.push_back("@" + in.pack.id + "/" + it->path().lexically_relative(root).generic_string());
            }
        }
        return v;
    }
    void fire_run(std::vector<IrSignal> codes) override {
        const int gen = ++fire_gen_;
        post([this, gen, codes = std::move(codes)] {
            size_t i = 0;
            std::string err;
            for (; i < codes.size(); ++i) {
                {
                    Change lk(*this);
                    if (gen != fire_gen_) return;   // stopped (fire_cancel has said how far it got)
                    st_.fire_done = static_cast<int>(i);
                    st_.fire_now = codes[i].name;
                }
                const std::string r = transmit(codes[i]);
                if (r == "No transmitter found" || r.rfind("Can't open", 0) == 0 || r.rfind("Couldn't send", 0) == 0) {
                    err = r;   // the transmitter is gone: no point going on
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(kIrFireGapMs));
            }
            Change lk(*this);
            if (gen != fire_gen_) return;
            st_.fire = IrFire::None;
            st_.fire_done = static_cast<int>(i);
            note(err.empty() ? "Sent all " + std::to_string(codes.size()) + " codes" : err);
        });
    }
    void fire_cancel() override {
        Change lk(*this);
        if (st_.fire == IrFire::None) return;
        ++fire_gen_;
        st_.fire = IrFire::None;
        note("Stopped after " + std::to_string(st_.fire_done) + " of " + std::to_string(st_.fire_total));
    }
    std::string makers_key() override {
        std::string k;
        for (const Installed& in : installed_) k += in.pack.id + "=" + in.pack.have + ";";
        return k;
    }
    int find_extra_listed() override {
        int n = 0;
        for (const Installed& in : installed_) n += in.listed;
        return n;
    }
    // The lookup list: the one made from the database on this device if there is one, else the
    // one that came with the app. Read once (about 200 KB).
    const IrIndex* index() override {
        if (index_tried_) return index_.get();
        index_tried_ = true;
        std::vector<std::string> places;
        if (!local_root_.empty()) places.push_back(data_ + "/index.txt");
        if (const char* e = std::getenv("OPTIC_IRDB_INDEX"); e && *e) places.emplace_back(e);
        for (const std::string& r : roots_) places.push_back(r + "/ir/irdb-index.txt");
        for (const std::string& p : places) {
            auto ix = std::make_shared<IrIndex>();
            if (ir_index_parse(read_text(p), *ix)) {
                // a list an older app made from the database on this device knows no raw
                // recordings: it serves until it has been made again (on a thread of its own:
                // listening for a button must not wait for that)
                if (ix->version < 2 && p == data_ + "/index.txt" && !reindexing_ && !reindex_thread_.joinable()) {
                    reindexing_ = true;
                    reindex_thread_ = std::thread([this] { reindex(); });
                }
                index_ = std::move(ix);
                break;
            }
        }
        return index_.get();
    }
    // ---- saved remotes: one Flipper .ir file each ----
    std::string file_of(const std::string& name) const { return dir_ + "/" + name + ".ir"; }
    std::vector<IrRemoteInfo> store_list() override {
        std::vector<IrRemoteInfo> v;
        std::error_code ec;
        for (const auto& e : fs::directory_iterator(dir_, ec)) {
            const fs::path& p = e.path();
            if (p.extension() != ".ir" || !e.is_regular_file(ec)) continue;
            const std::string name = p.stem().string();
            if (name.empty() || name != ir_safe_name(name)) continue;   // only names this page can type
            std::vector<IrSignal> b;
            ir_file_parse(read_text(p.string()), b);
            v.push_back({name, static_cast<int>(b.size())});
        }
        std::sort(v.begin(), v.end(), [](const IrRemoteInfo& a, const IrRemoteInfo& b) {
            return strcasecmp(a.name.c_str(), b.name.c_str()) < 0;
        });
        return v;
    }
    bool store_load(const std::string& name, std::vector<IrSignal>& out) override {
        if (name.empty() || name != ir_safe_name(name)) return false;
        std::error_code ec;
        if (!fs::exists(file_of(name), ec)) return false;
        ir_file_parse(read_text(file_of(name)), out);
        return true;
    }
    bool store_save(const std::string& name, const std::vector<IrSignal>& buttons) override {
        if (name.empty() || name != ir_safe_name(name)) return false;
        std::error_code ec;
        fs::create_directories(dir_, ec);
        const std::string tmp = file_of(name) + ".tmp";
        {
            std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
            f << ir_file_write(buttons);
            if (!f.good()) return false;
        }
        fs::rename(tmp, file_of(name), ec);
        return !ec;
    }
    void store_remove(const std::string& name) override {
        if (name.empty() || name != ir_safe_name(name)) return;
        std::error_code ec;
        fs::remove(file_of(name), ec);
    }

private:
    // ---- the worker ----
    void post(std::function<void()> job) {
        {
            std::lock_guard<std::mutex> lk(qmu_);
            q_.push_back(std::move(job));
        }
        cv_.notify_one();
    }
    void run() {
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock<std::mutex> lk(qmu_);
                cv_.wait(lk, [this] { return stop_ || !q_.empty(); });
                if (stop_) return;
                job = std::move(q_.front());
                q_.pop_front();
            }
            job();
        }
    }

    // ---- the devices ----
    // Asks each /dev/lircN what it can do: the first that sends pulses is the transmitter, the
    // first that receives raw timings (MODE2) the receiver.
    void scan() {
        std::string tx, rx, denied;
        uint32_t tx_feat = 0, rx_feat = 0;
        for (const std::string& n : lirc_names()) {
            const std::string path = "/dev/" + n;
            const int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0) {
                if (errno == EACCES && denied.empty()) denied = n;
                std::fprintf(stderr, "[optic] ir: %s: %s\n", path.c_str(), std::strerror(errno));
                continue;
            }
            uint32_t feat = 0;
            if (ioctl(fd, LIRC_GET_FEATURES, &feat) == 0) {
                std::fprintf(stderr, "[optic] ir: %s features 0x%08x%s%s\n", path.c_str(), feat,
                             (feat & LIRC_CAN_SEND_PULSE) ? " send" : "", (feat & LIRC_CAN_REC_MODE2) ? " receive" : "");
                if ((feat & LIRC_CAN_SEND_PULSE) && tx.empty()) { tx = n; tx_feat = feat; }
                if ((feat & LIRC_CAN_REC_MODE2) && rx.empty()) { rx = n; rx_feat = feat; }
            }
            ::close(fd);
        }
        Change lk(*this);
        st_.tx = tx;
        st_.rx = rx;
        tx_feat_ = tx_feat;
        rx_feat_ = rx_feat;
        st_.scanned = true;
        if (tx.empty() && rx.empty()) st_.devices = denied.empty() ? "No transmitter or receiver found" : "No permission for /dev/" + denied;
        else st_.devices = (tx.empty() ? std::string("No transmitter found") : "send: " + tx) + "  " +
                           (rx.empty() ? std::string("No receiver found") : "receive: " + rx);
    }

    // Sends one press. Returns the line to show.
    std::string transmit(const IrSignal& s) {
        std::vector<uint32_t> t;
        uint32_t hz = 38000;
        float duty = 0.33f;
        std::string why;
        if (!ir_encode(s, t, hz, duty, &why, toggle_)) return why;
        toggle_ = !toggle_;
        std::string tx;
        uint32_t feat = 0;
        {
            Change lk(*this);
            tx = st_.tx;
            feat = tx_feat_;
        }
        if (tx.empty()) return "No transmitter found";
        const int fd = ::open(("/dev/" + tx).c_str(), O_WRONLY | O_CLOEXEC);
        if (fd < 0) return "Can't open " + tx + ": " + std::strerror(errno);
        uint32_t v = LIRC_MODE_PULSE;
        ioctl(fd, LIRC_SET_SEND_MODE, &v);
        v = hz;
        const bool carrier_ok = ioctl(fd, LIRC_SET_SEND_CARRIER, &v) >= 0;
        if (feat & LIRC_CAN_SET_SEND_DUTY_CYCLE) {
            v = static_cast<uint32_t>(std::max(1L, std::min(99L, std::lround(duty * 100))));
            ioctl(fd, LIRC_SET_SEND_DUTY_CYCLE, &v);
        }
        // The kernel takes at most about half a second of signal in one write and waits until
        // it is out; longer signals go in pieces, the gap between them slept here.
        std::vector<uint32_t> gaps;
        const auto pieces = ir_split_for_lirc(t, gaps);
        std::string err;
        for (size_t i = 0; i < pieces.size() && err.empty(); ++i) {
            const size_t bytes = pieces[i].size() * sizeof(uint32_t);
            const ssize_t n = ::write(fd, pieces[i].data(), bytes);
            if (n < 0) err = std::string("Couldn't send: ") + std::strerror(errno);
            else if (static_cast<size_t>(n) != bytes) err = "Couldn't send all of it";
            else if (gaps[i]) usleep(std::min<uint32_t>(gaps[i], 1000000));
        }
        ::close(fd);
        if (!err.empty()) return err;
        return "Sent " + s.name + (carrier_ok ? "" : " (carrier not set)");
    }

    // Waits for one button: timings from the first pulse to the first long silence.
    // `gen` is this request's number: a cancel or a newer request makes it stale.
    void record(int gen) {
        if (gen != rec_gen_) return;
        std::string rx;
        uint32_t feat = 0;
        {
            std::lock_guard<std::recursive_mutex> lk(mu_);
            rx = st_.rx;
            feat = rx_feat_;
        }
        auto fail = [this, gen](const std::string& why) {
            Change lk(*this);
            if (gen != rec_gen_ || st_.rec != IrRec::Waiting) return;
            st_.rec = IrRec::Failed;
            st_.rec_error = why;
        };
        if (rx.empty()) return fail("No receiver found");
        const int fd = ::open(("/dev/" + rx).c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) return fail("Can't open " + rx + ": " + std::strerror(errno));
        uint32_t v = LIRC_MODE_MODE2;
        if (ioctl(fd, LIRC_SET_REC_MODE, &v) < 0) {
            ::close(fd);
            return fail(rx + " gives no raw timings");
        }
        if (feat & LIRC_CAN_SET_REC_TIMEOUT) {   // have the kernel report the end of a burst sooner
            v = IrCapture::kGapUs;
            ioctl(fd, LIRC_SET_REC_TIMEOUT, &v);
        }
        uint32_t buf[256];
        while (::read(fd, buf, sizeof buf) > 0) {}   // whatever came before now is not the button

        IrCapture cap;
        const auto t0 = Clock::now();
        auto last = t0;
        while (!cap.done() && gen == rec_gen_) {
            const auto now = Clock::now();
            const int left = kRecSeconds - static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(now - t0).count());
            if (left <= 0) break;
            {
                std::lock_guard<std::recursive_mutex> lk(mu_);
                if (st_.rec_left_s != left) ++st_.gen;   // (once a second)
                st_.rec_left_s = left;
            }
            pollfd p{fd, POLLIN, 0};
            const int r = poll(&p, 1, 50);
            if (r < 0 && errno != EINTR) break;
            if (r <= 0 || !(p.revents & POLLIN)) {
                if (r > 0 && (p.revents & (POLLERR | POLLHUP | POLLNVAL))) break;
                // nothing more for a while after a burst: that was the button
                if (cap.started() && now - last > std::chrono::microseconds(2 * IrCapture::kGapUs)) cap.quiet();
                continue;
            }
            const ssize_t n = ::read(fd, buf, sizeof buf);
            if (n <= 0) continue;
            last = Clock::now();
            for (size_t i = 0; i < static_cast<size_t>(n) / sizeof(uint32_t) && !cap.done(); ++i) cap.feed(buf[i]);
        }
        ::close(fd);
        Change lk(*this);
        if (gen != rec_gen_ || st_.rec != IrRec::Waiting) return;   // cancelled meanwhile
        if (!cap.done()) {
            st_.rec = IrRec::Nothing;
            return;
        }
        IrSignal s;
        s.frequency = 38000;   // a demodulating receiver does not tell the carrier
        s.duty = 0.33f;
        st_.caught_decoded = ir_decode(cap.timings(), s);
        s.data = cap.timings();
        st_.caught = s;
        st_.rec = IrRec::Caught;
    }

    // ---- the online database ----
    // Runs argv (no shell). Returns the exit status (-1: did not run) and what it printed.
    int run_cmd(const std::vector<std::string>& argv, std::string& out, std::atomic<pid_t>* slot = nullptr) {
        std::atomic<pid_t>& child = slot ? *slot : child_;
        int fd[2];
        if (pipe(fd)) return -1;
        std::vector<char*> a;
        for (auto& s : argv) a.push_back(const_cast<char*>(s.c_str()));
        a.push_back(nullptr);
        const pid_t pid = fork();
        if (pid == 0) {
            dup2(fd[1], 1);
            const int nul = ::open("/dev/null", O_RDWR);
            if (nul >= 0) { dup2(nul, 0); dup2(nul, 2); }
            ::close(fd[0]);
            ::close(fd[1]);
            execvp(a[0], a.data());
            _exit(127);
        }
        ::close(fd[1]);
        int st = -1;
        if (pid > 0) {
            child = pid;
            char buf[1024];
            ssize_t n;
            while ((n = ::read(fd[0], buf, sizeof buf)) > 0) out.append(buf, static_cast<size_t>(n));
            int ws = 0;
            if (waitpid(pid, &ws, 0) == pid && WIFEXITED(ws)) st = WEXITSTATUS(ws);
            child = 0;
        }
        ::close(fd[0]);
        return st;
    }
    // Downloads url to dest. Returns the HTTP status, 0 when GitHub was not reached, -1 without curl.
    int http_get(const std::string& url, const std::string& dest, bool api) {
        std::error_code ec;
        fs::create_directories(cache_, ec);
        std::vector<std::string> argv{"curl", "-sS", "-L", "--connect-timeout", "8", "--max-time", "25",
                                      "--max-filesize", "4000000", "-A", "optic-suite", "-o", dest, "-w", "%{http_code}"};
        if (api) argv.insert(argv.end(), {"-H", "Accept: application/vnd.github+json"});
        argv.push_back(url);
        std::string out;
        const int st = run_cmd(argv, out);
        if (st == 127 || st < 0) return -1;
        const int code = std::atoi(out.c_str());
        return st == 0 || code >= 400 ? code : 0;
    }
    // Downloads url to dest on the thread that asks (`slot`: where its curl is noted, so it can be
    // stopped). 200: it is there. Else the HTTP status, 0 when the place was not reached, -1 without curl.
    int fetch(const std::string& url, const std::string& dest, long long max_bytes, int max_seconds, std::atomic<pid_t>* slot) {
        std::string out;
        const int st = run_cmd({"curl", "-sS", "-L", "--connect-timeout", "10", "--max-time", std::to_string(max_seconds), "--max-filesize", std::to_string(max_bytes),
                                "-A", "optic-suite", "-o", dest, "-w", "%{http_code}", url}, out, slot);
        if (st == 127 || st < 0) return -1;
        if (st == 63) return -3;   // curl: more than --max-filesize
        if (st == 0 && url.compare(0, 7, "file://") == 0) return 200;
        const int code = std::atoi(out.c_str());
        return st == 0 || code >= 400 ? code : 0;
    }
    static std::string pack_http_error(int code) {
        if (code == 404) return "Not published there (yet)";
        if (code == -3) return "Bigger than the list of packs says: not installed";
        if (code == 403 || code == 429) return "GitHub's hourly limit is used up, try later";
        if (code == -1) return "curl is not installed";
        if (code == 0) return "Can't reach GitHub";
        return "GitHub answered " + std::to_string(code);
    }
    // The sha256 of a file and its size. False if it can't be read or `cancel` came.
    static bool sha256_file(const std::string& path, std::string& hex, long long& size, const std::atomic<bool>* cancel) {
        FILE* f = std::fopen(path.c_str(), "rb");
        if (!f) return false;
        IrSha256 sha;
        std::vector<char> buf(64 << 10);
        size = 0;
        size_t n;
        bool ok = true;
        while (ok && (n = std::fread(buf.data(), 1, buf.size(), f)) > 0) {
            sha.update(buf.data(), n);
            size += static_cast<long long>(n);
            ok = !(cancel && *cancel);
        }
        ok = ok && !std::ferror(f);
        std::fclose(f);
        hex = sha.hex();
        return ok;
    }
    // The manifest: the copy kept here while it is younger than ten minutes (and from the same
    // address), else fetched afresh. True when there is one to go by (`warn`: it is an older
    // copy, and why); false: none, and `warn` says why.
    bool manifest_load(bool force, std::atomic<pid_t>* slot, std::vector<IrPackInfo>& out, std::string& warn) {
        std::error_code ec;
        fs::create_directories(cache_, ec);
        const std::string base = packs_base(), file = cache_ + "/packs.json", tmp = file + (slot ? ".dl.tmp" : ".tmp");
        const bool have = read_text(file + ".from", 600) == base && ir_manifest_parse(read_text(file, kManifestMax + 1), out);
        struct stat sb {};
        const long age = have && stat(file.c_str(), &sb) == 0 ? static_cast<long>(time(nullptr) - sb.st_mtime) : -1;
        if (have && !force && age >= 0 && age < kPacksCacheSeconds) return true;
        const int code = fetch(base + "packs.json", tmp, static_cast<long long>(kManifestMax), 25, slot);
        std::vector<IrPackInfo> fresh;
        std::string why;
        if (code == 200 && ir_manifest_parse(read_text(tmp, kManifestMax + 1), fresh, &why)) {
            fs::rename(tmp, file, ec);
            std::ofstream from(file + ".from", std::ios::binary | std::ios::trunc);
            from << base;
            out = std::move(fresh);
            return true;
        }
        fs::remove(tmp, ec);
        warn = code == 200 ? why : pack_http_error(code);
        if (have) warn += ": an older list";
        else out.clear();
        return have;
    }
    // ---- packs on this device: <data>/packs/<id>/ with db/ (the remotes), index/ (lookup
    // lists) and INSTALLED (what it is, written when it was put there) ----
    struct Installed {
        IrPack pack;                       // as far as the device knows it (`have` = its version)
        int listed{0};                     // remotes in its lookup lists
        std::vector<std::string> pieces;   // index/000.txt ..., sorted
    };
    std::vector<Installed> scan_installed() {
        std::vector<Installed> found;
        std::error_code ec;
        std::lock_guard<std::mutex> pl(packs_mu_);
        for (const auto& e : fs::directory_iterator(data_ + "/packs", ec)) {
            const std::string id = e.path().filename().string();
            if (!ir_pack_id_ok(id) || !fs::is_directory(e.symlink_status(ec)) || !fs::is_directory(fs::symlink_status(e.path() / "db", ec))) continue;
            Installed in;
            in.pack.id = id;
            std::istringstream text(read_text((e.path() / "INSTALLED").string(), 4096));
            std::string line;
            while (std::getline(text, line)) {
                const size_t sp = line.find(' ');
                if (sp == std::string::npos) continue;
                const std::string key = line.substr(0, sp), val = shown_text(line.substr(sp + 1), 120);
                if (key == "title") in.pack.title = val.substr(0, 24);
                else if (key == "description") in.pack.description = val;
                else if (key == "source") in.pack.source = val.substr(0, 32);
                else if (key == "licence") in.pack.licence = val.substr(0, 20);
                else if (key == "version") in.pack.have = val.substr(0, 48);
                else if (key == "remotes") in.pack.remotes = std::atoi(val.c_str());
                else if (key == "buttons") in.pack.buttons = std::atoi(val.c_str());
                else if (key == "disk") in.pack.disk = std::atoll(val.c_str());
                else if (key == "listed") in.listed = std::atoi(val.c_str());
            }
            if (in.pack.have.empty()) continue;   // not put there by this app
            if (in.pack.title.empty()) in.pack.title = id;
            for (const auto& piece : fs::directory_iterator(e.path() / "index", ec)) {
                const std::string name = piece.path().filename().string();
                if (piece_name_ok(name) && fs::is_regular_file(piece.symlink_status(ec))) in.pieces.push_back(name);
            }
            std::sort(in.pieces.begin(), in.pieces.end());
            found.push_back(std::move(in));
        }
        std::sort(found.begin(), found.end(), [](const Installed& a, const Installed& b) { return a.pack.id < b.pack.id; });
        return found;
    }
    static bool piece_name_ok(const std::string& name) {   // "000.txt"
        if (name.size() != 7 || name.compare(3, 4, ".txt") != 0) return false;
        return std::isdigit(static_cast<unsigned char>(name[0])) && std::isdigit(static_cast<unsigned char>(name[1])) && std::isdigit(static_cast<unsigned char>(name[2]));
    }
    // What the page lists: every installed pack, and every pack of the manifest. With mu_ held.
    void compose_packs() {
        std::vector<IrPack> all;
        for (const Installed& in : installed_) all.push_back(in.pack);
        for (const IrPackInfo& m : manifest_) {
            if (m.role != "extra") continue;
            IrPack* p = nullptr;
            for (IrPack& a : all)
                if (a.id == m.id) p = &a;
            if (!p) {
                all.emplace_back();
                p = &all.back();
                p->id = m.id;
                p->remotes = m.remotes;
                p->buttons = m.buttons;
                p->disk = m.installed;
            }
            p->title = m.title;
            p->description = m.description;
            p->source = m.source;
            p->licence = m.licence;
            p->version = m.version;
            p->download = m.files.empty() ? m.download : m.files[0].bytes;
        }
        show_packs(std::move(all));
    }
    // The folder of an installed pack's remotes ("" if it is not installed).
    std::string pack_db(const std::string& id) {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        for (const Installed& in : installed_)
            if (in.pack.id == id) return data_ + "/packs/" + id + "/db";
        return "";
    }
    std::vector<IrDbEntry> pack_entries() {   // the installed packs as the browser's first folder shows them
        std::lock_guard<std::recursive_mutex> lk(mu_);
        std::vector<IrDbEntry> v;
        for (const Installed& in : installed_) v.push_back({"@" + in.pack.id, true, in.pack.title});
        return v;
    }
    // Ends an install: nothing half-made stays behind.
    void install_done(const std::string& said) {
        std::error_code ec;
        fs::remove(data_ + "/tmp-pack.tar.gz", ec);
        fs::remove_all(data_ + "/tmp-pack-new", ec);
        fs::remove(data_ + "/packs", ec);   // (if it was made for this and is still empty)
        Change lk(*this);
        st_.pack_job = IrPackJob::None;
        st_.pack_job_id.clear();
        st_.pack_bytes = st_.pack_total = 0;
        note(dl_cancel_ ? "Stopped. Nothing was changed" : said);
    }
    // One pack: downloaded, checked against the manifest's sha256, unpacked into a fresh folder,
    // looked over, and only then put in the place of the one that was there.
    void install_pack(const IrPackInfo& info) {
        const std::string dl = data_ + "/tmp-pack.tar.gz", fresh = data_ + "/tmp-pack-new", target = data_ + "/packs/" + info.id, old = data_ + "/tmp-pack-old";
        auto phase = [this](IrPackJob j) {
            Change lk(*this);
            st_.pack_job = j;
        };
        std::error_code ec;
        fs::create_directories(data_ + "/packs", ec);
        fs::remove(dl, ec);
        fs::remove_all(fresh, ec);
        if (ec || !fs::is_directory(data_ + "/packs", ec)) return install_done("Couldn't write to the data folder");
        if (!ir_pack_id_ok(info.id) || info.files.empty() || !ir_pack_path_ok(info.files[0].path)) return install_done("That pack is not in the list any more");
        const IrPackFile& file = info.files[0];

        // 1. one request, no bigger than the manifest says
        const int code = fetch(packs_base() + url_path(file.path), dl, file.bytes, 1800, &dl_child_);
        if (dl_cancel_) return install_done("");
        if (code != 200) return install_done(pack_http_error(code));

        // 2. is it what the manifest lists?
        phase(IrPackJob::Checking);
        std::string hex;
        long long size = 0;
        if (!sha256_file(dl, hex, size, &dl_cancel_)) return install_done(dl_cancel_ ? "" : "Couldn't read what came");
        if (size != file.bytes || hex != file.sha256) {
            std::fprintf(stderr, "[optic] ir: pack %s: %lld bytes, sha256 %s; the manifest says %lld, %s\n", info.id.c_str(), size, hex.c_str(), file.bytes, file.sha256.c_str());
            return install_done("Damaged on the way (checksum): not installed");
        }

        // 3. the remotes, the lookup lists and nothing else, into a fresh folder (tar itself
        //    refuses absolute and ".." paths)
        phase(IrPackJob::Unpacking);
        fs::create_directories(fresh, ec);
        std::string out;
        const int rc = run_cmd({"tar", "-xzf", dl, "-C", fresh, "--strip-components=1", "--no-same-owner", "--no-same-permissions", "--wildcards",
                                "*/db/*.ir", "*/index/*.txt", "*/LICENSE", "*/ATTRIBUTION.md"}, out, &dl_child_);
        fs::remove(dl, ec);
        if (dl_cancel_) return install_done("");
        if (rc != 0) return install_done(rc == 127 || rc < 0 ? "tar is not installed" : "Couldn't unpack what came");
        for (auto it = fs::recursive_directory_iterator(fresh, fs::directory_options::none, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            const fs::file_status fst = it->symlink_status(ec);
            if (fs::is_directory(fst)) continue;
            const std::string name = it->path().filename().string();
            const bool ir = name.size() > 3 && name.compare(name.size() - 3, 3, ".ir") == 0;
            // the source's licence and where the pack is from stay with it (beside db/, nowhere else)
            const bool paper = (name == "LICENSE" || name == "ATTRIBUTION.md") && it.depth() == 0 && fs::file_size(it->path(), ec) <= (1u << 20);
            if (!fs::is_regular_file(fst) || !(ir || piece_name_ok(name) || paper)) fs::remove(it->path(), ec);   // a link, say
        }
        const std::vector<std::string> files = local_ir_files(fresh + "/db");
        if (files.empty()) return install_done("No remotes in what came");
        long long disk = 0;
        for (const std::string& f : files) {
            const auto sz = fs::file_size(fresh + "/db/" + f, ec);
            if (!ec) disk += static_cast<long long>(sz);
        }
        for (const char* paper : {"LICENSE", "ATTRIBUTION.md"}) {
            const auto sz = fs::file_size(fresh + "/" + paper, ec);
            if (!ec) disk += static_cast<long long>(sz);
        }
        ec.clear();
        std::vector<std::string> pieces;
        for (const auto& e : fs::directory_iterator(fresh + "/index", ec))
            if (piece_name_ok(e.path().filename().string()) && fs::is_regular_file(e.symlink_status(ec))) pieces.push_back(e.path().filename().string());
        std::sort(pieces.begin(), pieces.end());
        int listed = 0;
        for (const std::string& piece : pieces) {   // every list reads, and names only remotes that came
            if (dl_cancel_) return install_done("");
            const std::string text = read_text(fresh + "/index/" + piece, 16u << 20);
            IrIndex ix;
            bool good = ir_index_parse(text, ix);
            for (size_t i = 0; good && i < ix.files.size(); ++i) good = std::binary_search(files.begin(), files.end(), ix.files[i].path);
            if (!good) return install_done("Its lookup list is damaged: not installed");
            listed += static_cast<int>(ix.files.size());
            disk += static_cast<long long>(text.size());
        }
        {
            std::ofstream f(fresh + "/INSTALLED", std::ios::trunc);
            f << "title " << info.title << "\ndescription " << info.description << "\nsource " << info.source << "\nlicence " << info.licence << "\nversion " << info.version
              << "\nremotes " << files.size() << "\nbuttons " << info.buttons << "\ndisk " << disk << "\nlisted " << listed << "\n";
            f.flush();
            if (!f.good()) return install_done("Couldn't write to the data folder");
        }
        if (dl_cancel_) return install_done("");

        // 4. into place
        fs::remove_all(old, ec);
        {
            std::lock_guard<std::mutex> pl(packs_mu_);
            ec.clear();
            if (fs::exists(target, ec)) fs::rename(target, old, ec);
            if (!ec) fs::rename(fresh, target, ec);
            if (ec) {
                std::error_code e2;
                if (!fs::exists(target, e2) && fs::exists(old, e2)) fs::rename(old, target, e2);   // the one there was stays
            }
        }
        if (ec) return install_done("Couldn't write to the data folder");
        fs::remove_all(old, ec);
        std::vector<Installed> here = scan_installed();
        {
            Change lk(*this);
            installed_ = std::move(here);
            compose_packs();
        }
        dl_cancel_ = false;
        install_done(info.title + ": " + std::to_string(files.size()) + " remotes installed");
    }

    static std::string http_error(int code) {
        if (code == 403 || code == 429) return "GitHub's hourly limit is used up, try later";
        if (code == 404) return "That is not in the database any more";
        if (code == -1) return "curl is not installed";
        if (code == 0) return "Can't reach GitHub";
        return "GitHub answered " + std::to_string(code);
    }
    std::string cache_file(const std::string& path) const {
        std::string n;
        for (char ch : path) n += std::isalnum(static_cast<unsigned char>(ch)) ? ch : '_';
        if (n.size() > 80) n.resize(80);
        char h[24];
        std::snprintf(h, sizeof h, "-%08zx", std::hash<std::string>{}(path) & 0xFFFFFFFF);
        return cache_ + "/list_" + n + h + ".json";
    }
    // ---- the database on this device ----
    // Is there one? OPTIC_IRDB_DIR names a folder to use as it is (a clone, on a PC); otherwise
    // it is what "Download all remotes" left in the data folder.
    void local_probe() {
        std::error_code ec;
        if (const char* e = std::getenv("OPTIC_IRDB_DIR"); e && *e && fs::is_directory(e, ec)) {
            local_root_ = e;
            st_.db_count = static_cast<int>(local_ir_files(local_root_).size());
        } else if (fs::is_directory(data_ + "/db", ec)) {
            int n = 0;
            std::istringstream in(read_text(data_ + "/db/.version", 4096));
            std::string key;
            while (in >> key)
                if (key == "files") in >> n;
            if (n <= 0) n = static_cast<int>(local_ir_files(data_ + "/db").size());
            if (n > 0) {
                local_root_ = data_ + "/db";
                st_.db_count = n;
            }
        }
        st_.db_local = !local_root_.empty();
    }
    std::string local_root() {
        std::lock_guard<std::recursive_mutex> lk(mu_);
        return local_root_;
    }
    // `path`: the folder as the page names it; `rel`: the same under `root` (a pack's folders
    // are named "@<pack>/..." and lie under that pack's own root).
    void list_local(const std::string& root, const std::string& path, const std::string& rel, bool in_pack) {
        std::vector<IrDbEntry> items;
        std::string error;
        if (root.empty() || !db_folder_ok(rel)) {
            error = "That is not in the database any more";
        } else {
            std::lock_guard<std::mutex> fl(in_pack ? packs_mu_ : fs_mu_);
            std::error_code ec;
            fs::directory_iterator it(rel.empty() ? root : root + "/" + rel, ec);
            if (ec) error = "That is not in the database any more";
            for (; !ec && it != fs::directory_iterator(); it.increment(ec)) {
                const std::string name = it->path().filename().string();
                if (!ir_db_name_ok(name) || name[0] == '@') continue;
                const fs::file_status st = it->symlink_status(ec);
                const bool folder = fs::is_directory(st);
                if (!folder && !(fs::is_regular_file(st) && name.size() > 3 && name.compare(name.size() - 3, 3, ".ir") == 0)) continue;
                items.push_back({name, folder, ""});
            }
            std::sort(items.begin(), items.end(), [](const IrDbEntry& a, const IrDbEntry& b) { return a.name < b.name; });
        }
        if (path.empty() && !in_pack)   // the installed packs, after the main database's kinds
            for (IrDbEntry& e : pack_entries()) items.push_back(std::move(e));
        if (error.empty() && items.empty()) error = "Nothing in this folder";
        Change lk(*this);
        if (st_.db_path != path) return;   // the page has moved on
        st_.db = std::move(items);
        st_.db_error = error;
        st_.db_busy = false;
    }
    // Ends "Download all remotes": nothing half-made stays behind.
    void download_done(const std::string& said) {
        std::error_code ec;
        fs::remove(data_ + "/tmp-download.tar.gz", ec);
        fs::remove_all(data_ + "/tmp-new", ec);
        fs::remove(data_ + "/tmp-index.txt", ec);
        Change lk(*this);
        st_.db_job = IrDbJob::None;
        st_.db_bytes = 0;
        note(dl_cancel_ ? "Stopped. Nothing was changed" : said);
    }
    // The lookup list of the .ir files `files` under `root`, written to `to`.
    bool write_index(const std::string& root, const std::vector<std::string>& files, const std::string& date, const std::string& to,
                     const std::atomic<bool>* cancel = nullptr) {
        IrIndexMaker maker;
        for (const std::string& f : files) {
            if (cancel && *cancel) return false;
            maker.add(f, read_text(root + "/" + f));
        }
        const IrIndex ix = maker.finish("downloaded", date);
        std::ofstream f(to, std::ios::binary | std::ios::trunc);
        f << ir_index_write(ix);
        f.flush();
        return f.good();
    }
    // The list beside the database on this device, made again from that database (it was of an
    // older kind). A second's work on a PC, more on the device.
    void reindex() {
        const std::string root = local_root(), tmp = data_ + "/tmp-reindex.txt";
        std::string date = "unknown";
        {
            Change lk(*this);
            if (root.empty() || st_.db_job != IrDbJob::None) { reindexing_ = false; return; }
            if (index_) date = index_->date;
        }
        std::error_code ec;
        bool ok = false;
        {
            std::lock_guard<std::mutex> fl(fs_mu_);
            const std::vector<std::string> files = local_ir_files(root);
            ok = !files.empty() && write_index(root, files, date, tmp, &quit_) && !quit_;
            if (ok) fs::rename(tmp, data_ + "/index.txt", ec);
            fs::remove(tmp, ec);
        }
        Change lk(*this);
        if (ok) {   // read afresh the next time it is asked for
            index_.reset();
            index_tried_ = false;
            reindexing_ = false;
        }               // (not ok: the old list stays, and this is not tried again before the app restarts)
    }
    void download_all() {
        const std::string dl = data_ + "/tmp-download.tar.gz", fresh = data_ + "/tmp-new", index_tmp = data_ + "/tmp-index.txt";
        auto phase = [this](IrDbJob j) {
            Change lk(*this);
            st_.db_job = j;
        };
        std::error_code ec;
        fs::create_directories(data_, ec);
        fs::remove(dl, ec);
        fs::remove_all(fresh, ec);
        if (ec || !fs::is_directory(data_, ec)) return download_done("Couldn't write to the data folder");

        // 1. one request. First the trimmed copy in Optic's repository (the .ir files alone,
        //    about 1.2 MB, checked against the manifest's sha256); if that can't be had or is not
        //    what the manifest lists, GitHub's archive of the whole of Flipper-IRDB (about 18 MB).
        //    OPTIC_IRDB_URL: one other place to get it from and no other, for trying this out.
        struct Source {
            std::string url, sha256;
            long long bytes;
        };
        std::vector<Source> sources;
        if (const char* env = std::getenv("OPTIC_IRDB_URL"); env && *env) {
            sources.push_back({env, "", 0});
        } else {
            std::vector<IrPackInfo> listed;
            std::string warn;
            if (manifest_load(false, &dl_child_, listed, warn))
                for (const IrPackInfo& p : listed)
                    if (p.role == "base" && !p.files.empty() && sources.empty()) sources.push_back({packs_base() + url_path(p.files[0].path), p.files[0].sha256, p.files[0].bytes});
            if (dl_cancel_) return download_done("");
            const char* other = std::getenv("OPTIC_IRDB_FALLBACK_URL");   // (for the tests: instead of GitHub's archive)
            sources.push_back({other && *other ? other : kDbArchive, "", 0});
        }
        std::string out;
        int code = 0;
        bool got = false;
        for (size_t i = 0; i < sources.size() && !got; ++i) {
            const Source& src = sources[i];
            {
                Change lk(*this);
                st_.db_bytes = 0;
                st_.db_total = src.bytes ? src.bytes : i + 1 == sources.size() && sources.size() > 1 ? kDbArchiveBytes : 0;
            }
            fs::remove(dl, ec);
            code = fetch(src.url, dl, src.bytes ? src.bytes : 200000000, 1800, &dl_child_);
            if (dl_cancel_) return download_done("");
            got = code == 200;
            if (got && !src.sha256.empty()) {
                std::string hex;
                long long size = 0;
                got = sha256_file(dl, hex, size, &dl_cancel_) && size == src.bytes && hex == src.sha256;
                if (dl_cancel_) return download_done("");
                if (!got) {
                    code = -2;
                    std::fprintf(stderr, "[optic] ir: %s is not what the manifest lists (%lld bytes, sha256 %s)\n", src.url.c_str(), size, hex.c_str());
                }
            }
            if (!got && i + 1 < sources.size()) std::fprintf(stderr, "[optic] ir: %s: %d; trying the next place\n", src.url.c_str(), code);
        }
        if (!got) return download_done(code == -2 ? "Damaged on the way (checksum): nothing was changed" : http_error(code));

        // 2. only the .ir files, into a fresh folder (tar itself refuses absolute and ".." paths)
        phase(IrDbJob::Unpacking);
        fs::create_directories(fresh, ec);
        out.clear();
        const int rc = run_cmd({"tar", "-xzf", dl, "-C", fresh, "--strip-components=1", "--no-same-owner", "--wildcards",
                                "--exclude=*/_Converted_/*", "*.ir"}, out, &dl_child_);
        fs::remove(dl, ec);
        if (dl_cancel_) return download_done("");
        if (rc != 0) return download_done(rc == 127 || rc < 0 ? "tar is not installed" : "Couldn't unpack what came");
        // anything that is not a folder or a .ir file (a link, say) goes; what local_ir_files
        // gives is all that is ever read
        for (auto it = fs::recursive_directory_iterator(fresh, fs::directory_options::none, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            const fs::file_status fst = it->symlink_status(ec);
            if (fs::is_directory(fst)) continue;
            const std::string name = it->path().filename().string();
            if (!fs::is_regular_file(fst) || name.size() < 4 || name.compare(name.size() - 3, 3, ".ir") != 0) fs::remove(it->path(), ec);
        }
        const std::vector<std::string> files = local_ir_files(fresh);
        if (files.empty()) return download_done("No remotes in what came");

        // 3. the lookup list for exactly these files
        phase(IrDbJob::Indexing);
        char day[16] = "unknown";
        const time_t now = time(nullptr);
        struct tm tmv {};
        if (localtime_r(&now, &tmv)) std::strftime(day, sizeof day, "%Y-%m-%d", &tmv);
        if (!write_index(fresh, files, day, index_tmp, &dl_cancel_)) return download_done(dl_cancel_ ? "" : "Couldn't write to the data folder");
        {
            std::ofstream f(fresh + "/.version", std::ios::trunc);
            f << "files " << files.size() << "\ndate " << day << "\n";
            if (!f.good()) return download_done("Couldn't write to the data folder");
        }
        if (dl_cancel_) return download_done("");

        // 4. into place
        {
            std::lock_guard<std::mutex> fl(fs_mu_);
            const std::string db = data_ + "/db", old = data_ + "/tmp-old";
            fs::remove_all(old, ec);
            ec.clear();
            if (fs::exists(db, ec)) fs::rename(db, old, ec);
            if (!ec) fs::rename(fresh, db, ec);
            if (ec) {
                std::error_code e2;
                if (!fs::exists(db, e2) && fs::exists(old, e2)) fs::rename(old, db, e2);   // the copy there was stays
                return download_done("Couldn't write to the data folder");
            }
            fs::rename(index_tmp, data_ + "/index.txt", ec);
            fs::remove_all(old, ec);
        }
        {
            Change lk(*this);
            if (local_root_.empty() || local_root_ == data_ + "/db") {   // (not when OPTIC_IRDB_DIR names another)
                local_root_ = data_ + "/db";
                st_.db_count = static_cast<int>(files.size());
            }
            st_.db_local = true;
            index_.reset();
            index_tried_ = false;
        }
        dl_cancel_ = false;
        download_done(std::to_string(files.size()) + " remotes are on this device now");
    }

    void list_folder(const std::string& path) {
        std::string pack, rest;
        if (ir_pack_split(path, pack, rest)) return list_local(pack_db(pack), path, rest, true);
        if (!path.empty() && path[0] == '@') return list_local("", path, path, true);   // (no pack's name: refused)
        if (const std::string root = local_root(); !root.empty()) return list_local(root, path, path, false);
        const std::string file = cache_file(path), tmp = file + ".tmp";
        std::error_code ec;
        bool have = fs::exists(file, ec);
        long age = kDbCacheSeconds;
        struct stat sb {};
        if (have && stat(file.c_str(), &sb) == 0) age = static_cast<long>(time(nullptr) - sb.st_mtime);
        std::string error, warn;
        if (!have || age < 0 || age >= kDbCacheSeconds) {
            const int code = http_get(kDbApi + url_path(path), tmp, true);
            if (code == 200) {
                fs::rename(tmp, file, ec);
                have = !ec;
            } else {
                fs::remove(tmp, ec);
                if (have) warn = code == 403 || code == 429 ? "Hourly limit used up: an older list" : "Can't reach GitHub: an older list";
                else error = http_error(code);
            }
        }
        std::vector<IrDbEntry> items;
        if (error.empty()) {
            const J j = json_parse(read_text(file));
            if (j.t != J::Arr) {
                error = "GitHub's answer made no sense";
                fs::remove(file, ec);
            }
            for (const J& e : j.a) {
                const std::string& name = e["name"].s;
                const bool folder = e["type"].s == "dir";
                if (name.empty() || name[0] == '.' || name[0] == '@' || name.find('/') != std::string::npos) continue;
                if (!folder && (name.size() < 4 || name.compare(name.size() - 3, 3, ".ir") != 0)) continue;
                items.push_back({name, folder, ""});
            }
        }
        if (path.empty()) {   // the installed packs show even when GitHub can't be asked
            std::vector<IrDbEntry> packs = pack_entries();
            if (!packs.empty() && !error.empty()) {
                warn = error + ": only the packs";
                error.clear();
                items.clear();
            }
            for (IrDbEntry& e : packs) items.push_back(std::move(e));
        }
        if (error.empty() && items.empty()) error = "Nothing in this folder";
        Change lk(*this);
        if (st_.db_path != path) return;   // the page has moved on
        st_.db = std::move(items);
        st_.db_error = error;
        st_.db_busy = false;
        if (!warn.empty()) note(warn);
    }
    void fetch_file(const std::string& path) {
        std::vector<IrSignal> buttons;
        std::string error;
        std::string pack, rest;
        const bool in_pack = !path.empty() && path[0] == '@';
        if (in_pack) ir_pack_split(path, pack, rest);
        const std::string root = in_pack ? (pack.empty() ? std::string() : pack_db(pack)) : local_root(), rel = in_pack ? rest : path;
        if (in_pack || !root.empty()) {   // on this device: no network
            const size_t sl = rel.rfind('/');
            std::lock_guard<std::mutex> fl(in_pack ? packs_mu_ : fs_mu_);
            std::error_code ec;
            const std::string file = root + "/" + rel;
            if (root.empty() || rel.empty() || !db_folder_ok(sl == std::string::npos ? "" : rel.substr(0, sl)) || !ir_db_name_ok(rel.substr(sl == std::string::npos ? 0 : sl + 1)) ||
                !fs::is_regular_file(fs::symlink_status(file, ec))) error = "That is not in the database any more";
            else if (!ir_file_parse(read_text(file), buttons) || buttons.empty()) error = "No buttons in that file";
        } else {
            const std::string tmp = cache_ + "/download.tmp";
            const int code = http_get(kDbRaw + url_path(path), tmp, false);
            if (code != 200) error = http_error(code);
            else if (!ir_file_parse(read_text(tmp), buttons) || buttons.empty()) error = "No buttons in that file";
            std::error_code ec;
            fs::remove(tmp, ec);
        }
        Change lk(*this);
        st_.db_busy = false;
        if (!error.empty()) {
            note(error);
            return;
        }
        keep_download(path.substr(path.rfind('/') + 1), buttons);
    }

    std::string dir_, cache_;
    std::string data_;                    // .../optic-suite/irdb: db/ (the database), index.txt (its lookup list)
    std::vector<std::string> roots_;      // where the app's assets may be
    std::string local_root_;              // the database on this device ("" none); with mu_
    std::shared_ptr<IrIndex> index_;      // with mu_ (a search on the worker keeps the one it began with)
    std::atomic<int> find_gen_{0};        // the number of the search that counts
    bool index_tried_{false};
    bool reindexing_{false};              // with mu_: a list of an older kind is being made again
    std::thread reindex_thread_;
    std::atomic<bool> quit_{false};
    std::mutex fs_mu_;                    // reading the local database / putting a new one in place
    std::mutex packs_mu_;                 // the same for the packs' folders (never held while mu_ is asked for)
    std::vector<Installed> installed_;    // with mu_: the packs on this device
    std::vector<IrPackInfo> manifest_;    // with mu_: the packs the manifest lists (empty until it was read)
    std::thread dl_thread_;
    std::atomic<bool> dl_cancel_{false};
    std::atomic<pid_t> dl_child_{0};
    uint32_t tx_feat_{0}, rx_feat_{0};
    bool toggle_{false};   // RC5 / RC6: flips with every press
    std::thread worker_;
    std::mutex qmu_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> q_;
    bool stop_{false};
    std::atomic<int> rec_gen_{0};
    std::atomic<int> fire_gen_{0};   // everything off / on: a newer number stops the one running
    std::atomic<pid_t> child_{0};
};

}  // namespace

std::unique_ptr<Ir> make_ir(const std::vector<std::string>& asset_roots) {
    // OPTIC_IR_DEMO=1: the demo, always. OPTIC_IR_DEMO=0: the real thing, even on a PC without infrared.
    const char* d = std::getenv("OPTIC_IR_DEMO");
    if (d && *d == '1') return std::make_unique<DemoIr>();
#if defined(USE_DESKTOP) && USE_DESKTOP
    if (!(d && *d == '0') && lirc_names().empty()) return std::make_unique<DemoIr>();   // a PC without infrared
#endif
    return std::make_unique<LinuxIr>(asset_roots);
}

}  // namespace velvet

#else

namespace velvet {
std::unique_ptr<Ir> make_ir(const std::vector<std::string>&) { return std::make_unique<DemoIr>(); }
}  // namespace velvet

#endif

#ifdef OPTIC_IR_SELFTEST_MAIN
#if defined(__linux__) && !defined(__EMSCRIPTEN__)
namespace velvet {
namespace {
// ir_selftest --offline <archive.tar.gz> <clone> [index.txt]
// "Download all remotes for offline use" with the real backend, the archive taken from a file
// instead of GitHub (it must be laid out like GitHub's: one top folder), HOME a fresh folder:
// then every folder listed and every file fetched is compared with the clone.
int ir_offline_test(const std::string& archive, const std::string& clone, const std::string& shipped) {
    int pass = 0, fail = 0;
    auto check = [&](bool ok, const std::string& what) {
        std::printf("  %s  %s\n", ok ? "ok  " : "FAIL", what.c_str());
        ok ? ++pass : ++fail;
    };
    char home[] = "/tmp/ir-offline-XXXXXX";
    if (!mkdtemp(home)) return 1;
    setenv("HOME", home, 1);
    setenv("OPTIC_IRDB_URL", ("file://" + archive).c_str(), 1);
    unsetenv("OPTIC_IRDB_DIR");
    unsetenv("OPTIC_IRDB_INDEX");
    const std::string data = std::string(home) + "/.local/share/optic-suite/irdb";
    auto ms_since = [](Clock::time_point t0) { return std::chrono::duration<double, std::milli>(Clock::now() - t0).count(); };
    auto nap = [] { std::this_thread::sleep_for(std::chrono::milliseconds(2)); };
    auto left_in = [&] {
        std::string r;
        std::error_code ec;
        for (const auto& e : fs::directory_iterator(data, ec)) r += (r.empty() ? "" : " ") + e.path().filename().string();
        return r;
    };
    char what[400];
    std::printf("[ir offline test] HOME=%s\n", home);
    {
        LinuxIr ir({});
        check(!ir.state().db_local, "at first there is no database on this device");

        // stopped half way: nothing stays
        ir.db_download();
        ir.db_download_cancel();
        while (ir.state().db_job != IrDbJob::None) nap();
        check(!ir.state().db_local && left_in().empty() && ir.state().note == "Stopped. Nothing was changed", "stopped at once: nothing was left behind (" + left_in() + ")");
        ir.db_download();
        while (ir.state().db_job != IrDbJob::Unpacking && ir.state().db_job != IrDbJob::None) nap();
        ir.db_download_cancel();
        while (ir.state().db_job != IrDbJob::None) nap();
        check(!ir.state().db_local && left_in().empty(), "stopped while unpacking: nothing was left behind (" + left_in() + ")");

        // the whole thing
        auto t0 = Clock::now();
        double t_get = 0, t_unpack = 0;
        ir.db_download();
        for (IrState s = ir.state(); s.db_job != IrDbJob::None; s = ir.state()) {
            if (s.db_job == IrDbJob::Downloading) t_get = ms_since(t0);
            if (s.db_job == IrDbJob::Unpacking) t_unpack = ms_since(t0);
            nap();
        }
        const double t_all = ms_since(t0);
        const std::vector<std::string> want = local_ir_files(clone);
        IrState s = ir.state();
        std::snprintf(what, sizeof what, "downloaded: %d remotes here, %zu in the clone (copy %.0f ms, unpack %.0f ms, lookup list %.0f ms)", s.db_count,
                      want.size(), t_get, t_unpack - t_get, t_all - t_unpack);
        check(s.db_local && s.db_count == static_cast<int>(want.size()) && !want.empty(), what);
        check(left_in() == "db index.txt" || left_in() == "index.txt db", "the data folder holds the database and its list, nothing else (" + left_in() + ")");
        check(local_ir_files(data + "/db") == want, "the same .ir paths as the clone");

        // every folder: listed here == the clone's folder
        std::vector<std::string> folders{""};
        size_t listed = 0, differ = 0;
        std::string first;
        for (size_t i = 0; i < folders.size(); ++i) {
            const std::string path = folders[i];
            ir.db_list(path);
            while ((s = ir.state()).db_busy) nap();
            std::vector<std::pair<std::string, bool>> got, real;
            for (const IrDbEntry& e : s.db) got.emplace_back(e.name, e.folder);
            std::error_code ec;
            for (const auto& e : fs::directory_iterator(path.empty() ? clone : clone + "/" + path, ec)) {
                const std::string name = e.path().filename().string();
                if (!ir_db_name_ok(name)) continue;
                bool has_ir = false;   // a folder the database has remotes in, or a .ir file
                if (e.is_directory(ec)) {
                    for (const std::string& w : want) has_ir = has_ir || w.compare(0, (path.empty() ? name : path + "/" + name).size() + 1, (path.empty() ? name : path + "/" + name) + "/") == 0;
                    if (has_ir) real.emplace_back(name, true);
                } else if (name.size() > 3 && name.compare(name.size() - 3, 3, ".ir") == 0) {
                    real.emplace_back(name, false);
                }
            }
            std::sort(real.begin(), real.end());
            ++listed;
            if (got != real && !differ++) first = path;
            for (const auto& g : got)
                if (g.second) folders.push_back(path.empty() ? g.first : path + "/" + g.first);
        }
        std::snprintf(what, sizeof what, "%zu folders listed from this device: each is the clone's folder%s%s", listed, differ ? "; first that differs: " : "", first.c_str());
        check(differ == 0 && listed > 100, what);

        // every file: fetched here == parsed from the clone
        size_t fetched = 0, wrong = 0, refused = 0;
        t0 = Clock::now();
        for (const std::string& f : want) {
            std::vector<IrSignal> real;
            const bool good = ir_file_parse(read_text(clone + "/" + f), real) && !real.empty();
            const uint32_t before = ir.state().saved_id;
            ir.db_fetch(f);
            while ((s = ir.state()).db_busy) nap();
            if (!good) {   // not a Flipper file, or no buttons: refused, as a download from GitHub is
                ++refused;
                if (!(s.saved_id == before && s.note == "No buttons in that file") && !wrong++) first = f + " (should be refused)";
                continue;
            }
            bool ok = s.saved_id == before + 1 && s.buttons.size() == real.size();
            for (size_t i = 0; ok && i < real.size(); ++i) {
                const IrSignal &a = s.buttons[i], &b = real[i];
                ok = a.name == b.name && a.raw == b.raw && a.protocol == b.protocol && a.address == b.address && a.command == b.command &&
                     a.data == b.data && a.frequency == b.frequency;
            }
            ++fetched;
            if (!ok && !wrong++) first = f + " (" + s.note + ", " + std::to_string(s.buttons.size()) + " of " + std::to_string(real.size()) + " buttons)";
            ir.delete_remote(s.open);
        }
        std::snprintf(what, sizeof what, "%zu files fetched from this device (%.0f ms): each has the clone's buttons; %zu that are no Flipper files are refused%s%s", fetched, ms_since(t0), refused, wrong ? "; first wrong: " : "", first.c_str());
        check(wrong == 0 && fetched + refused == want.size() && fetched > 1900, what);
        ir.db_fetch("TVs/../../../etc/passwd");
        while ((s = ir.state()).db_busy) nap();
        check(s.note == "That is not in the database any more", "a path that climbs out is refused");

        // the lookup list made here == the one made by tools/make-ir-index.py (but for commit and date)
        auto body = [](const std::string& t) {
            const size_t at = t.find("\ncount ");
            return at == std::string::npos ? std::string() : t.substr(at);
        };
        const std::string made = read_text(data + "/index.txt");
        if (!shipped.empty()) check(!made.empty() && body(made) == body(read_text(shipped)), "the lookup list made on the device is the shipped one, byte for byte after the date line");
        ir.find_start();
        check(ir.state().find_error.empty() && ir.state().find_listed > 1000, "find my remote reads the list made here: " + std::to_string(ir.state().find_listed) + " remotes");
    }
    {   // a list left by an app that knew no raw recordings: made again when it is first asked for
        auto body = [](const std::string& t) {
            const size_t at = t.find("\ncount ");
            return at == std::string::npos ? std::string() : t.substr(at);
        };
        {
            std::ofstream f(data + "/index.txt", std::ios::binary | std::ios::trunc);
            f << "OPTIC-IRDB-INDEX 1\ncommit downloaded\ndate 2026-01-01\ncount 0 0 0 0\nN 0\nF 0\n";
        }
        LinuxIr old({});
        old.find_start();
        const bool served = old.state().find_error.empty() && old.state().find_listed == 0;
        const auto t0 = Clock::now();
        int listed = 0;
        while (listed < 1000 && ms_since(t0) < 60000) {
            nap();
            old.find_start();
            listed = old.state().find_listed;
        }
        const double took = ms_since(t0);
        const std::string made = read_text(data + "/index.txt");
        std::snprintf(what, sizeof what, "a list of the older kind beside the database serves at first and is made again on its own (%.0f ms): %d remotes, version 2, the old date kept%s",
                      took, listed, shipped.empty() ? "" : ", the shipped list's bytes after it");
        check(served && listed > 1900 && made.compare(0, 50, "OPTIC-IRDB-INDEX 2\ncommit downloaded\ndate 2026-01-01\n", 50) == 0 && (shipped.empty() || body(made) == body(read_text(shipped))), what);
        std::error_code ec2;
        check(!fs::exists(data + "/tmp-reindex.txt", ec2), "nothing half-made is left of that");
    }
    {
        LinuxIr again({});   // the next start of the app
        IrState s = again.state();
        check(s.db_local && s.db_count > 1900, "after a restart it is still there: " + std::to_string(s.db_count) + " remotes");
        again.db_remove();
        while ((s = again.state()).db_local) nap();
        check(left_in().empty() && s.note == "Removed the offline remotes", "removed: the data folder is empty again (" + left_in() + ")");
        again.find_start();
        check(again.state().find_error == "The lookup list is missing", "without any list: \"" + again.state().find_error + "\"");
    }
    const std::string tail = "/ir/irdb-index.txt";
    if (shipped.size() > tail.size() && shipped.compare(shipped.size() - tail.size(), tail.size(), tail) == 0) {
        LinuxIr packaged({"/nonexistent", shipped.substr(0, shipped.size() - tail.size())});   // the app's asset folders
        packaged.find_start();
        const IrState s = packaged.state();
        check(s.find_error.empty() && s.find_listed > 1000 && !s.db_local, "with only the shipped list: " + std::to_string(s.find_listed) + " remotes to look up, the database online");
    }
    std::error_code ec;
    fs::remove_all(home, ec);
    std::printf("[ir offline test] %d passed, %d failed\n", pass, fail);
    return fail;
}
}  // namespace
}  // namespace velvet
#endif

#if defined(__linux__) && !defined(__EMSCRIPTEN__)
namespace velvet {
namespace {
// ir_selftest --closest <clone>
// Measures "find my remote" by likeness on a database, with the app's own reader and ranking:
// of every file with raw recordings, 1, 2 and 3 are taken out in turn and looked up among all
// that are left. tools/eval-ir-closest.py does the same in Python and prints the same lines.
int ir_closest_eval(const std::string& clone) {
    const std::vector<std::string> files = local_ir_files(clone);
    IrIndexMaker maker;
    for (const std::string& f : files) maker.add(f, read_text(clone + "/" + f));
    const IrIndex ix = maker.finish("eval", "eval");
    std::vector<std::pair<size_t, size_t>> ranges;   // the recordings of each file
    for (size_t at = 0; at < ix.raws.size();) {
        size_t end = at;
        while (end < ix.raws.size() && ix.raws[end].file == ix.raws[at].file) ++end;
        ranges.emplace_back(at, end);
        at = end;
    }
    int kinds[128] = {};
    for (const IrIndex::Raw& r : ix.raws) ++kinds[static_cast<unsigned char>(r.read.kind)];
    std::printf("%zu .ir files, %zu with raw recordings; %zu raw recordings (those that read the same within a file once); kinds {'B': %d, 'D': %d, 'M': %d, 'T': %d, 'W': %d}\n",
                files.size(), ranges.size(), ix.raws.size(), kinds['B'], kinds['D'], kinds['M'], kinds['T'], kinds['W']);
    auto folder = [](const std::string& p) { return p.substr(0, p.rfind('/') == std::string::npos ? 0 : p.rfind('/')); };
    std::vector<char> skip(ix.raws.size(), 0);
    for (int k = 1; k <= 3; ++k) {
        for (int acs = 0; acs < 2; ++acs) {
            long n = 0, none = 0, top1 = 0, top5 = 0, tie_ok = 0, single = 0, fold1 = 0, fold5 = 0, findable = 0, exact = 0;
            long like_n[4] = {}, like_folder[4] = {};
            std::vector<int> ties;
            double ms = 0;
            for (const auto& range : ranges) {
                const std::string& rel = ix.files[ix.raws[range.first].file].path;
                const size_t count = range.second - range.first;
                if ((acs && rel.compare(0, 4, "ACs/") != 0) || count < static_cast<size_t>(k)) continue;
                for (size_t i = 0; i < count; ++i) {
                    std::vector<IrRawRead> presses;
                    std::vector<size_t> hidden;
                    for (int j = 0; j < k; ++j) hidden.push_back(range.first + (i + static_cast<size_t>(j)) % count);
                    for (size_t h : hidden) { presses.push_back(ix.raws[h].read); skip[h] = 1; }
                    ++n;
                    findable += count > static_cast<size_t>(k) ? 1 : 0;
                    int all = 0;
                    const auto t0 = Clock::now();
                    const std::vector<IrMatch> m = raw_match(ix, presses, &all, &skip);
                    ms += std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
                    for (size_t h : hidden) skip[h] = 0;
                    if (m.empty()) { ++none; continue; }
                    auto same = [&](const IrMatch& a) { return a.matched == m[0].matched && a.distance == m[0].distance && a.bits == m[0].bits; };
                    int tied = 0, at = -1;
                    bool own_tied = false, f5 = false;
                    for (size_t j = 0; j < m.size(); ++j) {
                        if (same(m[j])) { ++tied; own_tied = own_tied || m[j].path == rel; }
                        if (m[j].path == rel) at = static_cast<int>(j);
                        if (j < 5 && folder(m[j].path) == folder(rel)) f5 = true;
                    }
                    ties.push_back(tied);
                    top1 += at == 0;
                    top5 += at >= 0 && at < 5;
                    tie_ok += own_tied;
                    single += own_tied && tied <= 3;
                    fold1 += folder(m[0].path) == folder(rel);
                    fold5 += f5;
                    exact += m[0].matched == k && m[0].distance == 0 && m[0].bits == 0;
                    const int like = static_cast<int>(m[0].like);
                    ++like_n[like];
                    like_folder[like] += folder(m[0].path) == folder(rel);
                }
            }
            if (!n) continue;
            std::sort(ties.begin(), ties.end());
            auto pct = [&](long x) { return 100.0 * static_cast<double>(x) / static_cast<double>(n); };
            std::printf("%d press%s, %-3s (%5ld trials, %ld with something of the file left): own file first %5.1f%%, in the first five %5.1f%%, among the best-tied %5.1f%%"
                        " (and at most 3 tied %5.1f%%); its folder first %5.1f%%, in the first five %5.1f%%; the first file has the very presses %5.1f%%; nothing found %5.1f%%;"
                        " tied at the top: median %d, 90%% %d, max %d; %.3f ms a lookup\n",
                        k, k == 1 ? "" : "es", acs ? "ACs" : "all", n, findable, pct(top1), pct(top5), pct(tie_ok), pct(single), pct(fold1), pct(fold5), pct(exact), pct(none),
                        ties.empty() ? 0 : ties[ties.size() / 2], ties.empty() ? 0 : ties[ties.size() * 9 / 10], ties.empty() ? 0 : ties.back(), ms / static_cast<double>(n));
            std::printf("    the word on the first file, and how often that file is of the right folder:");
            for (int l = 1; l <= 3; ++l)
                std::printf(" %s %ld (%.0f%%)%s", ir_like_word(static_cast<IrLike>(l)), like_n[l], like_n[l] ? 100.0 * static_cast<double>(like_folder[l]) / static_cast<double>(like_n[l]) : 0.0, l < 3 ? "," : "\n");
        }
    }
    return 0;
}
}  // namespace
}  // namespace velvet
#endif

#if defined(__linux__) && !defined(__EMSCRIPTEN__)
namespace velvet {
namespace {
// What the page asks on every tick must cost nothing and say truthfully whether anything changed.
int ir_idle_test() {
    int pass = 0, fail = 0;
    auto check = [&](bool ok, const std::string& what) {
        std::printf("  %s  %s\n", ok ? "ok  " : "FAIL", what.c_str());
        ok ? ++pass : ++fail;
    };
    std::printf("[ir self-test] the snapshot's change counter\n");
    {
        DemoIr demo;
        const uint32_t g0 = demo.generation();
        bool still = true;
        for (int i = 0; i < 50; ++i) still = still && demo.generation() == g0;
        check(still && demo.state().gen == g0 && demo.generation() == g0, "demo: asked fifty times while nothing happens, it does not move (nor does fetching the snapshot move it)");
        demo.open("Living room TV");
        const uint32_t g1 = demo.generation();
        demo.send(0);
        const uint32_t g2 = demo.generation();
        check(g1 != g0 && g2 != g1 && demo.state().gen == g2, "demo: opening a remote and sending a button each move it");
        demo.find_start();
        demo.record_start();
        const uint32_t g3 = demo.generation();
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        const uint32_t g4 = demo.generation();   // still waiting: one change (the seconds left) at most
        std::this_thread::sleep_for(std::chrono::milliseconds(1400));
        const uint32_t g5 = demo.generation();
        check(g4 - g3 <= 1 && g5 != g4 && demo.state().rec == IrRec::Caught && demo.generation() == g5, "demo: listening moves it when the button comes, not while it waits");
        demo.record_cancel();
        const uint32_t g6 = demo.generation();
        demo.packs_refresh(false);
        IrState s = demo.state();
        const uint32_t g7 = demo.generation();
        check(g7 != g6 && s.packs.size() == 1 && s.packs[0].title == "SmartIR" && s.packs[0].have.empty() && s.packs_installed == 0 && demo.generation() == g7,
              "demo: asking for the packs moves it once; one canned pack, not installed");
        demo.pack_install("smartir");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        s = demo.state();
        const bool going = s.pack_job == IrPackJob::Downloading && s.pack_bytes > 0 && s.pack_bytes < s.pack_total;
        demo.pack_cancel();
        s = demo.state();
        check(going && s.pack_job == IrPackJob::None && s.packs_installed == 0 && s.note == "Stopped. Nothing was changed", "demo: an install shows how far it is and can be stopped");
        demo.pack_install("smartir");
        std::this_thread::sleep_for(std::chrono::milliseconds(3600));
        s = demo.state();
        const uint32_t g8 = demo.generation();
        bool quiet = true;
        for (int i = 0; i < 50; ++i) quiet = quiet && demo.generation() == g8;
        check(s.pack_job == IrPackJob::None && s.packs_installed == 1 && s.packs[0].have == s.packs[0].version && quiet, "demo: installed after a few seconds; then nothing moves");
        demo.db_list("");
        s = demo.state();
        check(!s.db.empty() && s.db.back().name == "@smartir" && s.db.back().title == "SmartIR", "demo: the pack is the last folder of the database, by its title");
        demo.db_fetch("@smartir/ACs/Hitachi/Hitachi_RAC-50HK1_1080.ir");
        s = demo.state();
        check(s.open == "Hitachi RAC-50HK1 1080" && s.buttons.size() == 136 && s.buttons[0].name == "Off" && s.buttons[1].name == "Cool 16 Auto" && s.buttons[135].name == "Dry 30 High",
              "demo: a remote of the pack opens with 136 buttons, Off first, then \"Cool 16 Auto\" ... \"Dry 30 High\"");
        demo.pack_remove("smartir");
        demo.db_list("");
        s = demo.state();
        check(s.packs_installed == 0 && s.note == "Removed SmartIR" && s.db.back().name != "@smartir", "demo: removed, and out of the database's folders");
    }
    {
        char home[] = "/tmp/ir-idle-XXXXXX";
        if (mkdtemp(home)) {
            setenv("HOME", home, 1);
            unsetenv("OPTIC_IRDB_DIR");
            LinuxIr ir({});
            const auto t0 = Clock::now();
            while (!ir.state().scanned && std::chrono::duration<double>(Clock::now() - t0).count() < 5) std::this_thread::sleep_for(std::chrono::milliseconds(5));
            const uint32_t g0 = ir.generation();
            struct rusage a {}, b {};
            getrusage(RUSAGE_SELF, &a);
            bool still = true;
            for (int i = 0; i < 20000; ++i) still = still && ir.generation() == g0;
            getrusage(RUSAGE_SELF, &b);
            const double us = (static_cast<double>(b.ru_utime.tv_sec - a.ru_utime.tv_sec) * 1e6 + static_cast<double>(b.ru_utime.tv_usec - a.ru_utime.tv_usec) +
                               static_cast<double>(b.ru_stime.tv_sec - a.ru_stime.tv_sec) * 1e6 + static_cast<double>(b.ru_stime.tv_usec - a.ru_stime.tv_usec)) / 20000;
            char what[200];
            std::snprintf(what, sizeof what, "the real backend, idle: asked 20000 times it does not move, %.2f us a time", us);
            check(still && us < 20, what);
            ir.find_start();
            check(ir.generation() != g0, "the real backend: starting a search moves it");
            std::error_code ec;
            fs::remove_all(home, ec);
        }
    }
    std::printf("[ir self-test] %d passed, %d failed\n", pass, fail);
    return fail;
}
}  // namespace
}  // namespace velvet
#endif

#if defined(__linux__) && !defined(__EMSCRIPTEN__)
namespace velvet {
namespace {
// One press as "find my remote" takes it.
IrPress press_of(const std::vector<uint32_t>& timings) {
    IrPress p;
    p.raw = ir_raw_read(timings);
    IrSignal s;
    if (ir_decode(timings, s)) {
        const std::vector<IrCode> keys = ir_lookup_keys(s);
        if (!keys.empty()) {
            p.decoded = true;
            p.code.protocol = keys[0].protocol;
            p.code.address = keys[0].address;
            p.code.command = keys[0].command;
        }
    }
    return p;
}

std::vector<std::string> piece_files(const std::string& pack_root) {
    std::vector<std::string> v;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(pack_root + "/index", ec))
        if (e.path().extension() == ".txt") v.push_back(e.path().string());
    std::sort(v.begin(), v.end());
    return v;
}

// A read's frames as bytes, the first bit sent in each byte's lowest bit (how air conditioner
// protocols are written down): "01 10 00 40 BF ...".
std::string frame_bytes(const IrRawFrame& f) {
    std::string out;
    char buf[8];
    for (size_t i = 0; i + 8 <= f.bits; i += 8) {
        unsigned v = 0;
        for (size_t j = 0; j < 8; ++j)
            if ((f.data[(i + j) / 8] >> (7 - (i + j) % 8)) & 1) v |= 1u << j;
        std::snprintf(buf, sizeof buf, "%s%02X", i ? " " : "", v);
        out += buf;
    }
    return out;
}

// ir_selftest --find <captures.txt> <lookup list> [<an unpacked pack: the folder with db/ and index/>...]
// "Find my remote" for captures written by `ir-ctl -r` (lines "+3350 -1680 +438 ..."): each
// alone, then all together, against the list and every pack's lists, ranked as the page ranks.
int ir_find_file(int argc, char** argv) {
    std::vector<std::vector<uint32_t>> captures;
    std::istringstream in(read_text(argv[2]));
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] != '+') continue;
        std::vector<uint32_t> t;
        std::istringstream words(line);
        std::string w;
        while (words >> w) {
            const bool mark = w[0] == '+';
            if (!mark && w[0] != '-') break;
            const auto us = static_cast<uint32_t>(std::strtoul(w.c_str() + 1, nullptr, 10));
            if (t.empty() && !mark) continue;
            if (!t.empty() && (t.size() % 2 == 1) == mark) t.back() += us;
            else t.push_back(us);
        }
        if (!t.empty() && t.size() % 2 == 0) t.pop_back();
        if (t.size() >= IrCapture::kMinTimings) captures.push_back(std::move(t));
    }
    IrIndex main;
    if (!ir_index_parse(read_text(argv[3]), main)) {
        std::printf("not a lookup list: %s\n", argv[3]);
        return 1;
    }
    std::printf("%zu captures; the app's list: %zu remotes", captures.size(), main.files.size());
    std::vector<std::pair<std::string, std::string>> pieces;   // (file, prefix)
    for (int i = 4; i < argc; ++i) {
        const std::string root = argv[i], id = fs::path(root).filename().string();
        size_t remotes = 0, raws = 0;
        for (const std::string& f : piece_files(root)) {
            IrIndex ix;
            if (!ir_index_parse(read_text(f, 16u << 20), ix)) { std::printf("\nnot a lookup list: %s\n", f.c_str()); return 1; }
            remotes += ix.files.size();
            raws += ix.raws.size();
            pieces.emplace_back(f, "@" + id + "/");
        }
        std::printf("; pack %s: %zu remotes, %zu recordings", id.c_str(), remotes, raws);
    }
    std::printf("\n");
    std::vector<IrPress> all;
    for (size_t c = 0; c < captures.size(); ++c) {
        IrPress p = press_of(captures[c]);
        std::printf("capture %zu: %zu timings, header %u / %u us; %s; reads as kind %c:", c + 1, captures[c].size(), captures[c][0], captures[c][1],
                    p.decoded ? ("decodes as " + ir_describe(p.code)).c_str() : "no decoder here knows it", p.raw.kind ? p.raw.kind : '-');
        for (const IrRawFrame& f : p.raw.frames) std::printf(" [%u bits = %u bytes: %s]", f.bits, f.bits / 8, frame_bytes(f).c_str());
        std::printf("\n");
        all.push_back(std::move(p));
    }
    auto run = [&](const std::vector<IrPress>& presses, const std::string& what) {
        const auto t0 = Clock::now();
        IrFinder finder(presses);
        finder.add(main);
        double parse_ms = 0;
        for (const auto& pc : pieces) {
            IrIndex ix;
            const auto t1 = Clock::now();
            ir_index_parse(read_text(pc.first, 16u << 20), ix);
            parse_ms += std::chrono::duration<double, std::milli>(Clock::now() - t1).count();
            finder.add(ix, pc.second);
        }
        const IrFound found = finder.finish();
        const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        std::printf("  (reading the packs' lists: %.0f ms of it)\n", parse_ms);
        int of_bits = 0;
        for (const IrPress& p : presses) of_bits += raw_total_bits(p.raw);
        std::printf("\n%s: %zu candidates, %d like every press, %s (%.0f ms on this PC, the lists read from disk)\n", what.c_str(), found.matches.size(), found.with_all,
                    found.closest ? "by likeness" : found.matches.empty() ? "nothing" : "code for code", ms);
        for (size_t i = 0; i < found.matches.size() && i < 25; ++i) {
            const IrMatch& m = found.matches[i];
            if (found.closest) std::printf("  %2zu. %-11s %2d bytes, %3d of %d bits away, like its \"%s\"  %s (%d buttons)\n", i + 1, ir_like_word(m.like), m.distance, m.bits, of_bits, m.button.c_str(), m.path.c_str(), m.buttons);
            else std::printf("  %2zu. %d of %zu, \"%s\"  %s (%d buttons)\n", i + 1, m.matched, presses.size(), m.button.c_str(), m.path.c_str(), m.buttons);
        }
        int likes[4] = {};
        for (const IrMatch& m : found.matches) ++likes[static_cast<int>(m.like)];
        if (found.closest) std::printf("  in all: %d very close, %d close, %d of the same family\n", likes[1], likes[2], likes[3]);
    };
    for (size_t c = 0; c < all.size(); ++c) run({all[c]}, "capture " + std::to_string(c + 1) + " alone");
    if (all.size() > 1) run(all, "all " + std::to_string(all.size()) + " captures together");
    return 0;
}

// ir_selftest --crosscheck <an unpacked pack> <Flipper-IRDB clone>
// Is what the pack maker converted real? Every button of the pack is read the way a press is
// and looked up in Flipper-IRDB (recorded by other people with other hardware): a decoder
// knowing it, the same code being there, the same bits being there, and how long the pack's
// signal is beside Flipper-IRDB's recording of the same bits all speak for the conversion.
int ir_crosscheck(const std::string& pack, const std::string& clone) {
    const std::vector<std::string> theirs = local_ir_files(clone);
    IrIndexMaker maker;
    for (const std::string& f : theirs) maker.add(f, read_text(clone + "/" + f));
    const IrIndex ix = maker.finish("check", "check");
    const std::vector<std::string> files = local_ir_files(pack + "/db");
    std::map<std::string, int> protocols;
    std::map<std::string, std::vector<IrSignal>> parsed;   // Flipper files, as they are needed
    size_t buttons = 0, decoded = 0, code_found = 0, raw_read = 0, raw_same = 0, files_code = 0, files_raw = 0, brand_ok = 0, partnered = 0;
    std::vector<double> ratios, nec_mark, nec_space, nec_bit;
    std::vector<std::string> examples;
    auto lower = [](std::string s) {
        for (char& c : s) c = c == '_' ? ' ' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    };
    for (const std::string& rel : files) {
        std::vector<IrSignal> b;
        ir_file_parse(read_text(pack + "/db/" + rel), b);
        std::map<std::string, int> partners;
        size_t f_code = 0, f_raw = 0;
        for (const IrSignal& s : b) {
            ++buttons;
            const IrPress p = press_of(s.data);
            if (p.decoded) {
                ++decoded;
                ++protocols[p.code.protocol];
                if (p.code.protocol == "NEC" || p.code.protocol == "NECext") {
                    nec_mark.push_back(s.data[0]);
                    nec_space.push_back(s.data[1]);
                    nec_bit.push_back(s.data[2]);
                }
                const std::vector<IrMatch> m = ir_index_match(ix, {p.code});
                if (!m.empty()) { ++code_found; ++f_code; }
                for (size_t i = 0; i < m.size() && i < 200; ++i) ++partners[m[i].path];
                continue;
            }
            if (!p.raw.kind) continue;
            ++raw_read;
            bool same = false;
            const std::vector<IrMatch> m = ir_raw_match(ix, {p.raw});
            for (const IrMatch& c : m) {
                if (c.distance != 0 || c.bits != 0) break;
                same = true;
                ++partners[c.path];
                if (ratios.size() < 20000) {   // the very recording, in Flipper-IRDB's own timings
                    auto it = parsed.find(c.path);
                    if (it == parsed.end()) {
                        std::vector<IrSignal> fb;
                        ir_file_parse(read_text(clone + "/" + c.path), fb);
                        it = parsed.emplace(c.path, std::move(fb)).first;
                    }
                    for (const IrSignal& o : it->second) {
                        if (!o.raw || o.data.size() < 16 || s.data.size() < 16 || !(ir_raw_read(o.data) == p.raw)) continue;
                        const size_t n = std::min<size_t>({o.data.size(), s.data.size(), 64}) & ~size_t{1};   // whole pulse + pause pairs, the same count of both
                        double mine = 0, other = 0;
                        for (size_t i = 0; i < n; ++i) { mine += s.data[i]; other += o.data[i]; }
                        if (other > 0) ratios.push_back(mine / other);
                        break;
                    }
                }
            }
            if (same) { ++raw_same; ++f_raw; }
        }
        files_code += f_code ? 1 : 0;
        files_raw += f_raw ? 1 : 0;
        const std::string* best = nullptr;
        int most = 0;
        for (const auto& kv : partners)
            if (kv.second > most) { most = kv.second; best = &kv.first; }
        if (best && most >= 3) {
            ++partnered;
            const size_t a = rel.find('/'), z = rel.find('/', a + 1);
            const std::string brand = lower(rel.substr(a + 1, z - a - 1));
            const bool agree = lower(*best).find(brand.substr(0, brand.find(' '))) != std::string::npos;
            brand_ok += agree ? 1 : 0;
            if (examples.size() < 14 && (examples.size() % 2 == 0) == agree)
                examples.push_back(rel + "  ~  " + *best + " (" + std::to_string(most) + " of " + std::to_string(b.size()) + " buttons)");
        }
    }
    auto median = [](std::vector<double> v, double at) {
        if (v.empty()) return 0.0;
        std::sort(v.begin(), v.end());
        return v[std::min(v.size() - 1, static_cast<size_t>(at * static_cast<double>(v.size())))];
    };
    std::printf("[ir crosscheck] %zu remotes of the pack, %zu buttons; Flipper-IRDB: %zu .ir files\n", files.size(), buttons, theirs.size());
    std::printf("  %zu buttons decode as a protocol this app knows:", decoded);
    for (const auto& kv : protocols) std::printf(" %s %d", kv.first.c_str(), kv.second);
    std::printf("\n  of those, %zu have their very code (protocol, address, command) in a Flipper-IRDB file; %zu of the pack's remotes have at least one\n", code_found, files_code);
    std::printf("  the NEC ones: header pulse median %.0f us (book: 9000), pause %.0f (4500), bit pulse %.0f (560)\n", median(nec_mark, 0.5), median(nec_space, 0.5), median(nec_bit, 0.5));
    std::printf("  %zu buttons are read by likeness (air conditioner states and the like); %zu of them read bit for bit as a recording in Flipper-IRDB; %zu remotes have at least one\n", raw_read, raw_same, files_raw);
    std::printf("  those twins, pack / Flipper-IRDB, the first 32 pulses and pauses added up: median %.3f, a tenth under %.3f, a tenth over %.3f (%zu pairs)\n", median(ratios, 0.5), median(ratios, 0.1),
                median(ratios, 0.9), ratios.size());
    std::printf("  %zu remotes share three or more buttons with one Flipper-IRDB file; for %zu of them that file's path has the pack's brand in it\n", partnered, brand_ok);
    for (const std::string& e : examples) std::printf("    %s\n", e.c_str());
    return 0;
}

// ir_selftest --packs <base url> <the repository's folder> <Flipper-IRDB clone> <shipped lookup list>
// "Extra remotes" with the real backend, against a copy of the repository served on this PC
// (`python3 -m http.server` in <the repository's folder>; <base url> is where it listens):
// the manifest, installing (stopped half way, then whole), browsing and fetching every remote
// of the pack, find my remote with the pack's lists, refusing a download that is not what the
// manifest lists, updating, a restart without network, removing; and "Download all remotes"
// taking the trimmed copy from there, falling back when it is damaged.
int ir_packs_test(const std::string& base, const std::string& repo, const std::string& clone, const std::string& shipped) {
    int pass = 0, fail = 0;
    auto check = [&](bool ok, const std::string& what) {
        std::printf("  %s  %s\n", ok ? "ok  " : "FAIL", what.c_str());
        ok ? ++pass : ++fail;
    };
    char home[] = "/tmp/ir-packs-XXXXXX";
    if (!mkdtemp(home)) return 1;
    setenv("HOME", home, 1);
    setenv("OPTIC_REMOTES_URL", base.c_str(), 1);
    setenv("OPTIC_IRDB_DIR", clone.c_str(), 1);   // the main database: the clone (nothing is asked of GitHub)
    unsetenv("OPTIC_IRDB_URL");
    unsetenv("OPTIC_IRDB_INDEX");
    const std::string data = std::string(home) + "/.local/share/optic-suite/irdb", bad = std::string(home) + "/bad-repo";
    const std::string tail = "/ir/irdb-index.txt";
    const std::vector<std::string> assets = {shipped.size() > tail.size() ? shipped.substr(0, shipped.size() - tail.size()) : std::string("/nonexistent")};
    auto ms_since = [](Clock::time_point t0) { return std::chrono::duration<double, std::milli>(Clock::now() - t0).count(); };
    auto nap = [] { std::this_thread::sleep_for(std::chrono::milliseconds(2)); };
    auto left_in = [&](const std::string& dir) {
        std::vector<std::string> names;
        std::error_code ec;
        for (const auto& e : fs::directory_iterator(dir, ec)) names.push_back(e.path().filename().string());
        std::sort(names.begin(), names.end());
        std::string r;
        for (const std::string& n : names) r += (r.empty() ? "" : " ") + n;
        return r;
    };
    auto refresh = [&](LinuxIr& ir, bool force) {
        ir.packs_refresh(force);
        IrState s = ir.state();
        while (s.packs_busy) { nap(); s = ir.state(); }
        return s;
    };
    auto wait_job = [&](LinuxIr& ir) {
        IrState s = ir.state();
        while (s.pack_job != IrPackJob::None) { nap(); s = ir.state(); }
        return s;
    };
    std::vector<IrPackInfo> truth;
    ir_manifest_parse(read_text(repo + "/packs.json"), truth);
    IrPackInfo smart, flipper;
    for (const IrPackInfo& p : truth) (p.role == "base" ? flipper : smart) = p;
    char what[500];
    std::printf("[ir packs test] HOME=%s, the repository at %s\n", home, base.c_str());
    check(truth.size() == 2 && smart.id == "smartir" && flipper.id == "flipper-irdb", "the repository's packs.json lists the trimmed Flipper-IRDB (base) and SmartIR (extra)");
    for (const IrPackInfo& p : truth) {   // what the manifest says of each file is true of the file
        const std::string bytes = read_text(repo + "/" + p.files[0].path, 200u << 20);
        check(static_cast<long long>(bytes.size()) == p.files[0].bytes && ir_sha256_hex(bytes) == p.files[0].sha256, p.files[0].path + ": the size and sha256 the manifest gives");
    }
    {
        LinuxIr ir(assets);
        IrState s = ir.state();
        check(s.packs.empty() && s.packs_installed == 0 && !s.packs_listed, "at first: no pack on this device, no manifest read");
        s = refresh(ir, false);
        check(s.packs_listed && s.packs_error.empty() && s.packs.size() == 1 && s.packs[0].id == "smartir" && s.packs[0].title == smart.title && s.packs[0].have.empty() &&
              s.packs[0].version == smart.version && s.packs[0].download == smart.files[0].bytes && s.packs[0].remotes == smart.remotes && s.packs[0].licence == "MIT",
              "the manifest over HTTP: one extra pack, SmartIR (MIT), not installed; the base pack is not offered as an extra");
        check(read_text(std::string(home) + "/.cache/optic-suite/irdb/packs.json") == read_text(repo + "/packs.json"), "a copy of the manifest is kept in the cache folder");

        // stopped: nothing stays
        ir.pack_install("smartir");
        ir.pack_cancel();
        s = wait_job(ir);
        check(s.packs_installed == 0 && left_in(data).empty() && s.note == "Stopped. Nothing was changed", "an install stopped at once: nothing was left behind (" + left_in(data) + ")");
        ir.pack_install("smartir");
        while (ir.state().pack_job != IrPackJob::Unpacking && ir.state().pack_job != IrPackJob::None) nap();
        ir.pack_cancel();
        s = wait_job(ir);
        check(s.packs_installed == 0 && left_in(data).empty() && s.note == "Stopped. Nothing was changed", "stopped while unpacking: nothing was left behind (" + left_in(data) + ")");
        ir.pack_install("nosuchpack");
        s = wait_job(ir);
        check(s.note == "That pack is not in the list any more" && left_in(data).empty(), "a pack the manifest does not list is not asked for");
        ir.pack_install("flipper-irdb");
        s = wait_job(ir);
        check(s.note == "That pack is not in the list any more" && left_in(data).empty(), "the base pack is not installed as an extra");

        // the whole thing
        auto t0 = Clock::now();
        double t_get = 0, t_check = 0;
        long long seen_bytes = 0, seen_total = 0;
        const uint32_t gen0 = ir.generation();
        ir.pack_install("smartir");
        for (s = ir.state(); s.pack_job != IrPackJob::None; s = ir.state()) {
            if (s.pack_job == IrPackJob::Downloading) { t_get = ms_since(t0); seen_bytes = std::max(seen_bytes, s.pack_bytes); seen_total = s.pack_total; }
            if (s.pack_job == IrPackJob::Checking) t_check = ms_since(t0);
            nap();
        }
        const double t_all = ms_since(t0);
        std::snprintf(what, sizeof what, "installed: \"%s\" (download %.0f ms, checksum %.0f ms, unpack and look over %.0f ms); %d remotes, the manifest says %d",
                      s.note.c_str(), t_get, t_check - t_get, t_all - std::max(t_get, t_check), s.packs.empty() ? 0 : s.packs[0].remotes, smart.remotes);
        check(s.packs_installed == 1 && s.packs.size() == 1 && s.packs[0].have == smart.version && s.packs[0].remotes == smart.remotes && s.note == "SmartIR: " + std::to_string(smart.remotes) + " remotes installed" &&
              ir.generation() != gen0, what);
        std::snprintf(what, sizeof what, "while it downloaded the page was told how far it was (%lld of %lld bytes seen)", seen_bytes, seen_total);
        check(seen_total == smart.files[0].bytes && seen_bytes <= seen_total, what);
        check(left_in(data) == "packs" && left_in(data + "/packs") == "smartir" && left_in(data + "/packs/smartir") == "ATTRIBUTION.md INSTALLED LICENSE db index",
              "the data folder holds packs/smartir with db, index, INSTALLED and the source's licence, nothing else (" + left_in(data) + " / " + left_in(data + "/packs/smartir") + ")");
        const std::vector<std::string> have = local_ir_files(data + "/packs/smartir/db");
        long long disk = 0;
        std::error_code ec;
        for (const auto& e : fs::recursive_directory_iterator(data + "/packs/smartir", ec))
            if (e.is_regular_file(ec)) disk += static_cast<long long>(e.file_size(ec));
        std::snprintf(what, sizeof what, "%zu .ir files on the device, %.1f MB in all (the manifest: %d remotes, %.1f MB)", have.size(), static_cast<double>(disk) / 1e6, smart.remotes, static_cast<double>(smart.installed) / 1e6);
        check(static_cast<int>(have.size()) == smart.remotes && std::llabs(disk - smart.installed) < 4096, what);

        // idle: nothing moves, asking costs nothing
        {
            const uint32_t g0 = ir.generation();
            struct rusage a {}, b {};
            getrusage(RUSAGE_SELF, &a);
            bool still = true;
            for (int i = 0; i < 20000; ++i) still = still && ir.generation() == g0;
            getrusage(RUSAGE_SELF, &b);
            const double us = (static_cast<double>(b.ru_utime.tv_sec - a.ru_utime.tv_sec) * 1e6 + static_cast<double>(b.ru_utime.tv_usec - a.ru_utime.tv_usec) +
                               static_cast<double>(b.ru_stime.tv_sec - a.ru_stime.tv_sec) * 1e6 + static_cast<double>(b.ru_stime.tv_usec - a.ru_stime.tv_usec)) / 20000;
            std::snprintf(what, sizeof what, "with a pack installed, idle: asked 20000 times the change counter does not move, %.2f us a time", us);
            check(still && us < 20, what);
        }

        // the browser: the pack beside the main database's kinds, then every folder and file of it
        ir.db_list("");
        while ((s = ir.state()).db_busy) nap();
        size_t kinds = 0;
        bool pack_last = !s.db.empty() && s.db.back().name == "@smartir" && s.db.back().folder && s.db.back().title == "SmartIR";
        for (const IrDbEntry& e : s.db) kinds += e.name[0] != '@' ? 1 : 0;
        check(pack_last && kinds + 1 == s.db.size() && kinds > 10, "the first folder: the main database's " + std::to_string(kinds) + " kinds, then the pack, labelled SmartIR");
        std::vector<std::string> folders{"@smartir"}, seen_files;
        for (size_t i = 0; i < folders.size(); ++i) {
            ir.db_list(folders[i]);
            while ((s = ir.state()).db_busy) nap();
            for (const IrDbEntry& e : s.db) (e.folder ? folders : seen_files).push_back(folders[i] + "/" + e.name);
        }
        std::sort(seen_files.begin(), seen_files.end());
        std::vector<std::string> want;
        for (const std::string& f : have) want.push_back("@smartir/" + f);
        std::sort(want.begin(), want.end());
        check(seen_files == want, std::to_string(folders.size()) + " folders of the pack listed: together they show its " + std::to_string(seen_files.size()) + " remotes, each once");
        size_t fetched = 0, wrong = 0, most = 0, total_buttons = 0;
        std::string first, biggest;
        t0 = Clock::now();
        double slowest = 0;
        for (const std::string& f : have) {
            std::vector<IrSignal> real;
            ir_file_parse(read_text(data + "/packs/smartir/db/" + f), real);
            const uint32_t before = ir.state().saved_id;
            const auto t1 = Clock::now();
            ir.db_fetch("@smartir/" + f);
            while (ir.generation(), ir.state().db_busy) nap();
            slowest = std::max(slowest, ms_since(t1));
            s = ir.state();
            bool ok = s.saved_id == before + 1 && s.buttons.size() == real.size() && !real.empty() && !s.open.empty();
            for (size_t i = 0; ok && i < real.size(); ++i) ok = s.buttons[i].name == real[i].name && s.buttons[i].raw && s.buttons[i].data == real[i].data && s.buttons[i].frequency == real[i].frequency;
            // what was saved is an ordinary Flipper file
            const std::string saved = read_text(std::string(home) + "/.local/share/optic-suite/remotes/" + s.open + ".ir");
            std::vector<IrSignal> again;
            ok = ok && saved.compare(0, 37, "Filetype: IR signals file\nVersion: 1\n") == 0 && ir_file_parse(saved, again) && again.size() == real.size();
            ++fetched;
            total_buttons += real.size();
            if (real.size() > most) { most = real.size(); biggest = f; }
            if (!ok && !wrong++) first = f + " (" + s.note + ")";
            ir.delete_remote(s.open);
        }
        std::snprintf(what, sizeof what, "%zu remotes fetched from the pack and saved as Flipper files (%.0f ms, the slowest %.0f ms): each has the pack's buttons, %zu in all; the longest %zu (%s)%s%s",
                      fetched, ms_since(t0), slowest, total_buttons, most, biggest.c_str(), wrong ? "; first wrong: " : "", first.c_str());
        check(wrong == 0 && static_cast<int>(fetched) == smart.remotes && static_cast<int>(total_buttons) == smart.buttons, what);
        const std::vector<std::string> climbs = {"@smartir/../../../../etc/passwd", "@smartir/ACs/../../INSTALLED", "@smartir/ACs/Hitachi/../../../INSTALLED", "@nosuch/ACs/x.ir", "@smartir", "@smartir/",
                                                 "@../x.ir", "@smartir/_x/y.ir", "@smartir//etc/passwd", "@smartir/ACs"};
        size_t refused = 0;
        for (const std::string& c : climbs) {
            const uint32_t before = ir.state().saved_id;
            ir.db_fetch(c);
            while ((s = ir.state()).db_busy) nap();
            refused += s.saved_id == before && s.note == "That is not in the database any more" ? 1 : 0;
        }
        check(refused == climbs.size(), std::to_string(refused) + " of " + std::to_string(climbs.size()) + " paths that climb out of the pack, name no pack or name a folder are refused");
        size_t refused_lists = 0;
        for (const char* c : {"@smartir/..", "@smartir/ACs/../..", "@nosuch", "@../..", "@smartir/.x"}) {
            ir.db_list(c);
            while ((s = ir.state()).db_busy) nap();
            refused_lists += s.db.empty() && s.db_error == "That is not in the database any more" ? 1 : 0;
        }
        check(refused_lists == 5, "and so are folders named that way (" + std::to_string(refused_lists) + " of 5)");

        // find my remote: the pack's remotes are found, and the main database's still are
        ir.find_start();
        s = ir.state();
        std::snprintf(what, sizeof what, "find my remote lists %d remotes: the app's list and the pack's %d", s.find_listed, smart.remotes);
        check(s.find_error.empty() && s.find_listed > smart.remotes + 1000, what);
        size_t tried = 0, own_best = 0, own_first = 0, labelled = 0;
        double ms_sum = 0, ms_max = 0;
        for (size_t i = 0; i < have.size(); i += 7) {
            if (have[i].compare(0, 4, "ACs/") != 0) continue;
            std::vector<IrSignal> real;
            ir_file_parse(read_text(data + "/packs/smartir/db/" + have[i]), real);
            if (real.size() < 4) continue;
            const IrPress p = press_of(real[real.size() / 2].data);
            if (p.decoded || !p.raw.kind) continue;
            const auto t1 = Clock::now();
            const IrFound found = ir.find_presses({p});
            const double ms = ms_since(t1);
            ms_sum += ms;
            ms_max = std::max(ms_max, ms);
            ++tried;
            if (found.matches.empty()) continue;
            own_first += found.matches[0].path == "@smartir/" + have[i] ? 1 : 0;
            labelled += found.matches[0].path.compare(0, 9, "@smartir/") == 0 ? 1 : 0;
            for (const IrMatch& m : found.matches) {
                if (m.distance != found.matches[0].distance || m.bits != found.matches[0].bits) break;
                if (m.path == "@smartir/" + have[i]) { ++own_best; break; }
            }
        }
        std::snprintf(what, sizeof what, "%zu air conditioner states of the pack looked up as presses: the remote they are from is among the best-tied for %zu, the very first for %zu; "
                      "%.0f ms a search on this PC (the slowest %.0f), all the pack's lists read from disk each time", tried, own_best, own_first, tried ? ms_sum / static_cast<double>(tried) : 0.0, ms_max);
        check(tried > 40 && own_best == tried && labelled == tried, what);
        {
            IrPress tv;   // LG's power button: in the main database, code for code
            tv.decoded = true;
            tv.code.protocol = "NEC";
            tv.code.address = 0x04;
            tv.code.command = 0x08;
            uint32_t hz = 0;
            float duty = 0;
            std::vector<uint32_t> t;
            ir_encode(tv.code, t, hz, duty);
            tv.raw = ir_raw_read(t);
            const IrFound found = ir.find_presses({tv});
            size_t from_main = 0, from_pack = 0;
            for (const IrMatch& m : found.matches) (m.path[0] == '@' ? from_pack : from_main) += 1;
            std::snprintf(what, sizeof what, "NEC 04 08 (LG's power button) is still found code for code: %zu remotes of the main database (the pack's remotes are recordings: they are found by likeness, not by code)", from_main);
            check(!found.closest && from_main > 20 && from_pack == 0, what);
        }
        {   // the page's own way: a press is heard, find_add looks it up on the worker, the candidates come a moment later
            const std::string hitachi = "ACs/Hitachi/Hitachi_RAC-50HK1_1080.ir";
            std::vector<IrSignal> real;
            ir_file_parse(read_text(data + "/packs/smartir/db/" + hitachi), real);
            const bool there = real.size() > 40;
            ir.find_start();
            if (there) ir.heard_for_test(real[20].data);
            const uint32_t g0 = ir.generation();
            ir.find_add();
            s = ir.state();
            const bool was_busy = s.find_busy && s.find.empty() && s.find_pressed.size() == 1;
            const auto t1 = Clock::now();
            while ((s = ir.state()).find_busy && ms_since(t1) < 20000) nap();
            std::snprintf(what, sizeof what, "a press heard by the page: looked up off the page's thread (busy at first, %.0f ms), then %d candidates by likeness, the first \"%s\" of %s", ms_since(t1), s.find_total,
                          s.find.empty() ? "" : s.find[0].button.c_str(), s.find.empty() ? "" : s.find[0].path.c_str());
            bool own = false;   // (another make's file holds the very same states: it may come first)
            for (const IrMatch& m : s.find) own = own || (m.distance == 0 && m.path == "@smartir/" + hitachi);
            check(there && was_busy && !s.find_busy && s.find_closest && s.find_total >= 1 && s.find[0].distance == 0 && own && ir.generation() != g0, what);
            const uint32_t g1 = ir.generation();
            bool still = true;
            for (int i = 0; i < 1000; ++i) still = still && ir.generation() == g1;
            check(still, "and once they are there nothing moves any more");
            ir.find_add();   // the same press again
            s = ir.state();
            check(!s.find_busy && s.note == "You pressed that one already" && s.find_pressed.size() == 1, "the same press again is not looked up twice");
            if (there) ir.heard_for_test(real[35].data);
            ir.find_add();
            while ((s = ir.state()).find_busy) nap();
            check(s.find_pressed.size() == 2 && s.find_all >= 1 && !s.find.empty() && s.find[0].matched == 2, "a second press narrows it down: " + std::to_string(s.find_all) + " remotes are like both");
            if (there) ir.heard_for_test(real[10].data);
            ir.find_add();
            ir.find_start();   // the search is begun anew while a lookup is on its way
            std::this_thread::sleep_for(std::chrono::milliseconds(1500));
            s = ir.state();
            check(!s.find_busy && s.find.empty() && s.find_pressed.empty() && s.find_total == 0, "a search begun anew while a lookup is on its way: the late answer is dropped");
            ir.record_cancel();
        }
        // a remote found in a pack is fetched like any other
        ir.db_fetch("@smartir/" + have[have.size() / 2]);
        while (ir.generation(), ir.state().db_busy) nap();
        s = ir.state();
        check(!s.open.empty() && !s.buttons.empty(), "a candidate from the pack opens as a saved remote: \"" + s.open + "\", " + std::to_string(s.buttons.size()) + " buttons");
        ir.delete_remote(s.open);
    }

    // a repository whose archive is not what its manifest says: refused, what is installed stays
    std::error_code ec;
    fs::create_directories(bad + "/packs/smartir", ec);
    fs::create_directories(bad + "/packs/flipper-irdb", ec);
    auto put = [](const std::string& path, const std::string& bytes) {
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        f << bytes;
    };
    const std::string manifest = read_text(repo + "/packs.json"), archive = read_text(repo + "/" + smart.files[0].path, 200u << 20), base_archive = read_text(repo + "/" + flipper.files[0].path, 200u << 20);
    std::string flipped = archive, flipped_base = base_archive;
    flipped[flipped.size() / 2] = static_cast<char>(flipped[flipped.size() / 2] ^ 0x01);
    flipped_base[flipped_base.size() / 2] = static_cast<char>(flipped_base[flipped_base.size() / 2] ^ 0x01);
    put(bad + "/packs.json", manifest);
    put(bad + "/" + smart.files[0].path, flipped);
    put(bad + "/" + flipper.files[0].path, flipped_base);
    setenv("OPTIC_REMOTES_URL", ("file://" + bad).c_str(), 1);
    {
        LinuxIr ir(assets);
        IrState s = refresh(ir, false);   // (another address: the kept copy is not gone by)
        check(s.packs_listed && s.packs.size() == 1 && s.packs[0].have == smart.version, "another repository (a folder): its manifest is read, the pack shows as installed");
        const std::string before = read_text(data + "/packs/smartir/INSTALLED");
        ir.pack_install("smartir");
        s = wait_job(ir);
        check(s.note == "Damaged on the way (checksum): not installed" && left_in(data) == "packs" && left_in(data + "/packs/smartir") == "ATTRIBUTION.md INSTALLED LICENSE db index" && read_text(data + "/packs/smartir/INSTALLED") == before,
              "an archive with one bit flipped: \"" + s.note + "\"; nothing was left behind, the installed pack is as it was");
        put(bad + "/" + smart.files[0].path, archive.substr(0, archive.size() - 100));
        ir.pack_install("smartir");
        s = wait_job(ir);
        check(s.note == "Damaged on the way (checksum): not installed" && left_in(data) == "packs", "a cut-off archive: \"" + s.note + "\"");
        put(bad + "/" + smart.files[0].path, archive + std::string(1000, 'x'));
        ir.pack_install("smartir");
        s = wait_job(ir);
        check(s.note != "SmartIR: " + std::to_string(smart.remotes) + " remotes installed" && left_in(data) == "packs" && read_text(data + "/packs/smartir/INSTALLED") == before,
              "an archive longer than the manifest says is not installed: \"" + s.note + "\"");
        check(s.note == "Bigger than the list of packs says: not installed" || s.note == "Damaged on the way (checksum): not installed", "and the page is told why");
        {   // a sound archive that is not a pack: a tar.gz with a link and a file outside db/, and the right checksum
            const std::string evil = read_text(repo + "/" + flipper.files[0].path, 200u << 20);   // (no db/ folder in it)
            std::string m2 = manifest;
            auto swap_in = [&](const std::string& from, const std::string& to) {
                const size_t at = m2.find(from);
                if (at != std::string::npos) m2.replace(at, from.size(), to);
            };
            swap_in(smart.files[0].sha256, ir_sha256_hex(evil));
            swap_in("\"bytes\": " + std::to_string(smart.files[0].bytes), "\"bytes\": " + std::to_string(evil.size()));
            put(bad + "/packs.json", m2);
            put(bad + "/" + smart.files[0].path, evil);
            s = refresh(ir, true);
            ir.pack_install("smartir");
            s = wait_job(ir);
            check((s.note == "No remotes in what came" || s.note == "Couldn't unpack what came") && left_in(data) == "packs" && read_text(data + "/packs/smartir/INSTALLED") == before,
                  "an archive with the right checksum that is no pack (no db/ in it): \"" + s.note + "\", the installed pack is as it was");
        }
        // an update: the same archive under a newer version
        std::string newer = manifest;
        const size_t at = newer.find(smart.version);
        if (at != std::string::npos) newer.replace(at, smart.version.size(), "2027-01-01.fffffff.2");
        put(bad + "/packs.json", newer);
        put(bad + "/" + smart.files[0].path, archive);
        s = refresh(ir, true);
        check(s.packs.size() == 1 && s.packs[0].have == smart.version && s.packs[0].version == "2027-01-01.fffffff.2", "a newer version in the manifest: the pack shows what is here (" + (s.packs.empty() ? std::string() : s.packs[0].have) + ") and what could be");
        ir.pack_install("smartir");
        s = wait_job(ir);
        check(s.packs.size() == 1 && s.packs[0].have == "2027-01-01.fffffff.2" && left_in(data) == "packs" && left_in(data + "/packs") == "smartir", "updated: the new one is in the old one's place, nothing else stays (" + left_in(data) + ")");
        put(bad + "/packs.json", "<html>not found</html>");
        s = refresh(ir, true);
        check(s.packs_listed && s.packs_error == "The list of packs made no sense: an older list" && s.packs.size() == 1, "a manifest that is no manifest: \"" + s.packs_error + "\", the kept copy serves");
    }
    setenv("OPTIC_REMOTES_URL", "file:///nonexistent/nowhere", 1);
    {
        LinuxIr again(assets);   // the next start of the app, no network
        IrState s = again.state();
        check(s.packs_installed == 1 && s.packs.size() == 1 && s.packs[0].title == "SmartIR" && s.packs[0].have == "2027-01-01.fffffff.2" && s.packs[0].remotes == smart.remotes,
              "after a restart the pack is known at once, before any manifest: SmartIR, " + std::to_string(s.packs.empty() ? 0 : s.packs[0].remotes) + " remotes");
        s = refresh(again, false);
        check(!s.packs_listed && !s.packs_error.empty() && s.packs.size() == 1 && s.packs[0].version.empty() && !s.packs[0].have.empty(), "without a manifest (\"" + s.packs_error + "\") the installed pack still shows");
        again.db_list("@smartir/ACs");
        while ((s = again.state()).db_busy) nap();
        check(s.db.size() > 100 && s.db_error.empty(), "and its folders open: " + std::to_string(s.db.size()) + " makes of air conditioners");
        again.pack_remove("smartir");
        while ((s = again.state()).packs_installed) nap();
        check(left_in(data).empty() && s.note == "Removed SmartIR" && s.packs.empty(), "removed: the data folder is empty again (" + left_in(data) + ")");
        again.db_list("");
        while ((s = again.state()).db_busy) nap();
        bool gone = true;
        for (const IrDbEntry& e : s.db) gone = gone && e.name[0] != '@';
        again.db_fetch("@smartir/ACs/Hitachi/Hitachi_RAC-50HK1_1080.ir");
        while ((s = again.state()).db_busy) nap();
        again.find_start();
        check(gone && s.note == "That is not in the database any more" && again.state().find_listed < 2100, "and it is out of the browser and out of find my remote");
    }

    // "Download all remotes": the trimmed copy from the repository; the fallback when it is damaged
    unsetenv("OPTIC_IRDB_DIR");
    setenv("OPTIC_REMOTES_URL", base.c_str(), 1);
    setenv("OPTIC_IRDB_FALLBACK_URL", "file:///nonexistent/upstream.tar.gz", 1);   // (GitHub is not asked in this test)
    const std::vector<std::string> want = local_ir_files(clone);
    {
        LinuxIr ir(assets);
        long long total = 0, most = 0;
        const auto t0 = Clock::now();
        ir.db_download();
        IrState s = ir.state();
        for (; s.db_job != IrDbJob::None; s = ir.state()) {
            if (s.db_job == IrDbJob::Downloading) { total = std::max(total, s.db_total); most = std::max(most, s.db_bytes); }
            nap();
        }
        std::snprintf(what, sizeof what, "\"Download all remotes\" took the trimmed copy from the repository (%lld bytes, not GitHub's 17.5 MB; %.0f ms): %d remotes here, %zu in the clone", total, ms_since(t0), s.db_count, want.size());
        check(s.db_local && s.db_count == static_cast<int>(want.size()) && total == flipper.files[0].bytes && local_ir_files(data + "/db") == want, what);
        size_t differ = 0;
        for (const std::string& f : want) differ += read_text(data + "/db/" + f) == read_text(clone + "/" + f) ? 0 : 1;
        check(differ == 0, "every one of them is the clone's file, byte for byte");
        if (!shipped.empty()) {
            auto body = [](const std::string& t) {
                const size_t at = t.find("\ncount ");
                return at == std::string::npos ? std::string() : t.substr(at);
            };
            check(body(read_text(data + "/index.txt")) == body(read_text(shipped)), "and the lookup list made of them is the shipped one, byte for byte after the date line");
        }
        ir.db_remove();
        while (ir.state().db_local) nap();
    }
    setenv("OPTIC_REMOTES_URL", ("file://" + bad).c_str(), 1);
    put(bad + "/packs.json", manifest);
    {
        LinuxIr ir(assets);
        ir.db_download();
        IrState s = ir.state();
        while ((s = ir.state()).db_job != IrDbJob::None) nap();
        check(!s.db_local && s.note == "Can't reach GitHub" && left_in(data).empty(), "a damaged trimmed copy is not used: the app goes on to GitHub's archive (here: nowhere, \"" + s.note + "\"); nothing was left behind");
        setenv("OPTIC_IRDB_FALLBACK_URL", ("file://" + repo + "/" + flipper.files[0].path).c_str(), 1);
        ir.db_download();
        while ((s = ir.state()).db_job != IrDbJob::None) nap();
        check(s.db_local && s.db_count == static_cast<int>(want.size()), "with the fallback there, the damaged copy is passed over and the fallback installed: " + std::to_string(s.db_count) + " remotes");
        ir.db_remove();
        while (ir.state().db_local) nap();
    }
    setenv("OPTIC_REMOTES_URL", "file:///nonexistent/nowhere", 1);
    {
        LinuxIr ir(assets);
        std::error_code e2;
        fs::remove(std::string(home) + "/.cache/optic-suite/irdb/packs.json", e2);
        ir.db_download();
        IrState s = ir.state();
        while ((s = ir.state()).db_job != IrDbJob::None) nap();
        check(s.db_local && s.db_count == static_cast<int>(want.size()), "with no repository at all (not published, or offline to it) the fallback is used just the same");
    }
    unsetenv("OPTIC_IRDB_FALLBACK_URL");
    fs::remove_all(home, ec);
    std::printf("[ir packs test] %d passed, %d failed\n", pass, fail);
    return fail;
}
}  // namespace
}  // namespace velvet
#endif

int main(int argc, char** argv) {
#if defined(__linux__) && !defined(__EMSCRIPTEN__)
    if (argc >= 4 && std::string(argv[1]) == "--find") return velvet::ir_find_file(argc, argv);
    if (argc >= 4 && std::string(argv[1]) == "--crosscheck") return velvet::ir_crosscheck(argv[2], argv[3]);
    if (argc >= 6 && std::string(argv[1]) == "--packs") return velvet::ir_packs_test(argv[2], argv[3], argv[4], argv[5]) ? 1 : 0;
    if (argc >= 3 && std::string(argv[1]) == "--closest") return velvet::ir_closest_eval(argv[2]);
    if (argc >= 4 && std::string(argv[1]) == "--offline") return velvet::ir_offline_test(argv[2], argv[3], argc > 4 ? argv[4] : "") ? 1 : 0;
#endif
    (void)argc;
    (void)argv;
    int failed = velvet::ir_self_test();
#if defined(__linux__) && !defined(__EMSCRIPTEN__)
    failed += velvet::ir_idle_test();
#endif
    return failed ? 1 : 0;
}
#endif

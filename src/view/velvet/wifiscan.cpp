#include "wifiscan.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <random>
#include <unordered_set>

namespace velvet {

// ================================================================== reading a frame
namespace {

uint16_t le16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
uint32_t le32(const uint8_t* p) { return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24); }

constexpr uint8_t kRtFlagFcsAtEnd = 0x10, kRtFlagBadFcs = 0x40;

// The radiotap header: how long it is, and from its first fields the signal, the frequency
// and the flags. Fields that are not there keep their defaults.
bool parse_radiotap(const uint8_t* b, size_t len, size_t& hdr, int& signal, int& freq, uint8_t& flags) {
    signal = freq = 0;
    flags = 0;
    if (len < 8 || b[0] != 0) return false;
    hdr = le16(b + 2);
    if (hdr < 8 || hdr > len) return false;
    const uint32_t present = le32(b + 4);
    size_t off = 8;
    for (uint32_t p = present; p & 0x80000000u;) {   // more "present" words follow
        if (off + 4 > hdr) return false;
        p = le32(b + off);
        off += 4;
    }
    auto align = [&](size_t a) { off = (off + a - 1) & ~(a - 1); };
    if (present & 0x01) {   // TSFT
        align(8);
        off += 8;
    }
    if (present & 0x02) {   // flags
        if (off + 1 > hdr) return true;
        flags = b[off];
        off += 1;
    }
    if (present & 0x04) off += 1;   // rate
    if (present & 0x08) {   // channel: MHz, flags
        align(2);
        if (off + 4 > hdr) return true;
        freq = le16(b + off);
        off += 4;
    }
    if (present & 0x10) {   // FHSS
        align(2);
        off += 2;
    }
    if (present & 0x20) {   // signal, dBm
        if (off + 1 > hdr) return true;
        signal = static_cast<int8_t>(b[off]);
    }
    return true;
}

bool oui_is(const uint8_t* p, uint8_t a, uint8_t b, uint8_t c) { return p[0] == a && p[1] == b && p[2] == c; }

// The lists of ciphers and sign-in methods in an RSN element (after its version) or an old WPA
// element (after its OUI, type and version). Anything cut short just ends the reading.
void parse_suites(const uint8_t* p, size_t n, bool rsn, WsSecInfo& s) {
    size_t o = 0;
    if (o + 4 > n) return;   // the group cipher
    o += 4;
    if (o + 2 > n) return;
    size_t count = le16(p + o);
    o += 2;
    for (size_t i = 0; i < count; ++i, o += 4) {
        if (o + 4 > n) return;
        const bool ours = rsn ? oui_is(p + o, 0x00, 0x0F, 0xAC) : oui_is(p + o, 0x00, 0x50, 0xF2);
        if (!ours) continue;
        const uint8_t t = p[o + 3];
        if (t == 2) s.tkip = true;
        else if (t == 4 || (rsn && (t == 8 || t == 9 || t == 10))) s.ccmp = true;
    }
    if (o + 2 > n) return;
    count = le16(p + o);
    o += 2;
    for (size_t i = 0; i < count; ++i, o += 4) {
        if (o + 4 > n) return;
        const uint8_t t = p[o + 3];
        if (rsn && oui_is(p + o, 0x00, 0x0F, 0xAC)) {
            if (t == 1 || t == 3 || t == 5 || t == 11 || t == 12 || t == 13) s.eap = true;
            else if (t == 2 || t == 4 || t == 6 || t == 19 || t == 20) s.psk = true;
            else if (t == 8 || t == 9 || t == 24 || t == 25) s.sae = true;
            else if (t == 18) s.owe = true;
        } else if (!rsn && oui_is(p + o, 0x00, 0x50, 0xF2)) {
            if (t == 1) s.eap = true;
            else if (t == 2) s.psk = true;
        }
    }
    if (!rsn || o + 2 > n) return;
    const uint16_t caps = le16(p + o);
    s.pmf_required = (caps & 0x0040) != 0;
    s.pmf_capable = (caps & 0x0080) != 0 || s.pmf_required;
}

// The body of a beacon or probe response: 12 fixed bytes, then tagged elements.
void parse_beacon_body(const uint8_t* b, size_t n, WsFrame& out) {
    if (n < 12) return;
    out.sec.privacy = (le16(b + 10) & 0x0010) != 0;
    bool have_name = false;
    int ht_channel = 0;
    size_t off = 12;
    while (off + 2 <= n) {
        const uint8_t id = b[off];
        const size_t l = b[off + 1];
        const uint8_t* p = b + off + 2;
        if (off + 2 + l > n) break;   // cut short: stop reading
        off += 2 + l;
        if (id == 0 && !have_name) {
            have_name = true;
            out.hidden = std::all_of(p, p + l, [](uint8_t c) { return c == 0; });   // empty, or all zeros
            if (!out.hidden) out.ssid = ws_clean_name(std::string(reinterpret_cast<const char*>(p), std::min<size_t>(l, 32)));
        } else if (id == 3 && l >= 1) {
            out.channel = p[0];
        } else if (id == 61 && l >= 1) {
            ht_channel = p[0];
        } else if (id == 48) {
            out.sec.rsn = true;
            if (l >= 2) parse_suites(p + 2, l - 2, true, out.sec);
        } else if (id == 221 && l >= 4 && oui_is(p, 0x00, 0x50, 0xF2)) {
            if (p[3] == 1) {
                out.sec.wpa1 = true;
                if (l >= 6) parse_suites(p + 6, l - 6, false, out.sec);
            } else if (p[3] == 4) {
                out.sec.wps = true;
            }
        }
    }
    if (!have_name) out.hidden = true;
    if (out.channel == 0) out.channel = ht_channel;
}

}  // namespace

bool ws_parse_80211(const uint8_t* b, size_t n, WsFrame& out) {
    if (n < 10) return false;
    const uint8_t fc0 = b[0], fc1 = b[1];
    if (fc0 & 0x03) return false;   // protocol version 0 only
    const unsigned type = (fc0 >> 2) & 3, sub = fc0 >> 4;
    out.to_ds = fc1 & 0x01;
    out.from_ds = fc1 & 0x02;
    out.retry = fc1 & 0x08;
    if (type == 1) {
        out.kind = WsKind::Control;
        return true;
    }
    if (type == 3 || n < 24) return false;
    std::memcpy(out.a1, b + 4, 6);
    std::memcpy(out.a2, b + 10, 6);
    std::memcpy(out.a3, b + 16, 6);
    if (type == 2) {
        out.kind = WsKind::Data;
        return true;
    }
    switch (sub) {
        case 8: out.kind = WsKind::Beacon; break;
        case 5: out.kind = WsKind::ProbeResp; break;
        case 4: out.kind = WsKind::ProbeReq; break;
        case 12: out.kind = WsKind::Deauth; break;
        case 10: out.kind = WsKind::Disassoc; break;
        default: out.kind = WsKind::MgmtOther; break;
    }
    if (out.kind == WsKind::Beacon || out.kind == WsKind::ProbeResp) parse_beacon_body(b + 24, n - 24, out);
    return true;
}

bool ws_parse(const uint8_t* buf, size_t len, WsFrame& out) {
    out = WsFrame{};
    size_t hdr = 0;
    uint8_t flags = 0;
    if (!buf || !parse_radiotap(buf, len, hdr, out.signal, out.freq, flags)) return false;
    if (flags & kRtFlagBadFcs) return false;   // damaged on the way: not to be believed
    const uint8_t* f = buf + hdr;
    size_t n = len - hdr;
    if (n < 2) return false;
    // A checksum at the end is only in the way for the frames whose whole body is read (the
    // others may have been cut to their header already).
    const unsigned type = (f[0] >> 2) & 3, sub = f[0] >> 4;
    if ((flags & kRtFlagFcsAtEnd) && type == 0 && (sub == 8 || sub == 5) && n >= 28) n -= 4;
    if (!ws_parse_80211(f, n, out)) {
        out.kind = WsKind::Bad;
        return false;
    }
    if (out.channel == 0) out.channel = ws_freq_channel(out.freq);
    return true;
}

// ================================================================== what it means
WsSec ws_classify(const WsSecInfo& s) {
    if (s.rsn) {
        if (s.eap) return WsSec::Enterprise;
        if (s.sae && s.psk) return WsSec::Wpa2Wpa3;
        if (s.sae) return WsSec::Wpa3;
        if (s.psk) return WsSec::Wpa2;
        if (s.owe) return WsSec::Owe;
        return WsSec::Unknown;
    }
    if (s.wpa1) return s.eap ? WsSec::Enterprise : WsSec::Wpa;
    return s.privacy ? WsSec::Wep : WsSec::Open;
}

const char* ws_sec_tag(WsSec s) {
    switch (s) {
        case WsSec::Open: return "Open";
        case WsSec::Owe: return "OWE";
        case WsSec::Wep: return "WEP";
        case WsSec::Wpa: return "WPA";
        case WsSec::Wpa2: return "WPA2";
        case WsSec::Wpa2Wpa3: return "WPA2/3";
        case WsSec::Wpa3: return "WPA3";
        case WsSec::Enterprise: return "802.1X";
        default: return "?";
    }
}

std::string ws_sec_name(const WsNet& n) {
    switch (n.sec) {
        case WsSec::Open: return "Open (no password)";
        case WsSec::Owe: return "Open, encrypted (OWE)";
        case WsSec::Wep: return "WEP";
        case WsSec::Wpa: return n.info.ccmp ? "WPA-Personal (TKIP+AES)" : "WPA-Personal (TKIP)";
        case WsSec::Wpa2:
            if (n.info.wpa1) return "WPA/WPA2-Personal";
            return n.info.tkip ? "WPA2-Personal (TKIP+AES)" : "WPA2-Personal (AES)";
        case WsSec::Wpa2Wpa3: return "WPA2/WPA3-Personal";
        case WsSec::Wpa3: return "WPA3-Personal (SAE)";
        case WsSec::Enterprise: return "Enterprise (802.1X)";
        default: return "Protected (unknown kind)";
    }
}

std::string ws_verdict(const WsNet& n) {
    const bool personal = n.sec == WsSec::Wpa || n.sec == WsSec::Wpa2 || n.sec == WsSec::Wpa2Wpa3;
    if (personal && n.info.wps) return "WPS on: the PIN method is a known weak spot";
    switch (n.sec) {
        case WsSec::Open: return "No password: anyone nearby can read what isn't encrypted by the site";
        case WsSec::Owe: return "No password, but each device gets its own encryption";
        case WsSec::Wep: return "Broken encryption: treat as open";
        case WsSec::Wpa: return "Old and weak (WPA, TKIP)";
        case WsSec::Wpa2:
            if (n.info.wpa1) return "Fine with a long password, but old WPA is still switched on";
            return "Fine with a long password";
        case WsSec::Wpa2Wpa3: return "Good: WPA3 for new devices, WPA2 for older ones";
        case WsSec::Wpa3: return "Current best";
        case WsSec::Enterprise: return "Each person has their own sign-in";
        default: return "Protected, in a way this page does not know";
    }
}

int ws_bars(int dbm) {
    if (dbm == 0) return 1;
    return dbm >= -55 ? 4 : dbm >= -67 ? 3 : dbm >= -78 ? 2 : 1;
}

int ws_freq_channel(int mhz) {
    if (mhz == 2484) return 14;
    if (mhz >= 2412 && mhz <= 2472 && (mhz - 2407) % 5 == 0) return (mhz - 2407) / 5;
    if (mhz >= 5160 && mhz <= 5885 && mhz % 5 == 0) return (mhz - 5000) / 5;
    return 0;
}

std::string ws_mac_text(const uint8_t mac[6]) {
    char buf[20];
    std::snprintf(buf, sizeof buf, "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return buf;
}

// Control characters become '?'; bytes that are not proper UTF-8 too. At most 32 bytes come in.
std::string ws_clean_name(const std::string& raw) {
    std::string out;
    const size_t n = raw.size();
    for (size_t i = 0; i < n;) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c < 0x80) {
            out += (c < 0x20 || c == 0x7F) ? '?' : static_cast<char>(c);
            ++i;
            continue;
        }
        const size_t want = (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
        bool ok = want != 0 && i + want <= n && !(want == 2 && c < 0xC2);
        for (size_t k = 1; ok && k < want; ++k) ok = (static_cast<unsigned char>(raw[i + k]) & 0xC0) == 0x80;
        if (ok) {
            out.append(raw, i, want);
            i += want;
        } else {
            out += '?';
            ++i;
        }
    }
    return out;
}

int ws_strength(WsSec s) {
    switch (s) {
        case WsSec::Open: return 0;
        case WsSec::Owe: return 1;
        case WsSec::Wep: return 1;
        case WsSec::Wpa: return 2;
        case WsSec::Wpa2: return 3;
        case WsSec::Wpa2Wpa3: return 4;
        case WsSec::Enterprise: return 4;
        case WsSec::Wpa3: return 5;
        default: return -1;
    }
}

WsSec ws_saved_floor(const std::string& k) {
    if (k.empty() || k == "--" || k == "owe") return WsSec::Open;   // (an OWE network may show an open twin by design)
    if (k == "none" || k == "ieee8021x") return WsSec::Wep;
    if (k == "wpa-psk") return WsSec::Wpa;       // such a profile joins WPA and WPA2
    if (k == "sae") return WsSec::Wpa2Wpa3;      // WPA3, alone or beside WPA2
    if (k.rfind("wpa-eap", 0) == 0) return WsSec::Enterprise;
    return WsSec::Unknown;
}

bool ws_parse_saved(const std::string& text, WsSaved& out) {
    out = WsSaved{};
    bool wifi = false;
    size_t at = 0;
    while (at <= text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(at, end - at);
        at = end + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        const std::string key = line.substr(0, colon);
        std::string val;
        for (size_t i = colon + 1; i < line.size(); ++i) {   // nmcli -t writes "\:" and "\\"
            if (line[i] == '\\' && i + 1 < line.size()) ++i;
            val += line[i];
        }
        if (key == "802-11-wireless.ssid") {
            wifi = !val.empty();
            out.ssid = ws_clean_name(val);
        } else if (key == "802-11-wireless-security.key-mgmt") {
            out.key_mgmt = val == "--" ? "" : val;
        }
    }
    return wifi;
}

// ================================================================== warnings
namespace {

std::string quoted(const std::string& ssid) {
    std::string s = ssid;
    if (s.size() > 18) {
        s.resize(16);
        while (!s.empty() && (static_cast<unsigned char>(s.back()) & 0xC0) == 0x80) s.pop_back();   // not half a letter
        if (!s.empty() && (static_cast<unsigned char>(s.back()) & 0x80)) s.pop_back();
        s += "..";
    }
    return "\"" + s + "\"";
}

bool is_protected(WsSec s) {
    return s == WsSec::Wpa || s == WsSec::Wpa2 || s == WsSec::Wpa2Wpa3 || s == WsSec::Wpa3 || s == WsSec::Enterprise;
}
bool is_passwordless(WsSec s) { return s == WsSec::Open || s == WsSec::Owe || s == WsSec::Wep; }

const char* how_weak(WsSec s) { return s == WsSec::Wep ? "with broken encryption (WEP)" : "with no password"; }

}  // namespace

std::vector<WsWarning> ws_warnings(const std::vector<WsNet>& nets, const std::vector<WsSaved>& saved) {
    std::vector<WsWarning> out;
    char buf[320];

    // (a) one name, protected on one access point and without a password on another. Copies
    // that only differ in how strong the protection is (WPA2 here, WPA2/WPA3 there), in band,
    // channel or maker are ordinary and say nothing.
    std::map<std::string, std::vector<const WsNet*>> by_name;
    for (const WsNet& n : nets)
        if (!n.ssid.empty() && n.beacons >= static_cast<uint32_t>(kWsMinBeacons)) by_name[n.ssid].push_back(&n);
    for (const auto& [name, group] : by_name) {
        const WsNet* strong = nullptr;
        const WsNet* weak = nullptr;
        for (const WsNet* n : group) {
            if (is_protected(n->sec) && (!strong || n->signal > strong->signal)) strong = n;
            if (is_passwordless(n->sec) && (!weak || n->signal > weak->signal)) weak = n;
        }
        if (!strong || !weak) continue;
        WsWarning w;
        w.kind = WsWarnKind::EvilTwin;
        w.title = "Possible evil twin";
        w.ssid = name;
        std::snprintf(buf, sizeof buf,
                      "%s is seen protected (%s, ch %d) and also %s (ch %d). The second may be a copy set up to "
                      "draw devices in. A sign, not proof.",
                      quoted(name).c_str(), ws_sec_tag(strong->sec), strong->channel, how_weak(weak->sec), weak->channel);
        w.text = buf;
        for (const WsNet* n : group)
            if (is_passwordless(n->sec)) w.bssids.push_back(n->bssid);
        out.push_back(std::move(w));
    }

    // (c) many disconnect frames aimed at one network in a short time
    for (const WsNet& n : nets) {
        if (n.deauth_peak < kWsBurstCount) continue;
        WsWarning w;
        w.kind = WsWarnKind::DeauthBurst;
        w.title = "Burst of disconnects";
        w.ssid = n.ssid;
        std::snprintf(buf, sizeof buf,
                      "%d disconnect frames aimed at %s within %d s. That can be someone knocking devices off it; "
                      "a router restarting does it too. A sign, not proof.",
                      n.deauth_peak, n.ssid.empty() ? "a hidden network" : quoted(n.ssid).c_str(),
                      static_cast<int>(kWsBurstWindowMs / 1000));
        w.text = buf;
        w.bssids.push_back(n.bssid);
        out.push_back(std::move(w));
    }

    // (d) a name saved on this device, on the air with weaker protection than it was saved with
    for (const WsSaved& s : saved) {
        const WsSec floor = ws_saved_floor(s.key_mgmt);
        if (s.ssid.empty() || floor == WsSec::Unknown || floor == WsSec::Open) continue;
        const WsNet* worst = nullptr;
        std::vector<std::string> who;
        for (const WsNet& n : nets) {
            if (n.ssid != s.ssid || n.beacons < static_cast<uint32_t>(kWsMinBeacons) || n.sec == WsSec::Unknown) continue;
            const bool weaker = floor == WsSec::Enterprise ? n.sec != WsSec::Enterprise
                                                           : n.sec != WsSec::Enterprise && ws_strength(n.sec) < ws_strength(floor);
            if (!weaker) continue;
            who.push_back(n.bssid);
            if (!worst || ws_strength(n.sec) < ws_strength(worst->sec)) worst = &n;
        }
        if (!worst) continue;
        WsWarning w;
        w.kind = WsWarnKind::WeakerThanSaved;
        w.title = "Weaker than saved";
        w.ssid = s.ssid;
        const char* was = floor == WsSec::Enterprise ? "with a personal sign-in" : floor == WsSec::Wpa2Wpa3 ? "with WPA3"
                          : floor == WsSec::Wep ? "with WEP" : "with a password";
        std::snprintf(buf, sizeof buf,
                      "%s is saved on this device %s, but an access point with that name (ch %d) is %s. "
                      "Don't join it unless you know why. A sign, not proof.",
                      quoted(s.ssid).c_str(), was, worst->channel, ws_sec_tag(worst->sec));
        w.text = buf;
        w.bssids = std::move(who);
        out.push_back(std::move(w));
    }
    return out;
}

// ================================================================== the table
struct WsTable::Impl {
    struct Entry {
        WsNet net;
        std::deque<int64_t> deauths;         // when, within the window
        std::unordered_set<uint64_t> clients; // salted hashes, never the addresses
    };
    std::map<std::array<uint8_t, 6>, Entry> by_bssid;
    uint64_t salt{0};

    static constexpr size_t kMaxEntries = 1024, kMaxClients = 512;

    Entry* entry(const uint8_t mac[6]) {
        if (mac[0] & 1) return nullptr;   // a group address is not an access point
        std::array<uint8_t, 6> key;
        std::memcpy(key.data(), mac, 6);
        auto it = by_bssid.find(key);
        if (it != by_bssid.end()) return &it->second;
        if (by_bssid.size() >= kMaxEntries) return nullptr;
        Entry& e = by_bssid[key];
        e.net.bssid = ws_mac_text(mac);
        return &e;
    }

    uint64_t hash(const uint8_t mac[6]) const {
        uint64_t h = 1469598103934665603ull ^ salt;
        for (int i = 0; i < 6; ++i) h = (h ^ mac[i]) * 1099511628211ull;
        for (int i = 0; i < 8; ++i) h = (h ^ ((salt >> (i * 8)) & 0xFF)) * 1099511628211ull;
        return h;
    }
};

WsTable::WsTable() : d_(std::make_unique<Impl>()) {
    std::random_device rd;
    d_->salt = (static_cast<uint64_t>(rd()) << 32) ^ rd();
}
WsTable::~WsTable() = default;

void WsTable::feed(const WsFrame& f, int64_t now_ms) {
    switch (f.kind) {
        case WsKind::Bad: return;
        case WsKind::Control: counters_.control++; return;
        case WsKind::ProbeReq: counters_.probe_req++; return;
        case WsKind::MgmtOther: counters_.mgmt_other++; return;
        case WsKind::Beacon:
        case WsKind::ProbeResp: {
            if (f.kind == WsKind::Beacon) counters_.beacons++; else counters_.mgmt_other++;
            Impl::Entry* e = d_->entry(f.a3);
            if (!e) return;
            WsNet& n = e->net;
            if (f.kind == WsKind::Beacon) n.hidden = f.hidden;
            if (!f.ssid.empty()) n.ssid = f.ssid;   // (a probe response may tell a hidden network's name)
            if (f.channel) n.channel = f.channel;
            if (f.signal) n.signal = n.signal ? (n.signal * 3 + f.signal) / 4 : f.signal;
            n.info = f.sec;
            n.sec = ws_classify(f.sec);
            n.beacons++;
            n.last_ms = now_ms;
            return;
        }
        case WsKind::Deauth:
        case WsKind::Disassoc: {
            counters_.deauth++;
            if (f.retry) return;   // a resend of one already counted
            Impl::Entry* e = d_->entry(f.a3);
            if (!e) return;
            e->deauths.push_back(now_ms);
            while (!e->deauths.empty() && e->deauths.front() <= now_ms - kWsBurstWindowMs) e->deauths.pop_front();
            if (e->deauths.size() > 4096) e->deauths.pop_front();
            e->net.deauth_peak = std::max(e->net.deauth_peak, static_cast<int>(e->deauths.size()));
            return;
        }
        case WsKind::Data: {
            counters_.data++;
            if (!f.to_ds || f.from_ds || (f.a2[0] & 1)) return;   // only a device talking to its access point
            Impl::Entry* e = d_->entry(f.a1);
            if (!e) return;
            if (e->clients.size() < Impl::kMaxClients) e->clients.insert(d_->hash(f.a2));
            e->net.clients = static_cast<int>(e->clients.size());
            return;
        }
    }
}

std::vector<WsNet> WsTable::nets(int64_t now_ms) const {
    std::vector<WsNet> v;
    for (const auto& [mac, e] : d_->by_bssid) {
        (void)mac;
        if (e.net.beacons == 0 || now_ms - e.net.last_ms > kWsStaleMs) continue;
        v.push_back(e.net);
    }
    std::sort(v.begin(), v.end(), [](const WsNet& a, const WsNet& b) {
        const int sa = a.signal ? a.signal : -200, sb = b.signal ? b.signal : -200;
        return sa != sb ? sa > sb : a.bssid < b.bssid;
    });
    return v;
}

// ================================================================== frames made by hand
namespace {

void put_radiotap(std::vector<uint8_t>& f, int channel, int signal) {
    const int mhz = channel <= 14 ? 2407 + 5 * channel : 5000 + 5 * channel;
    // version, pad, length 13, present: flags | channel | signal
    const uint8_t rt[] = {0, 0, 13, 0, 0x2A, 0, 0, 0, 0x00, 0x00, static_cast<uint8_t>(mhz & 0xFF),
                          static_cast<uint8_t>(mhz >> 8), 0, 0, static_cast<uint8_t>(static_cast<int8_t>(signal))};
    // (flags at 8, a pad byte at 9 so the channel sits on an even offset, signal at 14)
    f.assign(rt, rt + sizeof rt);
    f[2] = static_cast<uint8_t>(f.size());
}

void put_suites(std::vector<uint8_t>& f, const uint8_t oui[3], uint8_t group, std::initializer_list<uint8_t> pairwise,
                std::initializer_list<uint8_t> akms) {
    auto suite = [&](uint8_t t) { f.insert(f.end(), {oui[0], oui[1], oui[2], t}); };
    suite(group);
    f.push_back(static_cast<uint8_t>(pairwise.size()));
    f.push_back(0);
    for (uint8_t t : pairwise) suite(t);
    f.push_back(static_cast<uint8_t>(akms.size()));
    f.push_back(0);
    for (uint8_t t : akms) suite(t);
}

}  // namespace

std::vector<uint8_t> ws_build_header(uint8_t fc0, uint8_t fc1, const uint8_t a1[6], const uint8_t a2[6],
                                     const uint8_t a3[6], int channel, int signal) {
    std::vector<uint8_t> f;
    put_radiotap(f, channel, signal);
    f.insert(f.end(), {fc0, fc1, 0, 0});
    f.insert(f.end(), a1, a1 + 6);
    f.insert(f.end(), a2, a2 + 6);
    f.insert(f.end(), a3, a3 + 6);
    f.insert(f.end(), {0, 0});
    return f;
}

std::vector<uint8_t> ws_build_beacon(const WsBeaconSpec& s) {
    static const uint8_t kAll[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    static const uint8_t kRsn[3] = {0x00, 0x0F, 0xAC}, kMs[3] = {0x00, 0x50, 0xF2};
    std::vector<uint8_t> f = ws_build_header(s.probe_resp ? 0x50 : 0x80, 0, kAll, s.bssid, s.bssid, s.channel, s.signal);
    const bool privacy = s.sec != WsSec::Open;
    f.insert(f.end(), {0, 0, 0, 0, 0, 0, 0, 0, 0x64, 0x00, static_cast<uint8_t>(0x01 | (privacy ? 0x10 : 0)), 0x04});
    const std::string name = s.hidden ? std::string() : s.ssid.substr(0, 32);
    f.push_back(0);
    f.push_back(static_cast<uint8_t>(name.size()));
    f.insert(f.end(), name.begin(), name.end());
    f.insert(f.end(), {1, 4, 0x82, 0x84, 0x8B, 0x96});              // rates
    f.insert(f.end(), {3, 1, static_cast<uint8_t>(s.channel)});     // the channel
    std::vector<uint8_t> rsn;
    switch (s.sec) {
        case WsSec::Wpa2: put_suites(rsn, kRsn, s.wpa1_too ? 2 : 4, s.wpa1_too ? std::initializer_list<uint8_t>{4, 2} : std::initializer_list<uint8_t>{4}, {2}); break;
        case WsSec::Wpa2Wpa3: put_suites(rsn, kRsn, 4, {4}, {2, 8}); break;
        case WsSec::Wpa3: put_suites(rsn, kRsn, 4, {4}, {8}); break;
        case WsSec::Enterprise: put_suites(rsn, kRsn, 4, {4}, {1}); break;
        case WsSec::Owe: put_suites(rsn, kRsn, 4, {4}, {18}); break;
        default: break;
    }
    if (!rsn.empty()) {
        const bool required = s.pmf_required || s.sec == WsSec::Wpa3 || s.sec == WsSec::Owe;
        const bool capable = required || s.pmf_capable || s.sec == WsSec::Wpa2Wpa3;
        f.push_back(48);
        f.push_back(static_cast<uint8_t>(rsn.size() + 4));
        f.insert(f.end(), {1, 0});
        f.insert(f.end(), rsn.begin(), rsn.end());
        f.insert(f.end(), {static_cast<uint8_t>((capable ? 0x80 : 0) | (required ? 0x40 : 0)), 0});
    }
    if (s.sec == WsSec::Wpa || s.wpa1_too) {
        std::vector<uint8_t> w;
        put_suites(w, kMs, 2, {2}, {2});
        f.push_back(221);
        f.push_back(static_cast<uint8_t>(w.size() + 6));
        f.insert(f.end(), {0x00, 0x50, 0xF2, 1, 1, 0});
        f.insert(f.end(), w.begin(), w.end());
    }
    if (s.channel > 14) f.insert(f.end(), {61, 3, static_cast<uint8_t>(s.channel), 0, 0});   // HT operation (cut to its start)
    if (s.wps) f.insert(f.end(), {221, 9, 0x00, 0x50, 0xF2, 4, 0x10, 0x4A, 0x00, 0x01, 0x10});
    return f;
}

}  // namespace velvet

// ================================================================== the backends
#ifdef __EMSCRIPTEN__
#define OPTIC_WIFISCAN_DEMO_ONLY 1
#endif

#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>

namespace velvet {
namespace {

int64_t mono_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void mark_warned(std::vector<WsNet>& nets, const std::vector<WsWarning>& warnings) {
    for (WsNet& n : nets) {
        n.warnings = 0;
        for (const WsWarning& w : warnings)
            if (std::find(w.bssids.begin(), w.bssids.end(), n.bssid) != w.bssids.end()) n.warnings++;
    }
}

const int kAllChannels[] = {1,  2,  3,  4,  5,  6,  7,  8,  9,  10,  11,  12,  13,  36,  40,  44,  48,  52,  56,
                            60, 64, 100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144, 149, 153, 157, 161, 165};

// A made-up neighbourhood, for the page on a PC and for screenshots. It goes through the same
// parser and table as real frames, and has one of each warning.
class DemoWifiScan final : public WifiScan {
public:
    // Idle: only start and stop change it. Listening: the made-up counts move once a second.
    uint32_t generation() override {
        if (phase_ == WsPhase::Idle) return epoch_ << 16;
        const int64_t run = mono_ms() - t0_;
        return (epoch_ << 16) + (run < 700 ? 1u : 2u + static_cast<uint32_t>((run - 700) / 1000));
    }
    WsState state() override {
        WsState s;
        s.gen = generation();
        s.iface = "wlan1";
        if (phase_ == WsPhase::Idle) {
            s.message = message_;
            return s;
        }
        const int64_t now = mono_ms(), run = now - t0_;
        if (run < 700) {
            s.phase = WsPhase::Starting;
            return s;
        }
        tick(now);
        s.phase = WsPhase::Running;
        s.seconds = static_cast<int>((run - 700) / 1000);
        s.channel = kAllChannels[(run / 330) % (sizeof kAllChannels / sizeof kAllChannels[0])];
        s.fps = 148 + static_cast<int>((run / 500) % 7) * 9;
        s.nets = table_->nets(now);
        s.warnings = ws_warnings(s.nets, saved_);
        mark_warned(s.nets, s.warnings);
        s.counters = table_->counters();
        s.channels.assign(std::begin(kAllChannels), std::end(kAllChannels));
        return s;
    }
    void start() override {
        if (phase_ != WsPhase::Idle) return;
        phase_ = WsPhase::Running;
        ++epoch_;
        t0_ = mono_ms();
        fed_ = 0;
        table_ = std::make_unique<WsTable>();
        saved_ = {{"Maple Home", "sae"}, {"Library", "wpa-psk"}, {"eduroam", "wpa-eap"}};
    }
    void stop() override {
        if (phase_ == WsPhase::Idle) return;
        phase_ = WsPhase::Idle;
        ++epoch_;
        message_ = "Stopped. wlan1 is back on Wi-Fi.";
    }

private:
    uint32_t epoch_{1};   // counts the starts and stops
    struct Ap {
        const char* ssid;
        uint8_t mac[6];
        int channel, signal;
        WsSec sec;
        bool hidden, wps, wpa1, pmf;
        int clients, data;   // devices talking to it; data frames a round
    };
    static const std::vector<Ap>& aps() {
        static const std::vector<Ap> v = {
            {"Maple Home", {0xA4, 0x2B, 0xB0, 0x61, 0x3C, 0x10}, 149, -41, WsSec::Wpa2Wpa3, false, false, false, true, 4, 30},
            {"Maple Home", {0xA6, 0x2B, 0xB0, 0x61, 0x3C, 0x11}, 6, -46, WsSec::Wpa2Wpa3, false, false, false, true, 2, 9},
            {"Cafe Luna", {0x02, 0x1A, 0x11, 0xF4, 0x0E, 0x52}, 1, -49, WsSec::Open, false, false, false, false, 1, 3},
            {"Cafe Luna", {0x7C, 0x10, 0xC9, 0x3B, 0x77, 0xA0}, 11, -57, WsSec::Wpa2, false, false, false, false, 5, 14},
            {"TP-Link_4C2A", {0x50, 0xC7, 0xBF, 0x9D, 0x4C, 0x2A}, 6, -54, WsSec::Wpa2, false, true, false, false, 3, 11},
            {"Hsu Family", {0x24, 0x4B, 0xFE, 0x0C, 0x55, 0x38}, 157, -60, WsSec::Wpa3, false, false, false, true, 2, 8},
            {"eduroam", {0x00, 0x3A, 0x7D, 0x21, 0x90, 0x41}, 36, -63, WsSec::Enterprise, false, false, false, true, 9, 22},
            {"Library", {0x12, 0x6F, 0x3F, 0xAA, 0x01, 0x7E}, 11, -66, WsSec::Open, false, false, false, false, 0, 0},
            {"DIRECT-7F-OfficeJet", {0x9E, 0xB6, 0x54, 0x18, 0x7F, 0x02}, 6, -69, WsSec::Wpa2, false, true, false, false, 0, 0},
            {"City Free Wi-Fi", {0x70, 0x3A, 0x0E, 0x5D, 0x20, 0xC0}, 1, -72, WsSec::Open, false, false, false, false, 6, 10},
            {"", {0x34, 0x97, 0xF6, 0x80, 0x12, 0x99}, 3, -75, WsSec::Wpa2, true, false, false, false, 1, 2},
            {"Station Guest", {0x70, 0x3A, 0x0E, 0x5D, 0x21, 0xC4}, 44, -78, WsSec::Owe, false, false, false, true, 1, 2},
            {"Retro-Net", {0x00, 0x1D, 0x7E, 0x44, 0x09, 0xB3}, 13, -81, WsSec::Wpa, false, false, false, false, 1, 1},
            {"dlink-2008", {0x00, 0x1E, 0x58, 0x71, 0x30, 0x0D}, 9, -84, WsSec::Wep, false, false, false, false, 0, 0},
            {"Chen 2.4G", {0xD8, 0x07, 0xB6, 0x2F, 0x60, 0x18}, 11, -87, WsSec::Wpa2, false, false, true, false, 1, 1},
        };
        return v;
    }

    // One "round" is one visit of the adapter to every channel.
    void tick(int64_t now) {
        const int64_t rounds = 3 + (now - t0_ - 700) / 1500;
        static const uint8_t kAny[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
        for (; fed_ < rounds; ++fed_) {
            WsFrame f;
            for (const Ap& a : aps()) {
                WsBeaconSpec b;
                b.ssid = a.ssid;
                std::memcpy(b.bssid, a.mac, 6);
                b.channel = a.channel;
                b.signal = a.signal + static_cast<int>((fed_ * 7 + a.mac[5]) % 3) - 1;
                b.sec = a.sec;
                b.hidden = a.hidden;
                b.wps = a.wps;
                b.wpa1_too = a.wpa1;
                b.pmf_capable = a.pmf;
                const std::vector<uint8_t> raw = ws_build_beacon(b);
                if (ws_parse(raw.data(), raw.size(), f))
                    for (int i = 0; i < 2; ++i) table_->feed(f, now);
                for (int d = 0; d < a.data; ++d) {
                    uint8_t sta[6] = {0x02, 0x00, a.mac[4], a.mac[5], 0x00, static_cast<uint8_t>(d % std::max(1, a.clients))};
                    const std::vector<uint8_t> h = ws_build_header(0x88, 0x41, a.mac, sta, a.mac, a.channel, -60);
                    if (a.clients && ws_parse(h.data(), h.size(), f)) table_->feed(f, now);
                }
            }
            const Ap& hit = aps()[4];   // the burst: once, early on
            const std::vector<uint8_t> de = ws_build_header(0xC0, 0, kAny, hit.mac, hit.mac, hit.channel, -52);
            if (ws_parse(de.data(), de.size(), f))
                for (int i = 0; i < (fed_ == 1 ? 34 : fed_ % 9 == 8 ? 1 : 0); ++i) table_->feed(f, now);
            const std::vector<uint8_t> pr = ws_build_header(0x40, 0, kAny, kAny, kAny, 6, -70);
            if (ws_parse(pr.data(), pr.size(), f))
                for (int i = 0; i < 6; ++i) table_->feed(f, now);
            const std::vector<uint8_t> ac = ws_build_header(0xD0, 0, kAny, kAny, kAny, 6, -70);
            if (ws_parse(ac.data(), ac.size(), f))
                for (int i = 0; i < 3; ++i) table_->feed(f, now);
            table_->add_control(171);
        }
    }

    WsPhase phase_{WsPhase::Idle};
    int64_t t0_{0}, fed_{0};
    std::string message_;
    std::unique_ptr<WsTable> table_;
    std::vector<WsSaved> saved_;
};

}  // namespace
}  // namespace velvet

#ifdef OPTIC_WIFISCAN_DEMO_ONLY

namespace velvet {
std::unique_ptr<WifiScan> make_wifiscan() { return std::make_unique<DemoWifiScan>(); }
}  // namespace velvet

#else

#include <cerrno>
#include <climits>
#include <csignal>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace velvet {
namespace {

constexpr const char* kHelperName = "optic-cardputerzero-wifiscan";
constexpr const char* kMonName = "optmon0";   // the helper's listening interface (see src/tools/optic-wifiscan.c)

bool exists(const std::string& p) { return access(p.c_str(), F_OK) == 0; }

std::string real_path(const std::string& p) {
    char buf[PATH_MAX];
    return realpath(p.c_str(), buf) ? std::string(buf) : std::string();
}

// The first Wi-Fi interface on the USB bus: the built-in radio is never a candidate.
std::string find_usb_wifi() {
    std::vector<std::string> names;
    if (DIR* d = opendir("/sys/class/net")) {
        while (dirent* e = readdir(d)) {
            const std::string n = e->d_name;
            if (n.empty() || n[0] == '.' || n == kMonName) continue;
            const std::string base = "/sys/class/net/" + n;
            if (!exists(base + "/phy80211")) continue;
            const std::string bus = real_path(base + "/device/subsystem");
            if (bus.size() >= 4 && bus.compare(bus.size() - 4, 4, "/usb") == 0) names.push_back(n);
        }
        closedir(d);
    }
    std::sort(names.begin(), names.end());
    return names.empty() ? std::string() : names.front();
}

bool iface_is_monitor(const std::string& ifn) {
    char buf[16] = {0};
    if (FILE* f = std::fopen(("/sys/class/net/" + ifn + "/type").c_str(), "r")) {
        const bool got = std::fgets(buf, sizeof buf, f) != nullptr;
        std::fclose(f);
        return got && std::atoi(buf) == 803;
    }
    return false;
}

bool left_listening(const std::string& ifn) {
    return exists(std::string("/sys/class/net/") + kMonName) || (!ifn.empty() && iface_is_monitor(ifn));
}

std::string find_helper() {
    std::vector<std::string> places;
    const std::string self = real_path("/proc/self/exe");
    const size_t slash = self.rfind('/');
    if (slash != std::string::npos) places.push_back(self.substr(0, slash + 1) + kHelperName);
    places.push_back(std::string("/usr/bin/") + kHelperName);
    places.push_back(std::string("/usr/local/bin/") + kHelperName);
    for (const std::string& p : places)
        if (access(p.c_str(), X_OK) == 0) return p;
    return {};
}

// Runs a program (no shell), returns its exit code (-1 if it did not run) and what it printed.
int run(const std::vector<std::string>& argv, std::string* out = nullptr) {
    int fds[2];
    if (pipe(fds) != 0) return -1;
    const pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return -1;
    }
    if (pid == 0) {
        const int nul = open("/dev/null", O_RDWR);
        dup2(nul, 0);
        dup2(fds[1], 1);
        dup2(nul, 2);
        for (int fd = 3; fd < 256; ++fd) close(fd);
        std::vector<char*> a;
        for (const std::string& s : argv) a.push_back(const_cast<char*>(s.c_str()));
        a.push_back(nullptr);
        execvp(a[0], a.data());
        _exit(127);
    }
    close(fds[1]);
    char buf[1024];
    ssize_t n;
    while ((n = read(fds[0], buf, sizeof buf)) > 0)
        if (out && out->size() < 65536) out->append(buf, static_cast<size_t>(n));
    close(fds[0]);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

// The Wi-Fi networks saved on this device: names and the kind of protection. No secrets are
// asked for (nmcli gives none without --show-secrets).
std::vector<WsSaved> load_saved() {
    std::vector<WsSaved> v;
    std::string list;
    if (run({"nmcli", "-t", "-f", "UUID,TYPE", "connection", "show"}, &list) != 0) return v;
    size_t at = 0;
    while (at < list.size() && v.size() < 64) {
        size_t end = list.find('\n', at);
        if (end == std::string::npos) end = list.size();
        const std::string line = list.substr(at, end - at);
        at = end + 1;
        const size_t colon = line.find(':');
        if (colon == std::string::npos || line.compare(colon + 1, std::string::npos, "802-11-wireless") != 0) continue;
        std::string one;
        WsSaved s;
        if (run({"nmcli", "-t", "-f", "802-11-wireless.ssid,802-11-wireless-security.key-mgmt", "connection", "show", "uuid",
                 line.substr(0, colon)}, &one) == 0 && ws_parse_saved(one, s))
            v.push_back(s);
    }
    return v;
}

class LinuxWifiScan final : public WifiScan {
public:
    LinuxWifiScan() {
        st_.iface = find_usb_wifi();
        // a run that was killed may have left the adapter listening: put it back, quietly
        if (left_listening(st_.iface) && !st_.iface.empty()) launch(true);
    }
    ~LinuxWifiScan() override {
        stop_ = true;
        if (th_.joinable()) th_.join();
    }

    WsState state() override {
        std::lock_guard<std::mutex> lk(mu_);
        look();
        return st_;
    }
    uint32_t generation() override {
        std::lock_guard<std::mutex> lk(mu_);
        look();
        return st_.gen;
    }

    void start() override {
        if (running_) return;
        launch(false);
    }

    void stop() override {
        stop_ = true;
        std::lock_guard<std::mutex> lk(mu_);
        if (st_.phase == WsPhase::Running || st_.phase == WsPhase::Starting) st_.phase = WsPhase::Stopping;
        ++st_.gen;
    }

private:
    // With mu_ held, while nothing listens: is the adapter (still) there? Every two seconds.
    void look() {
        if (running_) return;
        const int64_t now = mono_ms();
        if (now - looked_ <= 2000) return;
        looked_ = now;
        std::string iface = find_usb_wifi();
        if (iface != st_.iface) {
            st_.iface = std::move(iface);
            ++st_.gen;
        }
    }
    void launch(bool only_restore) {
        if (th_.joinable()) th_.join();
        stop_ = false;
        running_ = true;
        {
            std::lock_guard<std::mutex> lk(mu_);
            const std::string iface = st_.iface;
            const uint32_t gen = st_.gen;
            st_ = WsState{};
            st_.gen = gen + 1;
            st_.iface = iface;
            if (!only_restore) st_.phase = WsPhase::Starting;
        }
        th_ = std::thread([this, only_restore] {
            if (only_restore) restore(find_helper(), find_usb_wifi());
            else work();
            running_ = false;
        });
    }

    void finish(WsPhase phase, const std::string& message) {
        std::lock_guard<std::mutex> lk(mu_);
        st_.phase = phase;
        st_.message = message;
        ++st_.gen;
    }

    std::vector<std::string> as_root(const std::string& helper, std::initializer_list<std::string> args) {
        std::vector<std::string> v;
        if (geteuid() != 0) v = {"sudo", "-n"};
        v.push_back(helper);
        v.insert(v.end(), args);
        return v;
    }

    void restore(const std::string& helper, const std::string& iface) {
        if (helper.empty() || iface.empty() || !left_listening(iface)) return;
        run(as_root(helper, {"restore", iface}));
    }

    void work() {
        const std::string iface = find_usb_wifi();
        {
            std::lock_guard<std::mutex> lk(mu_);
            st_.iface = iface;
            ++st_.gen;
        }
        if (iface.empty()) return finish(WsPhase::NoAdapter, "No USB Wi-Fi adapter is plugged in.");
        const std::string helper = find_helper();
        if (helper.empty()) return finish(WsPhase::Failed, "The capture helper (optic-cardputerzero-wifiscan) is not installed.");
        if (run(as_root(helper, {"check"})) != 0) {
            const bool on_path = helper == std::string("/usr/bin/") + kHelperName;
            return finish(WsPhase::NeedAdmin, "sudo " + (on_path ? std::string(kHelperName) : helper) + " --allow");
        }
        const std::vector<WsSaved> saved = load_saved();
        if (stop_) return finish(WsPhase::Idle, "");

        int to_helper[2], from_helper[2];
        if (pipe(to_helper) != 0) return finish(WsPhase::Failed, "Could not start the capture helper.");
        if (pipe(from_helper) != 0) {
            close(to_helper[0]);
            close(to_helper[1]);
            return finish(WsPhase::Failed, "Could not start the capture helper.");
        }
        const std::vector<std::string> argv = as_root(helper, {"run", iface});
        const pid_t pid = fork();
        if (pid < 0) {
            for (int fd : {to_helper[0], to_helper[1], from_helper[0], from_helper[1]}) close(fd);
            return finish(WsPhase::Failed, "Could not start the capture helper.");
        }
        if (pid == 0) {
            const int nul = open("/dev/null", O_RDWR);
            dup2(to_helper[0], 0);
            dup2(from_helper[1], 1);
            dup2(nul, 2);
            for (int fd = 3; fd < 256; ++fd) close(fd);
            std::vector<char*> a;
            for (const std::string& s : argv) a.push_back(const_cast<char*>(s.c_str()));
            a.push_back(nullptr);
            execvp(a[0], a.data());
            _exit(127);
        }
        close(to_helper[0]);
        close(from_helper[1]);
        int hold = to_helper[1];   // the helper stops when this closes (also if this app dies)
        const int in = from_helper[0];
        fcntl(hold, F_SETFD, FD_CLOEXEC);
        fcntl(in, F_SETFD, FD_CLOEXEC);

        WsTable table;
        std::vector<uint8_t> buf;
        std::vector<int> channels;
        std::string error;
        bool listening = false, restored = false;
        int channel = 0;
        int64_t t_listen = 0, publish_at = 0, stop_at = 0, fps_at = mono_ms();
        uint64_t frames = 0, fps_frames = 0;
        int fps = 0, signals = 0;
        WsFrame f;

        for (;;) {
            const int64_t now = mono_ms();
            if (stop_ && hold >= 0) {   // let go: the helper puts the adapter back and ends
                close(hold);
                hold = -1;
                stop_at = now;
            }
            if (hold < 0 && now - stop_at > 15000 && signals == 0) {   // it does not end: ask harder
                kill(pid, SIGTERM);
                signals = 1;
            }
            if (hold < 0 && now - stop_at > 20000) break;
            pollfd p{in, POLLIN, 0};
            const int pr = poll(&p, 1, 200);
            if (pr > 0) {
                uint8_t chunk[16384];
                const ssize_t n = read(in, chunk, sizeof chunk);
                if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN)) break;   // the helper ended
                if (n > 0) buf.insert(buf.end(), chunk, chunk + n);
            } else if (pr < 0 && errno != EINTR) {
                break;
            }
            size_t at = 0;
            while (at + 3 <= buf.size()) {
                const char kind = static_cast<char>(buf[at]);
                const size_t len = buf[at + 1] | (static_cast<size_t>(buf[at + 2]) << 8);
                if (at + 3 + len > buf.size()) break;
                const uint8_t* d = buf.data() + at + 3;
                at += 3 + len;
                if (kind == 'F') {
                    ++frames;
                    if (ws_parse(d, len, f)) table.feed(f, now);
                } else if (kind == 'K' && len >= 4) {
                    const uint32_t c = d[0] | (d[1] << 8) | (d[2] << 16) | (static_cast<uint32_t>(d[3]) << 24);
                    table.add_control(c);
                    frames += c;
                } else if (kind == 'C' && len >= 2) {
                    channel = d[0] | (d[1] << 8);
                    if (std::find(channels.begin(), channels.end(), channel) == channels.end()) channels.push_back(channel);
                } else if (kind == 'S') {
                    const std::string word(reinterpret_cast<const char*>(d), len);
                    if (word == "monitor") {
                        listening = true;
                        t_listen = now;
                    } else if (word == "restored") {
                        restored = true;
                    }
                } else if (kind == 'E') {
                    error.assign(reinterpret_cast<const char*>(d), len);
                }
            }
            buf.erase(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(at));
            if (buf.size() > (1u << 20)) buf.clear();   // not records: drop it

            if (now - fps_at >= 2000) {
                fps = static_cast<int>((frames - fps_frames) * 1000 / static_cast<uint64_t>(now - fps_at));
                fps_frames = frames;
                fps_at = now;
            }
            if (now >= publish_at) {
                publish_at = now + 500;
                std::vector<WsNet> nets = table.nets(now);
                std::vector<WsWarning> warnings = ws_warnings(nets, saved);
                mark_warned(nets, warnings);
                std::vector<int> sorted = channels;
                std::sort(sorted.begin(), sorted.end());
                std::lock_guard<std::mutex> lk(mu_);
                if (hold < 0) st_.phase = WsPhase::Stopping;
                else if (listening) st_.phase = WsPhase::Running;
                st_.channel = channel;
                st_.seconds = listening ? static_cast<int>((now - t_listen) / 1000) : 0;
                st_.fps = fps;
                st_.nets = std::move(nets);
                st_.warnings = std::move(warnings);
                st_.counters = table.counters();
                st_.channels = std::move(sorted);
                ++st_.gen;
            }
        }
        if (hold >= 0) close(hold);
        close(in);
        int status = 0;
        for (int i = 0; i < 60; ++i) {   // (sudo passes a TERM on to the helper)
            if (waitpid(pid, &status, WNOHANG) != 0) break;
            if (i == 20) kill(pid, SIGTERM);
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (!restored) restore(helper, iface);
        const bool back = !left_listening(iface);
        if (!back) return finish(WsPhase::Failed, iface + " is still listening. Unplug the adapter and plug it in again.");
        if (!stop_)   // it ended by itself, or never got going
            return finish(WsPhase::Failed, error.empty() ? "The capture helper stopped." : "Stopped: " + error + ".");
        finish(WsPhase::Idle, listening ? "Stopped. " + iface + " is back on Wi-Fi." : "");
    }

    std::mutex mu_;
    WsState st_;
    std::thread th_;
    std::atomic<bool> stop_{false}, running_{false};
    int64_t looked_{0};
};

}  // namespace

std::unique_ptr<WifiScan> make_wifiscan() {
    // OPTIC_WIFISCAN_DEMO=1: the demo, always. On a PC it is the demo unless OPTIC_WIFISCAN_DEMO=0
    // (a PC's own Wi-Fi is not something to switch around by opening a page).
    const char* d = std::getenv("OPTIC_WIFISCAN_DEMO");
    if (d && *d == '1') return std::make_unique<DemoWifiScan>();
#if defined(USE_DESKTOP) && USE_DESKTOP
    if (!(d && *d == '0')) return std::make_unique<DemoWifiScan>();
#endif
    return std::make_unique<LinuxWifiScan>();
}

}  // namespace velvet

#endif

// ================================================================== self-test
#ifdef OPTIC_WIFISCAN_SELFTEST_MAIN
#include <thread>

namespace {
using namespace velvet;
int g_pass = 0, g_fail = 0;
void check(bool ok, const char* what, int line) {
    if (ok) ++g_pass;
    else {
        ++g_fail;
        std::printf("FAIL line %d: %s\n", line, what);
    }
}
#define CHECK(x) check((x), #x, __LINE__)

const uint8_t kMacA[6] = {0xA4, 0x2B, 0xB0, 0x11, 0x22, 0x33}, kMacB[6] = {0x02, 0x1A, 0x11, 0x44, 0x55, 0x66};
const uint8_t kMacC[6] = {0x7C, 0x10, 0xC9, 0x01, 0x02, 0x03}, kAny[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

WsBeaconSpec spec(const char* ssid, const uint8_t mac[6], int ch, WsSec sec, int signal = -60) {
    WsBeaconSpec b;
    b.ssid = ssid;
    std::memcpy(b.bssid, mac, 6);
    b.channel = ch;
    b.sec = sec;
    b.signal = signal;
    return b;
}

WsFrame parsed(const std::vector<uint8_t>& raw) {
    WsFrame f;
    ws_parse(raw.data(), raw.size(), f);
    return f;
}

WsNet net(const char* ssid, const char* bssid, int ch, WsSec sec, int signal = -60, uint32_t beacons = 10) {
    WsNet n;
    n.ssid = ssid;
    n.bssid = bssid;
    n.channel = ch;
    n.sec = sec;
    n.signal = signal;
    n.beacons = beacons;
    return n;
}

bool has(const std::vector<WsWarning>& w, WsWarnKind k) {
    return std::any_of(w.begin(), w.end(), [k](const WsWarning& x) { return x.kind == k; });
}

void test_radiotap() {
    // TSFT (8 bytes, aligned to 8) + flags + rate + channel + signal
    std::vector<uint8_t> f = {0, 0, 0, 0, 0x2F, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 0x00, 0x0C, 0x85, 0x09, 0xA0, 0x00, 0xC8, 0};
    f[2] = static_cast<uint8_t>(f.size());
    const std::vector<uint8_t> body = ws_build_header(0xC0, 0x08, kAny, kMacA, kMacA, 6, -50);
    f.insert(f.end(), body.begin() + 15, body.end());
    WsFrame w;
    CHECK(ws_parse(f.data(), f.size(), w));
    CHECK(w.kind == WsKind::Deauth && w.retry);
    CHECK(w.freq == 2437 && w.signal == -56 && w.channel == 6);
    // two "present" words (the second is skipped), then flags + signal
    std::vector<uint8_t> g = {0, 0, 0, 0, 0x22, 0, 0, 0x80, 0, 0, 0, 0, 0x00, 0xB5};
    g[2] = static_cast<uint8_t>(g.size());
    g.insert(g.end(), body.begin() + 15, body.end());
    CHECK(ws_parse(g.data(), g.size(), w) && w.signal == -75 && w.freq == 0 && w.channel == 0);
    // a frame the radio marked as damaged is not believed
    std::vector<uint8_t> bad = ws_build_beacon(spec("Net", kMacA, 6, WsSec::Wpa2));
    bad[8] = 0x40;
    CHECK(!ws_parse(bad.data(), bad.size(), w));
    // a checksum at the end is not read as an element
    std::vector<uint8_t> fcs = ws_build_beacon(spec("Net", kMacA, 6, WsSec::Open));
    fcs[8] = 0x10;
    fcs.insert(fcs.end(), {48, 2, 1, 0});   // would read as an RSN element
    CHECK(ws_parse(fcs.data(), fcs.size(), w) && !w.sec.rsn && ws_classify(w.sec) == WsSec::Open);
    // ... and a header-only frame with that flag still reads
    std::vector<uint8_t> cut = ws_build_header(0x88, 0x01, kMacA, kMacB, kMacA, 6, -50);
    cut[8] = 0x10;
    CHECK(ws_parse(cut.data(), cut.size(), w) && w.kind == WsKind::Data && w.to_ds);
    // not radiotap
    std::vector<uint8_t> v1 = body;
    v1[0] = 1;
    CHECK(!ws_parse(v1.data(), v1.size(), w));
    std::vector<uint8_t> len = body;
    len[2] = 200;
    CHECK(!ws_parse(len.data(), len.size(), w));
    CHECK(!ws_parse(nullptr, 0, w));
    CHECK(!ws_parse(body.data(), 7, w));
}

void test_kinds() {
    struct { uint8_t fc0; WsKind kind; } const cases[] = {
        {0x80, WsKind::Beacon}, {0x50, WsKind::ProbeResp}, {0x40, WsKind::ProbeReq}, {0xC0, WsKind::Deauth},
        {0xA0, WsKind::Disassoc}, {0xB0, WsKind::MgmtOther}, {0xD0, WsKind::MgmtOther}, {0x00, WsKind::MgmtOther},
        {0xD4, WsKind::Control}, {0xB4, WsKind::Control}, {0x08, WsKind::Data}, {0x88, WsKind::Data}, {0x48, WsKind::Data}};
    for (const auto& c : cases) {
        const std::vector<uint8_t> raw = ws_build_header(c.fc0, 0, kMacA, kMacB, kMacC, 36, -61);
        const WsFrame f = parsed(raw);
        CHECK(f.kind == c.kind);
        CHECK(f.signal == -61 && f.freq == 5180);
    }
    const WsFrame f = parsed(ws_build_header(0x08, 0x02, kMacA, kMacB, kMacC, 1, -40));
    CHECK(f.from_ds && !f.to_ds && std::memcmp(f.a1, kMacA, 6) == 0 && std::memcmp(f.a2, kMacB, 6) == 0 && std::memcmp(f.a3, kMacC, 6) == 0);
    std::vector<uint8_t> ack = ws_build_header(0xD4, 0, kMacA, kMacB, kMacC, 1, -40);
    ack.resize(15 + 10);   // an ACK is 10 bytes
    CHECK(parsed(ack).kind == WsKind::Control);
    std::vector<uint8_t> v = ws_build_header(0x81, 0, kMacA, kMacB, kMacC, 1, -40);   // protocol version 1
    WsFrame w;
    CHECK(!ws_parse(v.data(), v.size(), w));
}

void test_beacons() {
    struct { WsSec sec; const char* tag; } const kinds[] = {
        {WsSec::Open, "Open"}, {WsSec::Wep, "WEP"}, {WsSec::Wpa, "WPA"}, {WsSec::Wpa2, "WPA2"}, {WsSec::Wpa2Wpa3, "WPA2/3"},
        {WsSec::Wpa3, "WPA3"}, {WsSec::Enterprise, "802.1X"}, {WsSec::Owe, "OWE"}};
    for (const auto& k : kinds) {
        const WsFrame f = parsed(ws_build_beacon(spec("Some Net", kMacA, 11, k.sec, -48)));
        CHECK(f.kind == WsKind::Beacon);
        CHECK(ws_classify(f.sec) == k.sec);
        CHECK(std::string(ws_sec_tag(ws_classify(f.sec))) == k.tag);
        CHECK(f.ssid == "Some Net" && !f.hidden && f.channel == 11 && f.signal == -48);
        CHECK(std::memcmp(f.a3, kMacA, 6) == 0);
        CHECK(!f.sec.wps);
    }
    WsFrame f = parsed(ws_build_beacon(spec("x", kMacA, 6, WsSec::Wpa2)));
    CHECK(f.sec.rsn && f.sec.psk && f.sec.ccmp && !f.sec.tkip && !f.sec.sae && !f.sec.pmf_capable && !f.sec.pmf_required);
    f = parsed(ws_build_beacon(spec("x", kMacA, 6, WsSec::Wpa)));
    CHECK(!f.sec.rsn && f.sec.wpa1 && f.sec.tkip && f.sec.psk && f.sec.privacy);
    f = parsed(ws_build_beacon(spec("x", kMacA, 6, WsSec::Wpa3)));
    CHECK(f.sec.sae && !f.sec.psk && f.sec.pmf_required && f.sec.pmf_capable);
    f = parsed(ws_build_beacon(spec("x", kMacA, 6, WsSec::Wpa2Wpa3)));
    CHECK(f.sec.sae && f.sec.psk && f.sec.pmf_capable && !f.sec.pmf_required);
    f = parsed(ws_build_beacon(spec("x", kMacA, 6, WsSec::Owe)));
    CHECK(f.sec.owe && f.sec.privacy && !f.sec.psk);
    f = parsed(ws_build_beacon(spec("x", kMacA, 6, WsSec::Enterprise)));
    CHECK(f.sec.eap && !f.sec.psk);
    f = parsed(ws_build_beacon(spec("x", kMacA, 6, WsSec::Wep)));
    CHECK(f.sec.privacy && !f.sec.rsn && !f.sec.wpa1);

    WsBeaconSpec b = spec("x", kMacA, 6, WsSec::Wpa2);
    b.wps = true;
    b.pmf_capable = true;
    f = parsed(ws_build_beacon(b));
    CHECK(f.sec.wps && f.sec.pmf_capable && !f.sec.pmf_required);
    b.pmf_required = true;
    CHECK(parsed(ws_build_beacon(b)).sec.pmf_required);
    b = spec("x", kMacA, 6, WsSec::Wpa2);
    b.wpa1_too = true;
    f = parsed(ws_build_beacon(b));
    CHECK(f.sec.rsn && f.sec.wpa1 && f.sec.tkip && f.sec.ccmp && ws_classify(f.sec) == WsSec::Wpa2);

    // hidden: an empty name, or one of zero bytes
    b = spec("Secret", kMacA, 6, WsSec::Wpa2);
    b.hidden = true;
    f = parsed(ws_build_beacon(b));
    CHECK(f.hidden && f.ssid.empty());
    std::vector<uint8_t> z = ws_build_beacon(spec("abcd", kMacA, 6, WsSec::Wpa2));
    for (size_t i = 0; i + 4 <= z.size(); ++i)
        if (std::memcmp(z.data() + i, "abcd", 4) == 0) std::memset(z.data() + i, 0, 4);
    f = parsed(z);
    CHECK(f.hidden && f.ssid.empty() && ws_classify(f.sec) == WsSec::Wpa2);
    // a probe response reads the same
    b = spec("Answer", kMacB, 44, WsSec::Wpa3);
    b.probe_resp = true;
    f = parsed(ws_build_beacon(b));
    CHECK(f.kind == WsKind::ProbeResp && f.ssid == "Answer" && f.channel == 44 && ws_classify(f.sec) == WsSec::Wpa3);
    // the channel: from the beacon itself; without that from the HT element; without that from the radio
    std::vector<uint8_t> c = ws_build_beacon(spec("ch", kMacA, 149, WsSec::Open));
    CHECK(parsed(c).channel == 149);
    for (size_t i = 15 + 36; i + 3 <= c.size(); ++i)
        if (c[i] == 3 && c[i + 1] == 1 && c[i + 2] == 149) { c[i] = 200; break; }   // the channel element becomes an unknown one
    CHECK(parsed(c).channel == 149);
    for (size_t i = 15 + 36; i + 3 <= c.size(); ++i)
        if (c[i] == 61 && c[i + 1] == 3) { c[i] = 201; break; }
    c[10] = 0x3C; c[11] = 0x14;   // the radio says 5180 MHz
    CHECK(parsed(c).channel == 36);
    // odd names
    CHECK(ws_clean_name("ok name") == "ok name");
    CHECK(ws_clean_name(std::string("a\x01" "b\x7F", 4)) == "a?b?");
    CHECK(ws_clean_name("caf\xC3\xA9") == "caf\xC3\xA9");
    CHECK(ws_clean_name("bad\xC3") == "bad?");
    CHECK(ws_clean_name("\xFF\xFE") == "??");
    CHECK(ws_clean_name("\xE5\xAE\xB6") == "\xE5\xAE\xB6");
}

// Cut everywhere, and nonsense: reading must not go past the end or crash (run it under
// -fsanitize=address,undefined to be sure), and must still tell a kind or say no.
void test_malformed() {
    WsBeaconSpec b = spec("Fuzz me", kMacA, 6, WsSec::Wpa2Wpa3);
    b.wps = true;
    b.wpa1_too = true;
    const std::vector<uint8_t> good = ws_build_beacon(b);
    int ok = 0;
    for (size_t n = 0; n <= good.size(); ++n) {
        std::vector<uint8_t> cut(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(n));   // exact size: the sanitizer sees an overrun
        WsFrame f;
        if (ws_parse(cut.data(), cut.size(), f)) ++ok;
    }
    CHECK(ok > 0);
    // element lengths that point past the end
    std::vector<uint8_t> lie = good;
    for (size_t i = 15 + 36; i + 2 <= lie.size(); i += 2 + good[i + 1]) lie[i + 1] = 255;
    WsFrame f;
    CHECK(ws_parse(lie.data(), lie.size(), f) && f.kind == WsKind::Beacon);
    // suite counts that promise more than there is
    std::vector<uint8_t> rsn = ws_build_beacon(spec("n", kMacA, 6, WsSec::Wpa2));
    for (size_t i = 15 + 36; i + 2 <= rsn.size(); i += 2 + rsn[i + 1])
        if (rsn[i] == 48) { rsn[i + 8] = 0xFF; rsn[i + 9] = 0xFF; }
    CHECK(ws_parse(rsn.data(), rsn.size(), f) && f.sec.rsn);
    // an RSN element with nothing in it
    std::vector<uint8_t> empty = ws_build_beacon(spec("n", kMacA, 6, WsSec::Open));
    empty.insert(empty.end(), {48, 0});
    CHECK(ws_parse(empty.data(), empty.size(), f) && f.sec.rsn && ws_classify(f.sec) == WsSec::Unknown);

    uint32_t x = 0x12345678;
    auto rnd = [&x] {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        return x;
    };
    int parsed_n = 0;
    for (int i = 0; i < 30000; ++i) {   // valid frames with bytes changed and the end cut
        std::vector<uint8_t> m = good;
        const int flips = 1 + static_cast<int>(rnd() % 6);
        for (int k = 0; k < flips; ++k) m[rnd() % m.size()] = static_cast<uint8_t>(rnd());
        m.resize(rnd() % (m.size() + 1));
        std::vector<uint8_t> exact(m);
        exact.shrink_to_fit();
        if (ws_parse(exact.data(), exact.size(), f)) {
            ++parsed_n;
            (void)ws_classify(f.sec);
            WsNet n;
            n.sec = ws_classify(f.sec);
            n.info = f.sec;
            (void)ws_verdict(n);
        }
    }
    for (int i = 0; i < 30000; ++i) {   // pure noise
        std::vector<uint8_t> m(rnd() % 200);
        for (auto& c : m) c = static_cast<uint8_t>(rnd());
        if (!m.empty() && (rnd() & 1)) m[0] = 0;
        if (m.size() > 3 && (rnd() & 1)) { m[2] = static_cast<uint8_t>(8 + rnd() % 24); m[3] = 0; }
        if (ws_parse(m.data(), m.size(), f)) ++parsed_n;
    }
    CHECK(parsed_n > 0);
    WsTable t;   // and the table takes whatever comes
    for (int i = 0; i < 5000; ++i) {
        std::vector<uint8_t> m = good;
        for (int k = 0; k < 4; ++k) m[15 + rnd() % (m.size() - 15)] = static_cast<uint8_t>(rnd());
        if (ws_parse(m.data(), m.size(), f)) t.feed(f, i);
    }
    CHECK(t.nets(5000).size() <= 1024);
}

void test_classify() {
    WsSecInfo s;
    CHECK(ws_classify(s) == WsSec::Open);
    s.privacy = true;
    CHECK(ws_classify(s) == WsSec::Wep);
    s.wpa1 = true;
    CHECK(ws_classify(s) == WsSec::Wpa);
    s.eap = true;
    CHECK(ws_classify(s) == WsSec::Enterprise);
    s = WsSecInfo{};
    s.rsn = true;
    CHECK(ws_classify(s) == WsSec::Unknown);
    s.psk = true;
    CHECK(ws_classify(s) == WsSec::Wpa2);
    s.sae = true;
    CHECK(ws_classify(s) == WsSec::Wpa2Wpa3);
    s.psk = false;
    CHECK(ws_classify(s) == WsSec::Wpa3);
    s.eap = true;
    CHECK(ws_classify(s) == WsSec::Enterprise);
    s = WsSecInfo{};
    s.rsn = s.owe = true;
    CHECK(ws_classify(s) == WsSec::Owe);

    CHECK(ws_bars(-40) == 4 && ws_bars(-60) == 3 && ws_bars(-70) == 2 && ws_bars(-90) == 1 && ws_bars(0) == 1);
    CHECK(ws_freq_channel(2412) == 1 && ws_freq_channel(2472) == 13 && ws_freq_channel(2484) == 14);
    CHECK(ws_freq_channel(5180) == 36 && ws_freq_channel(5825) == 165 && ws_freq_channel(900) == 0 && ws_freq_channel(2413) == 0);
    CHECK(ws_mac_text(kMacA) == "a4:2b:b0:11:22:33");
}

void test_verdicts() {
    auto v = [](WsSec sec, bool wps = false, bool wpa1 = false) {
        WsNet n;
        n.sec = sec;
        n.info.wps = wps;
        n.info.wpa1 = wpa1;
        return ws_verdict(n);
    };
    CHECK(v(WsSec::Open).rfind("No password: anyone nearby", 0) == 0);
    CHECK(v(WsSec::Wep) == "Broken encryption: treat as open");
    CHECK(v(WsSec::Wpa).rfind("Old and weak", 0) == 0);
    CHECK(v(WsSec::Wpa2) == "Fine with a long password");
    CHECK(v(WsSec::Wpa2, false, true).find("old WPA") != std::string::npos);
    CHECK(v(WsSec::Wpa2, true).rfind("WPS on", 0) == 0);
    CHECK(v(WsSec::Wpa, true).rfind("WPS on", 0) == 0);
    CHECK(v(WsSec::Wpa2Wpa3, true).rfind("WPS on", 0) == 0);
    CHECK(v(WsSec::Wpa2Wpa3).rfind("Good", 0) == 0);
    CHECK(v(WsSec::Wpa3) == "Current best");
    CHECK(v(WsSec::Wpa3, true) == "Current best");               // (WPS says nothing about a WPA3-only network)
    CHECK(v(WsSec::Enterprise) == "Each person has their own sign-in");
    CHECK(v(WsSec::Enterprise, true) == "Each person has their own sign-in");
    CHECK(v(WsSec::Owe).rfind("No password, but", 0) == 0);
    CHECK(v(WsSec::Open, true).rfind("No password: anyone", 0) == 0);
    CHECK(!v(WsSec::Unknown).empty());
    for (int i = 0; i < kWsSecCount; ++i)   // two lines of the screen (38 columns each) hold every one
        for (int k = 0; k < 4; ++k) CHECK(v(static_cast<WsSec>(i), k & 1, k & 2).size() <= 76);
    WsNet n;
    n.sec = WsSec::Wpa2;
    n.info.ccmp = true;
    CHECK(ws_sec_name(n) == "WPA2-Personal (AES)");
    n.info.wpa1 = true;
    CHECK(ws_sec_name(n) == "WPA/WPA2-Personal");
    for (int i = 0; i < kWsSecCount; ++i) {
        n.sec = static_cast<WsSec>(i);
        CHECK(!ws_sec_name(n).empty() && ws_sec_name(n).size() <= 26 && std::strlen(ws_sec_tag(n.sec)) <= 6);
    }
}

void test_table() {
    WsTable t;
    WsFrame f = parsed(ws_build_beacon(spec("Far", kMacA, 1, WsSec::Wpa2, -80)));
    for (int i = 0; i < 3; ++i) t.feed(f, 1000);
    f = parsed(ws_build_beacon(spec("Near", kMacB, 36, WsSec::Wpa3, -40)));
    t.feed(f, 1000);
    std::vector<WsNet> nets = t.nets(2000);
    CHECK(nets.size() == 2 && nets[0].ssid == "Near" && nets[1].ssid == "Far");   // strongest first
    CHECK(nets[1].beacons == 3 && nets[1].channel == 1 && nets[1].sec == WsSec::Wpa2 && nets[1].bssid == "a4:2b:b0:11:22:33");
    CHECK(t.counters().beacons == 4);

    // clients: distinct senders to the access point; group addresses and the other direction don't count
    for (int rep = 0; rep < 3; ++rep) {
        for (uint8_t i = 0; i < 5; ++i) {
            const uint8_t sta[6] = {0x02, 0, 0, 0, 0, i};
            t.feed(parsed(ws_build_header(0x88, 0x01, kMacA, sta, kMacA, 1, -60)), 1500);   // to the access point
        }
    }
    const uint8_t group[6] = {0x01, 0, 0x5E, 0, 0, 1}, other[6] = {0x02, 9, 9, 9, 9, 9};
    t.feed(parsed(ws_build_header(0x08, 0x01, kMacA, group, kMacA, 1, -60)), 1500);
    t.feed(parsed(ws_build_header(0x08, 0x02, other, kMacA, kMacA, 1, -60)), 1500);   // from the access point
    t.feed(parsed(ws_build_header(0x08, 0x00, other, other, kMacA, 1, -60)), 1500);   // neither
    nets = t.nets(2000);
    CHECK(nets[1].clients == 5 && nets[0].clients == 0);
    CHECK(t.counters().data == 18);

    // a network known only from data frames is not listed
    t.feed(parsed(ws_build_header(0x88, 0x01, kMacC, other, kMacC, 1, -60)), 1500);
    CHECK(t.nets(2000).size() == 2);

    // kinds are counted
    t.feed(parsed(ws_build_header(0x40, 0, kAny, other, kAny, 1, -60)), 1500);
    t.feed(parsed(ws_build_header(0xD0, 0, kMacA, other, kMacA, 1, -60)), 1500);
    t.feed(parsed(ws_build_header(0xD4, 0, kMacA, other, kMacA, 1, -60)), 1500);
    t.add_control(9);
    CHECK(t.counters().probe_req == 1 && t.counters().mgmt_other == 1 && t.counters().control == 10);
    CHECK(t.counters().total() == 4 + 19 + 1 + 1 + 10);

    // a hidden network: a probe response tells its name, the beacon keeps saying hidden
    WsBeaconSpec h = spec("Quiet", kMacC, 6, WsSec::Wpa2, -50);
    h.hidden = true;
    t.feed(parsed(ws_build_beacon(h)), 3000);
    nets = t.nets(3000);
    CHECK(nets.size() == 3 && nets[1].hidden && nets[1].ssid.empty() && nets[1].clients == 1);
    h.hidden = false;
    h.probe_resp = true;
    t.feed(parsed(ws_build_beacon(h)), 3100);
    h.hidden = true;
    h.probe_resp = false;
    t.feed(parsed(ws_build_beacon(h)), 3200);
    nets = t.nets(3200);
    CHECK(nets[1].hidden && nets[1].ssid == "Quiet");

    // not heard for two minutes: gone
    CHECK(t.nets(1000 + kWsStaleMs).size() == 3);
    CHECK(t.nets(1000 + kWsStaleMs + 1).size() == 1);

    // disconnect frames: the most within ten seconds; resends are not counted
    WsTable d;
    d.feed(parsed(ws_build_beacon(spec("Target", kMacA, 6, WsSec::Wpa2))), 0);
    const std::vector<uint8_t> de = ws_build_header(0xC0, 0, kAny, kMacA, kMacA, 6, -50);
    const std::vector<uint8_t> dis = ws_build_header(0xA0, 0, kMacB, kMacA, kMacA, 6, -50);
    const std::vector<uint8_t> re = ws_build_header(0xC0, 0x08, kAny, kMacA, kMacA, 6, -50);
    for (int i = 0; i < 19; ++i) d.feed(parsed(i % 2 ? de : dis), 100 + i * 100);
    CHECK(d.nets(3000)[0].deauth_peak == 19);
    for (int i = 0; i < 50; ++i) d.feed(parsed(re), 2100);
    CHECK(d.nets(3000)[0].deauth_peak == 19);
    CHECK(d.counters().deauth == 69);
    d.feed(parsed(de), 20000);   // much later: a new window
    CHECK(d.nets(20000)[0].deauth_peak == 19);
    for (int i = 0; i < 25; ++i) d.feed(parsed(de), 20001 + i);
    CHECK(d.nets(20100)[0].deauth_peak == 26);
    WsTable slow;   // one every two seconds for a minute is not a burst
    slow.feed(parsed(ws_build_beacon(spec("Calm", kMacA, 6, WsSec::Wpa2))), 0);
    for (int i = 0; i < 30; ++i) slow.feed(parsed(de), i * 2000);
    CHECK(slow.nets(60000)[0].deauth_peak == 5);
}

void test_warnings() {
    const std::vector<WsSaved> none;
    // (a) an open copy of a protected name
    std::vector<WsNet> nets = {net("Cafe", "7c:10:c9:00:00:01", 11, WsSec::Wpa2), net("Cafe", "02:1a:11:00:00:02", 1, WsSec::Open)};
    std::vector<WsWarning> w = ws_warnings(nets, none);
    CHECK(w.size() == 1 && w[0].kind == WsWarnKind::EvilTwin && w[0].ssid == "Cafe");
    CHECK(w[0].bssids.size() == 1 && w[0].bssids[0] == "02:1a:11:00:00:02");
    CHECK(w[0].text.find("A sign, not proof.") != std::string::npos && w[0].text.find("ch 1)") != std::string::npos);
    nets[1].sec = WsSec::Wep;
    CHECK(has(ws_warnings(nets, none), WsWarnKind::EvilTwin));
    nets[1].sec = WsSec::Owe;
    CHECK(has(ws_warnings(nets, none), WsWarnKind::EvilTwin));
    nets[0].sec = WsSec::Enterprise;
    nets[1].sec = WsSec::Open;
    CHECK(has(ws_warnings(nets, none), WsWarnKind::EvilTwin));
    // ... but not on a glimpse: the open copy must have been heard three times
    nets[1].beacons = 2;
    CHECK(ws_warnings(nets, none).empty());
    // (b) the benign look-alikes: two bands, another maker, the same protection
    nets = {net("Home", "a4:2b:b0:00:00:01", 6, WsSec::Wpa2), net("Home", "f0:9f:c2:00:00:09", 149, WsSec::Wpa2),
            net("Home", "a6:2b:b0:00:00:02", 36, WsSec::Wpa2)};
    CHECK(ws_warnings(nets, none).empty());
    // WPA2 on one band, WPA2/WPA3 or WPA3 on another: ordinary
    nets = {net("Mesh", "a4:2b:b0:00:00:01", 6, WsSec::Wpa2), net("Mesh", "a4:2b:b0:00:00:02", 36, WsSec::Wpa2Wpa3),
            net("Mesh", "a4:2b:b0:00:00:03", 149, WsSec::Wpa3), net("Mesh", "a4:2b:b0:00:00:04", 1, WsSec::Wpa)};
    CHECK(ws_warnings(nets, none).empty());
    // many open access points of one name (a city network): ordinary
    nets = {net("City Free", "70:3a:0e:00:00:01", 1, WsSec::Open), net("City Free", "70:3a:0e:00:00:02", 6, WsSec::Open),
            net("City Free", "00:11:22:00:00:03", 11, WsSec::Owe)};
    CHECK(ws_warnings(nets, none).empty());
    // different names, and hidden networks, are never matched up
    nets = {net("Cafe", "7c:10:c9:00:00:01", 11, WsSec::Wpa2), net("Cafe ", "02:1a:11:00:00:02", 1, WsSec::Open),
            net("", "02:1a:11:00:00:03", 1, WsSec::Open), net("", "02:1a:11:00:00:04", 1, WsSec::Wpa2)};
    CHECK(ws_warnings(nets, none).empty());

    // (c) the burst
    nets = {net("Home", "a4:2b:b0:00:00:01", 6, WsSec::Wpa2)};
    nets[0].deauth_peak = kWsBurstCount - 1;
    CHECK(ws_warnings(nets, none).empty());
    nets[0].deauth_peak = kWsBurstCount;
    w = ws_warnings(nets, none);
    CHECK(w.size() == 1 && w[0].kind == WsWarnKind::DeauthBurst && w[0].text.find("20 disconnect frames") != std::string::npos);
    CHECK(w[0].text.find("within 10 s") != std::string::npos && w[0].text.find("A sign, not proof.") != std::string::npos);
    nets[0].ssid.clear();
    CHECK(ws_warnings(nets, none)[0].text.find("a hidden network") != std::string::npos);

    // (d) weaker than saved
    const std::vector<WsSaved> saved = {{"Home", "wpa-psk"}, {"Work", "wpa-eap"}, {"New", "sae"}, {"Free", ""}, {"Owe", "owe"}, {"Odd", "what"}};
    nets = {net("Home", "02:00:00:00:00:01", 3, WsSec::Open)};
    w = ws_warnings(nets, saved);
    CHECK(w.size() == 1 && w[0].kind == WsWarnKind::WeakerThanSaved && w[0].bssids.size() == 1);
    CHECK(w[0].text.find("saved on this device with a password") != std::string::npos && w[0].text.find("A sign, not proof.") != std::string::npos);
    nets[0].sec = WsSec::Wep;
    CHECK(has(ws_warnings(nets, saved), WsWarnKind::WeakerThanSaved));
    nets[0].sec = WsSec::Open;
    nets[0].beacons = 1;   // a glimpse is not enough
    CHECK(ws_warnings(nets, saved).empty());
    for (WsSec ok : {WsSec::Wpa, WsSec::Wpa2, WsSec::Wpa2Wpa3, WsSec::Wpa3, WsSec::Enterprise, WsSec::Unknown}) {
        nets = {net("Home", "02:00:00:00:00:01", 3, ok)};
        CHECK(ws_warnings(nets, saved).empty());
    }
    nets = {net("New", "02:00:00:00:00:01", 3, WsSec::Wpa2)};   // saved as WPA3, on the air as WPA2 only
    CHECK(has(ws_warnings(nets, saved), WsWarnKind::WeakerThanSaved));
    nets[0].sec = WsSec::Wpa2Wpa3;
    CHECK(ws_warnings(nets, saved).empty());
    nets[0].sec = WsSec::Wpa3;
    CHECK(ws_warnings(nets, saved).empty());
    nets = {net("Work", "02:00:00:00:00:01", 3, WsSec::Wpa2)};   // an enterprise name with a shared password
    CHECK(has(ws_warnings(nets, saved), WsWarnKind::WeakerThanSaved));
    nets[0].sec = WsSec::Enterprise;
    CHECK(ws_warnings(nets, saved).empty());
    nets = {net("Free", "02:00:00:00:00:01", 3, WsSec::Open), net("Owe", "02:00:00:00:00:02", 3, WsSec::Open),
            net("Odd", "02:00:00:00:00:03", 3, WsSec::Open), net("Else", "02:00:00:00:00:04", 3, WsSec::Open)};
    CHECK(ws_warnings(nets, saved).empty());
    // both at once: a protected "Home" and an open one, and it is saved
    nets = {net("Home", "a4:2b:b0:00:00:01", 6, WsSec::Wpa2), net("Home", "02:00:00:00:00:01", 3, WsSec::Open)};
    w = ws_warnings(nets, saved);
    CHECK(w.size() == 2 && has(w, WsWarnKind::EvilTwin) && has(w, WsWarnKind::WeakerThanSaved));
    // a long name is shortened in the text, never cut inside a letter
    nets = {net("\xE5\xAE\xB6\xE5\xAE\xB6\xE5\xAE\xB6\xE5\xAE\xB6\xE5\xAE\xB6\xE5\xAE\xB6\xE5\xAE\xB6\xE5\xAE\xB6\xE5\xAE\xB6\xE5\xAE\xB6", "a4:2b:b0:00:00:01", 6, WsSec::Wpa2)};
    nets[0].deauth_peak = 40;
    w = ws_warnings(nets, none);
    CHECK(w.size() == 1 && ws_clean_name(w[0].text) == w[0].text);
    for (const WsWarning& x : w) CHECK(x.text.size() <= 220);

    // saved networks as nmcli prints them
    WsSaved s;
    CHECK(ws_parse_saved("802-11-wireless.ssid:Home\n802-11-wireless-security.key-mgmt:wpa-psk\n", s) && s.ssid == "Home" && s.key_mgmt == "wpa-psk");
    CHECK(ws_parse_saved("802-11-wireless.ssid:a\\:b\n", s) && s.ssid == "a:b" && s.key_mgmt.empty());
    CHECK(ws_parse_saved("802-11-wireless.ssid:Open\n802-11-wireless-security.key-mgmt:--\n", s) && s.key_mgmt.empty());
    CHECK(!ws_parse_saved("connection.id:Wired\n", s));
    CHECK(!ws_parse_saved("", s));
    CHECK(ws_saved_floor("") == WsSec::Open && ws_saved_floor("none") == WsSec::Wep && ws_saved_floor("wpa-psk") == WsSec::Wpa);
    CHECK(ws_saved_floor("sae") == WsSec::Wpa2Wpa3 && ws_saved_floor("wpa-eap") == WsSec::Enterprise);
    CHECK(ws_saved_floor("wpa-eap-suite-b-192") == WsSec::Enterprise && ws_saved_floor("zzz") == WsSec::Unknown);
    CHECK(ws_strength(WsSec::Open) < ws_strength(WsSec::Wpa) && ws_strength(WsSec::Wpa) < ws_strength(WsSec::Wpa2));
    CHECK(ws_strength(WsSec::Wpa2) < ws_strength(WsSec::Wpa2Wpa3) && ws_strength(WsSec::Wpa2Wpa3) < ws_strength(WsSec::Wpa3));
}

// The demo has every kind of protection and exactly one of each warning.
void test_demo() {
    setenv("OPTIC_WIFISCAN_DEMO", "1", 1);
    std::unique_ptr<WifiScan> d = make_wifiscan();
    CHECK(d->state().phase == WsPhase::Idle);
    d->start();
    CHECK(d->state().phase == WsPhase::Starting);
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    const WsState s = d->state();
    CHECK(s.phase == WsPhase::Running && s.nets.size() == 15 && s.channels.size() == 38);
    int kinds[3] = {0, 0, 0}, secs[kWsSecCount] = {};
    for (const WsWarning& w : s.warnings) kinds[static_cast<int>(w.kind)]++;
    CHECK(s.warnings.size() == 3 && kinds[0] == 1 && kinds[1] == 1 && kinds[2] == 1);
    for (const WsNet& n : s.nets) secs[static_cast<int>(n.sec)]++;
    for (int i = 0; i < kWsSecCount - 1; ++i) CHECK(secs[i] > 0);
    for (size_t i = 1; i < s.nets.size(); ++i) CHECK(s.nets[i - 1].signal >= s.nets[i].signal);
    int warned = 0;
    for (const WsNet& n : s.nets) warned += n.warnings > 0;
    CHECK(warned == 3);
    CHECK(s.counters.total() > 0 && s.counters.deauth == 34);
    d->stop();
    CHECK(d->state().phase == WsPhase::Idle && !d->state().message.empty());
    unsetenv("OPTIC_WIFISCAN_DEMO");
}

#ifndef OPTIC_WIFISCAN_DEMO_ONLY
// wifiscan_selftest --live <seconds>: the real backend (helper beside this program, or in
// /usr/bin) for that long; prints what the page would show, without names or addresses.
int live(int seconds) {
    std::unique_ptr<WifiScan> w = make_wifiscan();
    WsState s = w->state();
    std::printf("adapter: %s\n", s.iface.empty() ? "(none)" : s.iface.c_str());
    w->start();
    const auto t0 = std::chrono::steady_clock::now();
    bool stopping = false;
    int last = -1;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        s = w->state();
        const int el = static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - t0).count());
        if (s.phase == WsPhase::Running && s.seconds != last && s.seconds % 5 == 0) {
            last = s.seconds;
            std::printf("t=%2d s  ch %3d  %3zu networks  %4d frames/s  %zu warnings  %zu channels\n", s.seconds, s.channel,
                        s.nets.size(), s.fps, s.warnings.size(), s.channels.size());
            std::fflush(stdout);
        }
        if (!stopping && s.phase == WsPhase::Running && s.seconds >= seconds) {
            w->stop();
            stopping = true;
        }
        if (s.phase != WsPhase::Starting && s.phase != WsPhase::Running && s.phase != WsPhase::Stopping) break;
        if (el > seconds + 60) break;
    }
    static const char* const kPhase[] = {"Idle", "Starting", "Running", "Stopping", "NoAdapter", "NeedAdmin", "Failed"};
    std::printf("ended: %s  \"%s\"\n", kPhase[static_cast<int>(s.phase)], s.message.c_str());
    int secs[kWsSecCount] = {}, wps = 0, pmf = 0, hidden = 0, clients = 0, b24 = 0;
    for (const WsNet& n : s.nets) {
        secs[static_cast<int>(n.sec)]++;
        wps += n.info.wps;
        pmf += n.info.pmf_capable;
        hidden += n.hidden;
        clients += n.clients;
        b24 += n.channel <= 14;
    }
    std::printf("networks %zu (2.4 GHz %d, 5 GHz %zu), hidden %d, WPS %d, PMF %d, clients about %d\n", s.nets.size(), b24,
                s.nets.size() - static_cast<size_t>(b24), hidden, wps, pmf, clients);
    for (int i = 0; i < kWsSecCount; ++i)
        if (secs[i]) std::printf("  %-7s %d\n", ws_sec_tag(static_cast<WsSec>(i)), secs[i]);
    const WsCounters& c = s.counters;
    std::printf("frames: beacons %llu, probe requests %llu, data %llu, disconnects %llu, other management %llu, control %llu\n",
                static_cast<unsigned long long>(c.beacons), static_cast<unsigned long long>(c.probe_req),
                static_cast<unsigned long long>(c.data), static_cast<unsigned long long>(c.deauth),
                static_cast<unsigned long long>(c.mgmt_other), static_cast<unsigned long long>(c.control));
    for (const WsWarning& x : s.warnings) std::printf("warning: %s\n", x.title.c_str());
    return 0;
}
#endif
}  // namespace

int main(int argc, char** argv) {
#ifndef OPTIC_WIFISCAN_DEMO_ONLY
    if (argc >= 3 && std::string(argv[1]) == "--live") return live(std::atoi(argv[2]));
#endif
    (void)argc;
    (void)argv;
    test_radiotap();
    test_kinds();
    test_beacons();
    test_malformed();
    test_classify();
    test_verdicts();
    test_table();
    test_warnings();
    test_demo();
    std::printf("wifiscan self-test: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
#endif

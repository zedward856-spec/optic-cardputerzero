// The Analyser page's backend: a passive look at the Wi-Fi around, through a USB adapter in
// monitor mode. It only listens. Nothing is ever sent, no payload is read or kept, no file is
// written: beacons and probe responses are read for what networks say about themselves, every
// other frame is only counted by kind. Devices (clients) are never listed: a network only has
// a number of them, kept as salted hashes in memory.
//
// The radio work needs root, so it is done by a small helper (src/tools/optic-wifiscan.c, run
// with sudo -n) that sets the adapter up, hands frame headers over a pipe and puts the adapter
// back when it ends. Everything here that decides something is a pure function with self-tests
// (build/desktop/wifiscan_selftest).
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace velvet {

enum class WsSec { Open, Owe, Wep, Wpa, Wpa2, Wpa2Wpa3, Wpa3, Enterprise, Unknown };
constexpr int kWsSecCount = 9;

enum class WsKind { Bad, Beacon, ProbeResp, ProbeReq, Deauth, Disassoc, MgmtOther, Control, Data };

// What a beacon says about the network's protection.
struct WsSecInfo {
    bool privacy{false};          // the capability bit
    bool rsn{false}, wpa1{false}; // an RSN (WPA2/WPA3) element, an old WPA element
    bool psk{false}, sae{false}, eap{false}, owe{false};   // how one signs in
    bool tkip{false}, ccmp{false};                         // the ciphers for traffic
    bool wps{false};
    bool pmf_capable{false}, pmf_required{false};          // management-frame protection
};

// One frame, as far as this page reads it: the radio's notes and the 802.11 header; for
// beacons and probe responses also the network's name, channel and protection.
struct WsFrame {
    WsKind kind{WsKind::Bad};
    int signal{0};   // dBm, 0 = not told
    int freq{0};     // MHz, 0 = not told
    bool retry{false}, to_ds{false}, from_ds{false};
    uint8_t a1[6]{}, a2[6]{}, a3[6]{};
    std::string ssid;
    bool hidden{false};
    int channel{0};
    WsSecInfo sec;
};

struct WsNet {
    std::string ssid;      // "" when hidden
    bool hidden{false};
    std::string bssid;     // "a4:2b:b0:12:34:56"
    int channel{0};
    int signal{0};         // dBm
    WsSec sec{WsSec::Unknown};
    WsSecInfo info;
    int clients{0};        // about: distinct senders seen talking to it
    uint32_t beacons{0};
    int64_t last_ms{0};
    int deauth_peak{0};    // most disconnect frames aimed at it within kWsBurstWindowMs
    int warnings{0};
};

struct WsCounters {
    uint64_t beacons{0}, probe_req{0}, data{0}, deauth{0}, mgmt_other{0}, control{0};
    uint64_t total() const { return beacons + probe_req + data + deauth + mgmt_other + control; }
};

enum class WsWarnKind { EvilTwin, DeauthBurst, WeakerThanSaved };
struct WsWarning {
    WsWarnKind kind{WsWarnKind::EvilTwin};
    std::string title;   // "Possible evil twin"
    std::string text;    // what was seen, and that it is a sign, not proof
    std::string ssid;
    std::vector<std::string> bssids;   // the access points it is about
};

// A Wi-Fi network saved on this device: its name and how it is protected (never its password).
struct WsSaved {
    std::string ssid;
    std::string key_mgmt;   // NetworkManager's word: "", "none", "wpa-psk", "sae", "wpa-eap", "owe", ...
};

// ---- thresholds (stated in one place)
constexpr int kWsMinBeacons = 3;            // an access point counts for a warning after this many beacons
constexpr int64_t kWsStaleMs = 120000;      // not heard for this long: off the list
constexpr int64_t kWsBurstWindowMs = 10000; // disconnect frames are counted in this window...
constexpr int kWsBurstCount = 20;           // ...and this many (resends not counted) make a warning

// ---- pure functions
bool ws_parse(const uint8_t* buf, size_t len, WsFrame& out);        // radiotap header + 802.11 frame
bool ws_parse_80211(const uint8_t* buf, size_t len, WsFrame& out);  // the 802.11 frame alone
WsSec ws_classify(const WsSecInfo& s);
const char* ws_sec_tag(WsSec s);                   // for a list row: "WPA2/3"
std::string ws_sec_name(const WsNet& n);           // for the details: "WPA2-Personal (AES)"
std::string ws_verdict(const WsNet& n);            // one plain line
int ws_bars(int dbm);                              // 1..4
int ws_freq_channel(int mhz);                      // 2412 -> 1, 5180 -> 36, 0 if not Wi-Fi
std::string ws_mac_text(const uint8_t mac[6]);
std::string ws_clean_name(const std::string& raw); // a network name fit to show
// The weakest protection a saved network of that kind would join; Unknown = can't tell.
WsSec ws_saved_floor(const std::string& key_mgmt);
int ws_strength(WsSec s);                          // for "weaker than": higher is stronger
// From the output of `nmcli -t -f 802-11-wireless.ssid,802-11-wireless-security.key-mgmt
// connection show uuid X`: true if it is a Wi-Fi connection.
bool ws_parse_saved(const std::string& nmcli_out, WsSaved& out);
std::vector<WsWarning> ws_warnings(const std::vector<WsNet>& nets, const std::vector<WsSaved>& saved);

// The table of networks: frames in, a sorted list and counters out. No I/O.
class WsTable {
public:
    WsTable();
    ~WsTable();
    void feed(const WsFrame& f, int64_t now_ms);
    void add_control(uint32_t n) { counters_.control += n; }
    std::vector<WsNet> nets(int64_t now_ms) const;   // heard lately, strongest first
    const WsCounters& counters() const { return counters_; }
private:
    struct Impl;
    std::unique_ptr<Impl> d_;
    WsCounters counters_;
};

// ---- the page's backend
enum class WsPhase { Idle, Starting, Running, Stopping, NoAdapter, NeedAdmin, Failed };

struct WsState {
    WsPhase phase{WsPhase::Idle};
    std::string iface;      // the USB adapter, "" if none
    std::string message;    // for NeedAdmin / Failed / after a stop: one or two lines
    int channel{0};         // where the adapter listens right now
    int seconds{0};         // listening for
    int fps{0};             // frames a second, lately
    std::vector<WsNet> nets;
    WsCounters counters;
    std::vector<WsWarning> warnings;
    std::vector<int> channels;   // the channels the adapter went to (for the chart)
    uint32_t gen{0};             // goes up whenever anything above may have changed
};

class WifiScan {
public:
    virtual ~WifiScan() = default;
    virtual WsState state() = 0;   // the last snapshot (a copy, the networks and all)
    // state().gen without the copy: what the page asks on every tick, to fetch the snapshot and
    // draw again only when this has moved.
    virtual uint32_t generation() = 0;
    virtual void start() = 0;
    virtual void stop() = 0;       // gives the adapter back; returns at once, state().phase follows
};

// OPTIC_WIFISCAN_DEMO=1: a made-up neighbourhood (always on a PC unless it is 0).
std::unique_ptr<WifiScan> make_wifiscan();

// For the self-test and the demo: an 802.11 beacon / probe response, with a radiotap header.
struct WsBeaconSpec {
    std::string ssid;
    uint8_t bssid[6]{};
    int channel{1};
    int signal{-60};
    WsSec sec{WsSec::Wpa2};
    bool hidden{false}, wps{false}, pmf_capable{false}, pmf_required{false}, wpa1_too{false};
    bool probe_resp{false};
};
std::vector<uint8_t> ws_build_beacon(const WsBeaconSpec& s);
// A header-only frame: fc0 is the first frame-control byte (0xC0 deauth, 0x08 data, ...).
std::vector<uint8_t> ws_build_header(uint8_t fc0, uint8_t fc1, const uint8_t a1[6], const uint8_t a2[6],
                                     const uint8_t a3[6], int channel, int signal);

}  // namespace velvet

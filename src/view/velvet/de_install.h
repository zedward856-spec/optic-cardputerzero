// Installing the Optic desktop (the optic-de package) from the HDMI page.
//
// The package is not in the CardputerZero store: it is a release asset on GitHub. A small
// manifest next to it (optic-de.txt: version, size, sha256, url, depends) says what there is.
// A shell worker does the slow parts (curl, sha256sum, apt-get) in the background and writes
// its progress to a state file; the page reads that file once a second, so leaving the page
// does not stop an install.
#pragma once

#include <cstdint>
#include <string>

namespace velvet {

struct DeInstall {
    enum Phase { Idle, Checking, Ready, Downloading, Verifying, Installing, Done, Failed };
    Phase phase{Idle};
    std::string version;       // what the manifest offers, "2.1.11"
    int64_t size{0};           // the package's own download, bytes
    int64_t extra{0};          // what apt has to fetch beside it (X server and friends), bytes
    int extra_count{0};        // how many packages that is
    int64_t got{0};            // bytes downloaded so far (Downloading)
    int pct{-1};               // apt's own percentage (Installing), -1 unknown
    std::string step;          // apt's current step, one line
    std::string error;         // Failed: why, one line
};

// Where the manifest lives. Kept in one place so a move is one edit.
inline constexpr const char* kDeManifestUrl =
    "https://github.com/zedward856-spec/optic-cardputerzero/releases/download/optic-de/optic-de.txt";

// Start the check (manifest + how much apt would add). Returns at once.
void de_check();
// Start downloading, verifying and installing. Returns at once.
void de_install();
// What the worker last wrote. Idle when nothing ran since boot.
DeInstall de_state();
// "5.4 MB", "820 KB"
std::string human_size(int64_t bytes);

}  // namespace velvet

#include "de_install.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <vector>

#if !defined(__EMSCRIPTEN__) && !defined(__ANDROID__)
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace velvet {

namespace {

// The worker. $1 = check | install, $2 = the state file, $3 = the manifest URL.
// Every write replaces the whole state file (tmp + mv), so a reader never sees half of one.
const char* kScript = R"SH(
set -u
MODE="$1"; ST="$2"; URL="$3"
DIR="${ST%/*}/optic-de-dl"; mkdir -p "$DIR"
MAN="$DIR/optic-de.txt"
put() { printf '%s\n' "$@" > "$ST.tmp" && mv -f "$ST.tmp" "$ST"; }
fail() { put "phase=failed" "error=$1" "version=${VER:-}" "size=${SIZE:-0}"; exit 1; }
field() { sed -n "s/^$1=//p" "$MAN" | head -n1; }

put "phase=checking"
command -v curl >/dev/null 2>&1 || fail "curl is missing (sudo apt install curl)"
curl -fsSL --max-time 25 -o "$MAN" "$URL" 2>/dev/null || fail "Can't reach GitHub. Check Wi-Fi."
VER=$(field version); SIZE=$(field size); SUM=$(field sha256); DEB=$(field url); DEPS=$(field depends)
[ -n "$VER" ] && [ -n "$SIZE" ] && [ -n "$SUM" ] && [ -n "$DEB" ] || fail "The download list is broken."

# What apt fetches beside the package (X11) is only known once apt runs: a dry run takes
# over a minute on a CM0, so the page shows the package's own size and apt's progress later.
EXTRA=0; COUNT=0
common() { echo "version=$VER" "size=$SIZE" "extra=$EXTRA" "extra_count=$COUNT"; }

if [ "$MODE" = check ]; then put "phase=ready" $(common); exit 0; fi

sudo -n true 2>/dev/null || fail "Needs sudo without a password. In a terminal: sudo apt install ./optic-de.deb"

F="$DIR/optic-de_${VER}_arm64.deb"
rm -f "$F"
curl -fsSL --max-time 900 -o "$F" "$DEB" 2>/dev/null &
CP=$!
while kill -0 $CP 2>/dev/null; do
  put "phase=downloading" $(common) "got=$(stat -c %s "$F" 2>/dev/null || echo 0)"
  sleep 1
done
wait $CP || fail "The download stopped. Check Wi-Fi and try again."

put "phase=verifying" $(common) "got=$SIZE"
[ "$(stat -c %s "$F")" = "$SIZE" ] || fail "The download is the wrong size."
echo "$SUM  $F" | sha256sum -c --status - || fail "The download is damaged (checksum)."

# apt reports "dlstatus:pkg:percent:text" and "pmstatus:pkg:percent:text" on the status fd.
put "phase=installing" $(common) "pct=0" "step=Starting"
LOG="$DIR/apt.log"
( sudo -n env DEBIAN_FRONTEND=noninteractive apt-get install -y -q \
    -o APT::Status-Fd=3 -o Dpkg::Options::=--force-confdef -o Dpkg::Options::=--force-confold \
    "$F" 3>&1 1>"$LOG" 2>&1; echo "rc=$?" ) |
while IFS= read -r l; do
  case "$l" in
    dlstatus:*|pmstatus:*)
      kind=${l%%:*}; rest=${l#*:}; rest=${rest#*:}; pct=${rest%%:*}; txt=${rest#*:}
      p=${pct%%.*}
      # downloading the extras is the first half, unpacking and setting up the second
      if [ "$kind" = dlstatus ]; then p=$((p / 2)); else p=$((50 + p / 2)); fi
      put "phase=installing" $(common) "pct=$p" "step=$txt" ;;
    rc=0) put "phase=done" $(common); rm -f "$F" ;;
    rc=*) fail "apt failed: $(grep -E '^E:' "$LOG" | tail -n1 | cut -c1-80)" ;;
  esac
done
)SH";

std::string state_path() {
    const char* rt = std::getenv("XDG_RUNTIME_DIR");
    std::string dir = rt && *rt ? rt : "/tmp";
    return dir + "/optic-de-install.state";
}

void start(const char* mode) {
#if !defined(__EMSCRIPTEN__) && !defined(__ANDROID__)
    // Detached: double fork, so the worker outlives the page and is never a zombie of ours.
    const std::string st = state_path();
    const pid_t pid = fork();
    if (pid < 0) return;
    if (pid == 0) {
        setsid();
        if (fork() != 0) _exit(0);
        const int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, 0);
            dup2(devnull, 1);
            dup2(devnull, 2);
        }
        execl("/bin/sh", "sh", "-c", kScript, "optic-de-install", mode, st.c_str(), kDeManifestUrl,
              static_cast<char*>(nullptr));
        _exit(127);
    }
    int status = 0;
    waitpid(pid, &status, 0);
#else
    (void)mode;
#endif
}

}  // namespace

void de_check() { start("check"); }
void de_install() { start("install"); }

DeInstall de_state() {
    DeInstall s;
    std::ifstream in(state_path());
    if (!in) return s;
    std::map<std::string, std::string> kv;
    std::string line;
    while (std::getline(in, line)) {
        const size_t eq = line.find('=');
        if (eq != std::string::npos) kv[line.substr(0, eq)] = line.substr(eq + 1);
    }
    const std::string ph = kv["phase"];
    s.phase = ph == "checking" ? DeInstall::Checking : ph == "ready" ? DeInstall::Ready
            : ph == "downloading" ? DeInstall::Downloading : ph == "verifying" ? DeInstall::Verifying
            : ph == "installing" ? DeInstall::Installing : ph == "done" ? DeInstall::Done
            : ph == "failed" ? DeInstall::Failed : DeInstall::Idle;
    s.version = kv["version"];
    s.size = std::atoll(kv["size"].c_str());
    s.extra = std::atoll(kv["extra"].c_str());
    s.extra_count = std::atoi(kv["extra_count"].c_str());
    s.got = std::atoll(kv["got"].c_str());
    s.pct = kv.count("pct") ? std::atoi(kv["pct"].c_str()) : -1;
    s.step = kv["step"];
    s.error = kv["error"];
    return s;
}

std::string human_size(int64_t b) {
    char buf[32];
    if (b >= 1000 * 1000) std::snprintf(buf, sizeof buf, "%.1f MB", b / 1e6);
    else std::snprintf(buf, sizeof buf, "%lld KB", static_cast<long long>((b + 999) / 1000));
    return buf;
}

}  // namespace velvet

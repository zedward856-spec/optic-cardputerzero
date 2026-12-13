#!/usr/bin/env python3
"""Builds the lookup list for the Remote page's "Find my remote" from a clone of Flipper-IRDB
(CC0): (protocol, address) -> the files that use it and which commands each has, and for the
buttons that are raw recordings (air conditioners mostly) what each reads as. The result,
assets/ir/irdb-index.txt, is plain text of about 370 KB and ships with the app.

    python3 -I tools/make-ir-index.py ~/.cache/irdb/Flipper-IRDB

Standard library only. The database is read as untrusted text: nothing in it is run, links are
not followed, names are cut down to printable ASCII, odd paths are left out.
Folders whose name starts with '.' or '_' are skipped ("_Converted_" is a machine-made copy of
another database, 6944 files).

The app makes the same list itself, on the device, after "Download all remotes for offline use"
(ir_index_build / ir_index_write in src/view/velvet/ir.cpp): the rules here and there are the
same ones, and the app's self-test checks that both give the same bytes for the same database.

The index, line by line (version 2; version 1, which the app still reads, had no raw recordings:
no R blocks, no fifth number in the count line, and only the files with decoded buttons):

    OPTIC-IRDB-INDEX 2
    commit <hash>                    the database's commit
    date <ISO date of that commit>
    count <.ir files in the database> <files in this list> <groups> <codes> <raw recordings>
    N <n>                            then n lines: the button names, most used first
    F <n>                            then the files, numbered 0.. in order of appearance:
    /<folder>                          the folder of the files that follow ("TVs/Sony")
    <file without .ir><TAB><buttons>   a file and how many buttons it has in all
    G <protocol> <address hex> <f>   a group; then one line with its codes, then f file lines:
    <command hex>:<name#> ...          every command seen at this address, with the name it
                                       mostly goes by (name# counts into N)
    <file#> <code#> <code#> ...        a file and the codes it has (code# counts into the line above)
    R <file#> <n>                    after the groups: a file's raw recordings (those that read
                                     the same count once), files in rising order; then n lines:
    <k><signature from its k-th letter on><TAB><button name>
                                       k (one base-62 digit) letters are those of the line before

A raw recording's signature is what raw_read() below makes of its timings (the same reader as
ir_raw_read in the app), so that a press can be found by likeness when no decoder knows it:

    T<one letter per duration>         not bit-coded (fewer than 6 bits): each duration on a
                                       scale of quarter octaves (raw_bucket), at most 48
    <kind><frame>,<frame>...           kind: D pulse distance, W pulse width, M pulse and pause
                                       both carry a bit, B bi-phase / run-length (the level, unit
                                       by unit); at most 4 frames, what repeats counted once
    frame = <header pulse bucket><header pause bucket><bits, base 62>:<the bits, six to a letter
            of 0-9 a-z A-Z - _, the first bit sent in the letter's top bit>

file#, name# and code# are base 62 (0-9 a-z A-Z). Protocols, addresses and commands are in the
form the app's ir_decode gives them (see canonical() below, the same rules as ir_canonical in
src/view/velvet/ir.cpp).
"""
import argparse
import gzip
import os
import re
import stat
import subprocess
import sys
import time
from collections import Counter, defaultdict

# protocol -> (address bits, command bits): what a frame of that protocol carries
WIDTHS = {
    "NEC": (8, 8), "NECext": (16, 16), "NEC42": (13, 8), "NEC42ext": (26, 16),
    "Samsung32": (8, 8), "SIRC": (5, 7), "SIRC15": (8, 7), "SIRC20": (13, 7),
    "RC5": (5, 6), "RC5X": (5, 6), "RC6": (8, 8), "Kaseikyo": (26, 10), "RCA": (4, 8),
    "Pioneer": (8, 8),
}
MAX_FILE_BYTES = 4 << 20
NAME_MAX = 20
DIGITS = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
NUMBER = re.compile(r"[ \t\n\v\f\r]*([+-]?)([0-9]+)")


def b62(n):
    s = ""
    while True:
        s = DIGITS[n % 62] + s
        n //= 62
        if not n:
            return s


def canonical(protocol, address, command):
    """The form ir_decode reports a frame in; None for a protocol it does not know."""
    if protocol not in WIDTHS:
        return None
    aw, cw = WIDTHS[protocol]
    address &= (1 << aw) - 1
    command &= (1 << cw) - 1
    # a frame whose second address byte and second command byte are the inverses of the first
    # is plain NEC (and the same for the 42-bit kind), whatever the file calls it
    if protocol == "NECext" and (address >> 8) == (~address & 0xFF) and (command >> 8) == (~command & 0xFF):
        return "NEC", address & 0xFF, command & 0xFF
    if protocol == "NEC42ext" and (address >> 13) == (~address & 0x1FFF) and (command >> 8) == (~command & 0xFF):
        return "NEC42", address & 0x1FFF, command & 0xFF
    return protocol, address, command


def hex_le(text):
    """'04 00 00 00' -> 4: up to four bytes, the least significant first (what is not hex counts as 0)."""
    value = 0
    for i, part in enumerate(text.split()[:4]):
        m = re.match(r"(0[xX])?([0-9a-fA-F]+)", part)
        value |= ((int(m.group(2), 16) if m else 0) & 0xFF) << (8 * i)
    return value


def clean_name(text):
    out = "".join(ch if 32 <= ord(ch) < 127 else "?" for ch in text).strip(" ")
    return out[:NAME_MAX].strip(" ") or "?"


def safe_part(part):
    return bool(part) and part[0] not in "._" and all(32 <= ord(ch) < 127 and ch not in '\\"' for ch in part)


def ir_files(root):
    """Every .ir file as (path in the database, path on disk), sorted; links and odd names left out."""
    found = []
    for folder, dirs, files in os.walk(root, followlinks=False):
        dirs[:] = sorted(d for d in dirs if safe_part(d) and not os.path.islink(os.path.join(folder, d)))
        for name in files:
            full = os.path.join(folder, name)
            if not name.endswith(".ir") or len(name) < 4 or not safe_part(name):
                continue
            try:
                st = os.lstat(full)
            except OSError:
                continue
            if not stat.S_ISREG(st.st_mode) or st.st_size > MAX_FILE_BYTES:
                continue
            rel = os.path.relpath(full, root).replace(os.sep, "/")
            if len(rel) > 240:
                continue
            found.append((rel, full))
    found.sort()
    return found


def parse_ir(data):
    """The buttons of one file as dicts, by the rules of the app's ir_file_parse."""
    signals, cur = [], None

    def flush():
        if cur and cur["name"] and (cur.get("data") if cur.get("type") == "raw" else cur.get("type") == "parsed" and cur.get("protocol")):
            signals.append(cur)

    for line in data.decode("latin-1").split("\n"):   # one character per byte, as the app sees it
        line = line.rstrip(" \t\r").lstrip(" \t")
        if not line or line[0] == "#" or ":" not in line:
            continue
        key, value = line.split(":", 1)
        key, value = key.strip(" \t\r"), value.strip(" \t\r")
        if key == "name":
            flush()
            cur = {"name": value[:40]}
        elif cur is None:
            continue
        elif key in ("type", "address", "command"):
            cur[key] = value
        elif key == "protocol":
            cur[key] = value[:24]
        elif key == "data":
            cur.setdefault("data", [])
            at = 0
            while len(cur["data"]) < 8192:                # the app's strtoul loop
                m = NUMBER.match(value, at)
                if not m:
                    break
                n = int(m.group(2))
                if m.group(1) == "-" and n:
                    n = 0xFFFFFF                          # (strtoul wraps a negative number round to a huge one)
                cur["data"].append(min(n, 0xFFFFFF))
                at = m.end()
    flush()
    return signals


# ---------------------------------------------------------------- raw recordings
# The same reader as ir_raw_read in src/view/velvet/ir.cpp, whole numbers only, so that both
# give the same signature for the same timings.
RAW_GAP_US = 75000        # IrCapture::kGapUs: this much silence ends a button on the device
RAW_MIN_TIMINGS = 9       # what IrCapture keeps (fewer was noise)
RAW_MAX_TIMINGS = 1023
RAW_MAX_FRAMES = 4
RAW_MIN_BITS = 6          # fewer bits in all: not bit-coded, a timing signature instead
RAW_MAX_TIMING_SIG = 48
DIGITS64 = DIGITS + "-_"


def raw_as_heard(timings):
    """One button as the device's receiver hands it over: zero-long entries joined away, cut at
    the first 75 ms of silence (a burst too short to count as a button is passed over)."""
    v, last = [], False
    for i, d in enumerate(timings):
        mark = i % 2 == 0
        if not d:
            continue
        if not v:
            if not mark:
                continue
            v.append(d)
        elif mark == last:
            v[-1] += d
            continue
        else:
            v.append(d)
        last = mark
    if v and not last:
        v.pop()
    bursts, cur = [], []
    for i, d in enumerate(v):
        if i % 2 == 1 and d >= RAW_GAP_US:
            bursts.append(cur)
            cur = []
        else:
            cur.append(d)
    bursts.append(cur)
    best = []
    for b in bursts:
        if len(b) >= RAW_MIN_TIMINGS:
            best = b
            break
        if len(b) > len(best):
            best = b
    return best[:RAW_MAX_TIMINGS]


def raw_bucket(d):
    """A duration on a scale of quarter octaves: 1 = up to 119 us, +4 for every doubling; at most 61."""
    if d < 100:
        return 1
    e = 0
    while e < 15 and (200 << e) <= d:
        e += 1
    r = d * 10 // (1 << e)                     # 1000..1999: d against 100 << e
    return min(61, 1 + 4 * e + (r >= 1189) + (r >= 1414) + (r >= 1682))


def _short_of(xs):
    s = sorted(xs)
    v0 = s[len(s) // 10]
    c = [x for x in s if x * 5 <= v0 * 8]
    return c[len(c) // 2]


def _long_of(xs, short, num, den):
    c = sorted(x for x in xs if x * 5 > short * 7 and x * den <= short * num)
    return c[len(c) // 2] if c else 0


def _frames(v, ms, ss, ml, soft):
    """Cuts the timings into frames: [header mark, header space, [(mark, space)...], closing mark]."""
    frames, cur = [], [0, 0, [], 0]
    n_spaces = len(v) // 2
    for k in range((len(v) + 1) // 2):
        m = v[2 * k]
        s = v[2 * k + 1] if k < n_spaces else -1
        fresh = not cur[0] and not cur[2]
        if m * 5 > ms * 17 or (soft and fresh and ml and m * m > ms * ml):   # a header: 3.4 x the short mark
            if not fresh:
                frames.append(cur)
            cur = [m, max(s, 0), [], 0]
            if s < 0:
                frames.append(cur)
                cur = [0, 0, [], 0]
        elif s >= 0 and s * 2 <= ss * 11:                                    # inside a frame: up to 5.5 x the short space
            cur[2].append((m, s))
        else:
            cur[3] = m
            frames.append(cur)
            cur = [0, 0, [], 0]
    if cur[0] or cur[2]:
        frames.append(cur)
    return frames


def raw_unfade(v):
    """A receiver that is not made for long signals hears the pulses of an air conditioner's frame
    shrink as it goes on (its gain backs off) and each pause grow by as much: pulse and pause
    together stay true. Where exactly that is seen, every faded pulse is given its early length
    back, at the cost of the pause after it. True if it was (such a signal often lacks its end).
    Recordings in the databases do not fade: for them this changes nothing (checked: the list
    made from Flipper-IRDB and the ones made from SmartIR are the same bytes with and without)."""
    n = len(v) // 2                              # pairs of pulse and pause; pair 0 may be a header
    if n < 48:
        return False

    def med(xs):
        return sorted(xs)[len(xs) // 2]
    early = med([v[2 * k] for k in range(1, 17)])
    late = med([v[2 * k] for k in range(n - 16, n)])
    if late * 5 >= early * 3:                    # the last pulses are not under 60 % of the first
        return False
    quarters = [med([v[2 * k] for k in range(1 + (n - 1) * i // 4, 1 + (n - 1) * (i + 1) // 4)]) for i in range(4)]
    if not quarters[0] >= quarters[1] >= quarters[2] >= quarters[3]:
        return False                             # not little by little
    if any(v[2 * k] * 10 > early * 13 for k in range(1, n)):
        return False                             # pulses of more than one length: not a pulse-distance code
    periods = [v[2 * k] + v[2 * k + 1] for k in range(1, n)]
    short = _short_of(periods)
    long_ = _long_of(periods, short, 11, 2)

    def near(p, ref):
        return ref and ref * 17 <= p * 20 <= ref * 23
    if sum(1 for p in periods if near(p, short) or near(p, long_)) * 100 < len(periods) * 97:
        return False                             # pulse + pause is not one of two lengths throughout
    pauses = [v[2 * k + 1] for k in range(1, n) if near(v[2 * k] + v[2 * k + 1], short)]
    q = len(pauses) // 4
    if q < 4 or med(pauses[-q:]) * 5 < med(pauses[:q]) * 6:
        return False                             # the pauses did not grow as the pulses shrank
    for k in range(1, n):
        d = early - v[2 * k]
        if d > 0 and v[2 * k + 1] > d + early // 2:
            v[2 * k] += d
            v[2 * k + 1] -= d
    return True


def raw_read(timings):
    """timings -> (kind, frames) or None. kind: 'D' pulse distance, 'W' pulse width, 'M' both the
    pulse and the pause carry a bit, 'B' bi-phase / run-length (the levels, half bit by half bit),
    'T' not bit-coded: frames is then the list of the durations' buckets. Else frames is a list of
    (header mark bucket, header space bucket, bits), the bits a list of 0 / 1."""
    v = raw_as_heard(timings)
    if not v:
        return None
    raw_unfade(v)
    marks, spaces = v[0::2], v[1::2]
    ms = _short_of(marks)
    ss = _short_of(spaces) if spaces else ms
    ml = sl = 0
    kind = "D"
    for soft in (False, True):
        frames = _frames(v, ms, ss, ml, soft)
        am = [m for f in frames for m, _ in f[2]] + [f[3] for f in frames if f[3]]
        asp = [s for f in frames for _, s in f[2]]
        ml = _long_of(am, ms, 17, 5) if am else 0
        sl = _long_of(asp, ss, 11, 2) if asp else 0
        n_ml = sum(1 for m in am if ml and m * m > ms * ml)
        n_sl = sum(1 for s in asp if sl and s * s > ss * sl)
        m_varies = n_ml >= 2 and n_ml * 16 > len(am)
        s_varies = n_sl >= 2 and n_sl * 16 > len(asp)
        if soft or not m_varies:
            break
        # long pulses only where a frame begins: they are its header, not bits
        lead = sum(1 for f in frames if not f[0] and ((f[2] and f[2][0][0] * f[2][0][0] > ms * ml) or (not f[2] and f[3] * f[3] > ms * ml)))
        if lead != n_ml:
            break
    if m_varies and not s_varies:
        kind = "W"
    elif m_varies and s_varies:
        fit = sum(1 for m in am if 1 <= (m + ms // 2) // ms <= 4 and abs(m - (m + ms // 2) // ms * ms) * 10 <= ms * 3)
        fit += sum(1 for s in asp if 1 <= (s + ss // 2) // ss <= 4 and abs(s - (s + ss // 2) // ss * ss) * 10 <= ss * 3)
        lo, hi = min(ms, ss), max(ms, ss)
        kind = "B" if hi * 5 <= lo * 8 and fit * 16 >= (len(am) + len(asp)) * 15 else "M"

    def long_m(m):
        return 1 if ml and m * m > ms * ml else 0

    def long_s(s):
        return 1 if sl and s * s > ss * sl else 0

    out = []
    for hm, hs, syms, tail in frames:
        bits = []
        if kind == "D":
            bits = [long_s(s) for _, s in syms]
        elif kind == "W":
            bits = [long_m(m) for m, _ in syms] + ([long_m(tail)] if tail else [])
        elif kind == "M":
            for m, s in syms:
                bits += [long_m(m), long_s(s)]
            if tail:
                bits.append(long_m(tail))
        else:
            for m, s in syms:
                bits += [1] * max(1, min(4, (m + ms // 2) // ms)) + [0] * max(1, min(4, (s + ss // 2) // ss))
            if tail:
                bits += [1] * max(1, min(4, (tail + ms // 2) // ms))
        if bits:                                       # (none: a repeat mark, a stray pulse)
            out.append((raw_bucket(hm) if hm else 0, raw_bucket(hs) if hs else 0, bits))

    def again(a, b):                                   # frame a is frame b once more, or its cut-off start
        return a[2] == b[2][:len(a[2])] and abs(a[0] - b[0]) <= 2 and abs(a[1] - b[1]) <= 2

    # what is sent over and over while the key is held counts once: the shortest run of frames
    # that the whole signal repeats (only the last frame may be cut off)
    for period in range(1, len(out)):
        if all(again(out[i], out[i - period]) and (len(out[i][2]) == len(out[i - period][2]) or i + 1 == len(out))
               for i in range(period, len(out))):
            del out[period:]
            break
    del out[RAW_MAX_FRAMES:]
    if sum(len(f[2]) for f in out) < RAW_MIN_BITS:
        return "T", [raw_bucket(d) for d in v[:RAW_MAX_TIMING_SIG]]
    return kind, out


def raw_signature(read):
    """The reader's result as one word of the index: 'T' + a bucket per duration, or the kind +
    per frame <header mark bucket><header space bucket><bits, base 62>:<the bits, 6 to a letter>,
    frames joined by ','."""
    kind, frames = read
    if kind == "T":
        return "T" + "".join(DIGITS[b] for b in frames)
    parts = []
    for hm, hs, bits in frames:
        word = ""
        for i in range(0, len(bits), 6):
            six = bits[i:i + 6] + [0] * 5
            word += DIGITS64[six[0] << 5 | six[1] << 4 | six[2] << 3 | six[3] << 2 | six[4] << 1 | six[5]]
        parts.append(DIGITS[hm] + DIGITS[hs] + b62(len(bits)) + ":" + word)
    return kind + ",".join(parts)


def database_version(root, commit, date):
    if not (commit and date):
        try:
            out = subprocess.run(
                ["git", "--no-pager", "-c", "core.fsmonitor=false", "-C", root, "log", "-1", "--format=%H %cI"],
                capture_output=True, text=True, timeout=30, check=True,
                env={"PATH": os.environ.get("PATH", "/usr/bin:/bin"), "GIT_CONFIG_NOSYSTEM": "1", "GIT_TERMINAL_PROMPT": "0",
                     "HOME": "/nonexistent"}).stdout.split()
            if len(out) == 2 and all(c in "0123456789abcdef" for c in out[0]):
                commit, date = commit or out[0], date or out[1]
        except (OSError, subprocess.SubprocessError):
            pass
    commit = "".join(c for c in (commit or "unknown") if c.isalnum())[:40] or "unknown"
    date = "".join(c for c in (date or "unknown") if c.isalnum() or c in "-:+T")[:32] or "unknown"
    return commit, date


def build_index(files, commit, date):
    listed = []                                   # (path, buttons)
    groups = defaultdict(dict)                    # (protocol, address) -> {file#: {command: name}}
    raws = []                                     # (file#, [(signature, name)])
    for rel, full in files:
        with open(full, "rb") as f:
            signals = parse_ir(f.read(MAX_FILE_BYTES))
        entries, heard = [], {}
        for s in signals:
            if s.get("type") == "raw":            # looked up by likeness: what it reads as; once per file
                read = raw_read(s["data"])
                if read:
                    heard.setdefault(raw_signature(read), clean_name(s["name"]))
                continue
            if s.get("type") != "parsed":
                continue
            key = canonical(s["protocol"], hex_le(s.get("address", "")), hex_le(s.get("command", "")))
            if key:
                entries.append((key, clean_name(s["name"])))
        if not entries and not heard:
            continue                              # nothing to look up
        number = len(listed)
        listed.append((rel, len(signals)))
        if heard:
            raws.append((number, list(heard.items())))
        for (protocol, address, command), name in entries:
            groups[(protocol, address)].setdefault(number, {}).setdefault(command, name)

    # the name a code mostly goes by among the files of its group
    usual, used = {}, Counter()
    for key, by_file in groups.items():
        votes = defaultdict(Counter)
        for commands in by_file.values():
            for command, name in commands.items():
                votes[command][name] += 1
        usual[key] = {c: sorted(v.items(), key=lambda kv: (-kv[1], kv[0]))[0][0] for c, v in votes.items()}
        used.update(usual[key].values())
    names = [n for n, _ in sorted(used.items(), key=lambda kv: (-kv[1], kv[0]))]
    name_no = {n: i for i, n in enumerate(names)}
    codes = sum(len(u) for u in usual.values())

    n_raws = sum(len(r) for _, r in raws)
    out = ["OPTIC-IRDB-INDEX 2", "commit " + commit, "date " + date,
           "count %d %d %d %d %d" % (len(files), len(listed), len(groups), codes, n_raws), "N %d" % len(names)]
    out += names
    out.append("F %d" % len(listed))
    last = None
    for rel, buttons in listed:
        folder, name = os.path.split(rel)
        if folder != last:
            out.append("/" + folder)
            last = folder
        out.append("%s\t%d" % (name[:-3], buttons))
    for key in sorted(groups):
        by_file = groups[key]
        commands = sorted(usual[key])
        code_no = {c: i for i, c in enumerate(commands)}
        out.append("G %s %x %d" % (key[0], key[1], len(by_file)))
        out.append(" ".join("%x:%s" % (c, b62(name_no[usual[key][c]])) for c in commands))
        for number in sorted(by_file):
            out.append(b62(number) + " " + " ".join(b62(code_no[c]) for c in sorted(by_file[number])))
    raw_from = len(out)
    for number, words in raws:
        out.append("R %s %d" % (b62(number), len(words)))
        before = ""
        for word, name in words:
            share = 0
            while share < min(61, len(word), len(before)) and word[share] == before[share]:
                share += 1
            out.append(DIGITS[share] + word[share:] + "\t" + name)
            before = word
    raw_bytes = sum(len(line) + 1 for line in out[raw_from:])
    return ("\n".join(out) + "\n").encode("ascii"), len(listed), len(groups), codes, n_raws, raw_bytes


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("database", help="a clone of Flipper-IRDB")
    ap.add_argument("--index", default=os.path.join(here, "..", "assets", "ir", "irdb-index.txt"),
                    help="where the lookup list goes (default: assets/ir/irdb-index.txt); '' for none")
    ap.add_argument("--commit", default="", help="the database's commit (default: asked of git)")
    ap.add_argument("--date", default="", help="that commit's ISO date (default: asked of git)")
    args = ap.parse_args()
    if not os.path.isdir(args.database):
        sys.exit("not a folder: " + args.database)
    t0 = time.time()
    commit, date = database_version(args.database, args.commit, args.date)
    files = ir_files(args.database)
    if not files:
        sys.exit("no .ir files under " + args.database)
    print("Flipper-IRDB %s (%s): %d .ir files" % (commit[:12], date, len(files)))
    if args.index:
        text, listed, groups, codes, raws, raw_bytes = build_index(files, commit, date)
        os.makedirs(os.path.dirname(os.path.abspath(args.index)), exist_ok=True)
        with open(args.index + ".tmp", "wb") as f:
            f.write(text)
        os.replace(args.index + ".tmp", args.index)
        print("%s: %d bytes (%d gzipped); %d files with a button to look up, %d groups, %d codes; %d raw recordings in %d bytes"
              % (os.path.normpath(args.index), len(text), len(gzip.compress(text, 9)), listed, groups, codes, raws, raw_bytes))
    print("%.1f s" % (time.time() - t0))


if __name__ == "__main__":
    main()

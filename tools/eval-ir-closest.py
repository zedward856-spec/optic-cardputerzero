#!/usr/bin/env python3
"""Measures "Find my remote" by closest match on a clone of Flipper-IRDB: how often a remote
whose buttons are raw recordings is found again from one, two or three of its presses.

    python3 -I tools/eval-ir-closest.py ~/.cache/irdb/Flipper-IRDB [--metric bytes+] [--presses 1,2,3]

For every file with raw recordings, k of them are taken out ("the presses") and looked up among
all the recordings that are left, the file's own other ones included: so the very press is never
in the list, as with an air conditioner whose every state is another signal. Recordings that
read the same within a file count once (as in the index).

The reader and the signature are the index maker's (tools/make-ir-index.py); the matching below
follows ir_raw_match in src/view/velvet/ir.cpp rule for rule (`ir_selftest --closest <clone>`
runs the same measurement with the app's own code, and the numbers must agree).

Metrics (--metric, to compare them):
    hamming   differing bits
    bytes     differing bytes (8 bits from the start of each frame)
    bytes+    differing bytes; a frame's last byte is not counted when another byte of that
              frame differs too (a checksum follows what it sums); ties by differing bits.
              This is what the app uses.
Standard library only; the database is only read.
"""
import argparse
import importlib.util
import os
import sys
import time
from collections import defaultdict

HERE = os.path.dirname(os.path.abspath(__file__))
_spec = importlib.util.spec_from_file_location("make_ir_index", os.path.join(HERE, "make-ir-index.py"))
mk = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(mk)

HEADER_SLACK = 2          # header buckets may be this far apart (a quarter octave each)
REUSE = 1                 # what it costs a file when two different presses fall on one recording
LEVEL_SLACK = 3           # frames of levels (kind B) end with a pulse of 1 to 4 units: their lengths may differ by 3


class Rec:
    __slots__ = ("file", "name", "kind", "frames", "key", "at")

    def __init__(self, file, name, read):
        self.file, self.name, self.kind = file, name, read[0]
        if self.kind == "T":
            self.frames = tuple(read[1])
            self.key = ("T", len(self.frames))
        else:
            self.frames = tuple((hm, hs, len(bits), int("".join(map(str, bits)), 2)) for hm, hs, bits in read[1])
            self.key = (self.kind,) + tuple(f[2] for f in self.frames)


def keys_near(key):
    """The structures a press of this structure is compared with: its own, and the last frame one
    bit (one duration) shorter or longer, for a receiver that clips the end."""
    last = key[-1]
    reach = LEVEL_SLACK if key[0] == "B" else 1
    return [key[:-1] + (n,) for n in range(max(1, last - reach), last + reach + 1)]


def frame_distance(n1, b1, n2, b2, metric, levels=False):
    """(distance, differing bits) between two frames of n1 / n2 bits (n1 and n2 at most 1 apart;
    frames of levels: at most LEVEL_SLACK, and the shorter one goes on with silence)."""
    extra = 0
    if levels:
        b1 <<= max(n1, n2) - n1
        b2 <<= max(n1, n2) - n2
        n1 = n2 = max(n1, n2)
    if n1 != n2:
        extra = 1
        if n1 > n2:
            b1 >>= 1
            n1 -= 1
        else:
            b2 >>= 1
    x = b1 ^ b2
    ham = bin(x).count("1")
    if metric == "hamming":
        return ham + extra, ham + extra
    pad = -n1 % 8
    x <<= pad                                    # whole bytes from the start of the frame
    nbytes = (n1 + pad) // 8
    last = 1 if x & 0xFF else 0
    others = 0
    x >>= 8
    while x:
        if x & 0xFF:
            others += 1
        x >>= 8
    if metric == "bytes":
        return others + last + extra, ham + extra
    if nbytes < 3:
        return others + last + extra, ham + extra
    return others + (last if not others else 0) + extra, ham + extra


def distance(a, b, metric):
    """None if the two recordings are not of one structure, else (distance, differing bits)."""
    if a.kind != b.kind or len(a.frames) != len(b.frames):
        return None
    if a.kind == "T":
        d = sum(1 for x, y in zip(a.frames, b.frames) if abs(x - y) > 1) + abs(len(a.frames) - len(b.frames))
        return d, d
    total = bits = 0
    for i, (fa, fb) in enumerate(zip(a.frames, b.frames)):
        if abs(fa[0] - fb[0]) > HEADER_SLACK or abs(fa[1] - fb[1]) > HEADER_SLACK:
            return None
        if fa[2] != fb[2] and (i + 1 != len(a.frames) or abs(fa[2] - fb[2]) > (LEVEL_SLACK if a.kind == "B" else 1)):
            return None
        d, h = frame_distance(fa[2], fa[3], fb[2], fb[3], metric, a.kind == "B")
        total += d
        bits += h
    return total, bits


def fixed_distance(p, group):
    """Differing bytes between a press and what all of a file's like recordings have in common
    (the bits that change among them, a state or a checksum, are left out)."""
    if p.kind == "T":
        return 0
    total = 0
    for i, fp in enumerate(p.frames):
        n = min([fp[2]] + [r.frames[i][2] for r in group])
        vals = [r.frames[i][3] >> (r.frames[i][2] - n) for r in group]
        if p.kind == "B":                              # levels: lengths differ at the end, by silence
            n = max([fp[2]] + [r.frames[i][2] for r in group])
            vals = [r.frames[i][3] << (n - r.frames[i][2]) for r in group]
            mine = fp[3] << (n - fp[2])
        else:
            mine = fp[3] >> (fp[2] - n)
        var = 0
        for v in vals:
            var |= v ^ vals[0]
        x = ((mine ^ vals[0]) & ~var) << (-n % 8)
        while x:
            if x & 0xFF:
                total += 1
            x >>= 8
    return total


def rank(presses, by_key, hidden, metric, reuse=REUSE, profile=False):
    """[(score, file)], best first. score = (presses the file has nothing like, differing fixed
    bytes, distance, differing bits), summed over the presses."""
    per_file = defaultdict(lambda: [[] for _ in presses])
    groups = defaultdict(lambda: [[] for _ in presses])
    for i, p in enumerate(presses):
        seen = set()
        for key in keys_near(p.key) if p.kind != "T" else [("T", n) for n in (len(p.frames) - 1, len(p.frames), len(p.frames) + 1)]:
            for r in by_key.get(key, ()):
                if id(r) in hidden or id(r) in seen:
                    continue
                seen.add(id(r))
                if p.kind == "T":
                    n = min(len(p.frames), len(r.frames))
                    d = sum(1 for x, y in zip(p.frames[:n], r.frames[:n]) if abs(x - y) > 1) + abs(len(p.frames) - len(r.frames))
                    d = (d, d)
                else:
                    d = distance(p, r, metric)
                if d is not None:
                    per_file[r.file][i].append((d, r.at))
                    groups[r.file][i].append(r)
    out = []
    for f, lists in per_file.items():
        missing = sum(1 for l in lists if not l)      # presses nothing in this file is like
        fixed = sum(fixed_distance(p, groups[f][i]) for i, p in enumerate(presses) if groups[f][i]) if profile else 0
        for l in lists:
            l.sort()
            del l[3:]
        best = None

        def walk(i, used, d, h):
            nonlocal best
            if i == len(lists):
                if best is None or (missing, fixed, d, h) < best:
                    best = (missing, fixed, d, h)
                return
            if not lists[i]:
                return walk(i + 1, used + [0], d, h)
            for (dd, hh), rid in lists[i]:
                again = any(rid == u and presses[j].frames != presses[i].frames for j, u in enumerate(used))
                walk(i + 1, used + [rid], d + dd + (reuse if again else 0), h + hh)

        walk(0, [], 0, 0)
        out.append((best, f))
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("database")
    ap.add_argument("--metric", default="bytes+", choices=["hamming", "bytes", "bytes+"])
    ap.add_argument("--presses", default="1,2,3")
    ap.add_argument("--reuse", type=int, default=REUSE)
    ap.add_argument("--profile", action="store_true", help="an experiment the app does not use: first by the bytes that differ from what all of a file's like recordings share")
    ap.add_argument("--keep-duplicates", action="store_true", help="recordings that read the same stay apart (an easier test)")
    ap.add_argument("--dump", default="", help="write distance,right-folder,own-file per trial to this file")
    args = ap.parse_args()
    files = mk.ir_files(args.database)
    recs, buttons, per_file = [], {}, defaultdict(list)
    signals = unread = 0
    for rel, full in files:
        with open(full, "rb") as f:
            sigs = mk.parse_ir(f.read(mk.MAX_FILE_BYTES))
        buttons[rel] = len(sigs)
        seen = set()
        for s in sigs:
            if s.get("type") != "raw":
                continue
            signals += 1
            read = mk.raw_read(s["data"])
            if not read:
                unread += 1
                continue
            word = mk.raw_signature(read)
            if word in seen and not args.keep_duplicates:
                continue
            seen.add(word)
            r = Rec(rel, mk.clean_name(s["name"]), read)
            r.at = len(recs)
            recs.append(r)
            per_file[rel].append(r)
    by_key = defaultdict(list)
    for r in recs:
        by_key[r.key].append(r)
    kinds = defaultdict(int)
    for r in recs:
        kinds[r.kind] += 1
    print("%d .ir files, %d with raw recordings; %d raw recordings (those that read the same within a file once); kinds %s"
          % (len(files), len(per_file), len(recs), dict(sorted(kinds.items()))))
    folder = os.path.dirname
    dump = open(args.dump, "w") if args.dump else None
    for k in [int(x) for x in args.presses.split(",")]:
        for scope in ("all", "ACs"):
            n = none = top1 = top5 = tie_ok = single = fold1 = fold5 = findable = exact = 0
            ties = []
            t_all = 0.0
            for rel, own in per_file.items():
                if scope == "ACs" and not rel.startswith("ACs/"):
                    continue
                if len(own) < k:
                    continue
                trials = []
                for i in range(len(own)):                    # every recording once as the first press, the next ones after it
                    trials.append([own[(i + j) % len(own)] for j in range(k)])
                for presses in trials:
                    n += 1
                    findable += 1 if len(own) > k else 0
                    t0 = time.perf_counter()
                    ranked = rank(presses, by_key, {id(p) for p in presses}, args.metric, args.reuse, args.profile)
                    ranked.sort(key=lambda sf: (sf[0], -buttons[sf[1]], sf[1]))
                    t_all += time.perf_counter() - t0
                    if not ranked:
                        none += 1
                        continue
                    order = [f for _, f in ranked]
                    best = ranked[0][0]
                    tied = [f for s, f in ranked if s == best]
                    ties.append(len(tied))
                    at = order.index(rel) if rel in order else -1
                    top1 += at == 0
                    exact += best[1:3] == (0, 0) and best[0] == 0
                    top5 += 0 <= at < 5
                    tie_ok += rel in tied
                    single += rel in tied and len(tied) <= 3
                    fold1 += folder(order[0]) == folder(rel)
                    fold5 += any(folder(f) == folder(rel) for f in order[:5])
                    if dump and scope == "all":
                        dump.write("%d %d %d %d %d %d %d %d\n" % (k, best[0], best[1], best[2], best[3], folder(order[0]) == folder(rel), order[0] == rel or rel in tied,
                                                           sum(f[2] for p in presses for f in (p.frames if p.kind != "T" else [(0, 0, len(p.frames))]))))
            if not n:
                continue
            ties.sort()
            pct = lambda x: "%5.1f%%" % (100.0 * x / n)
            print("%d press%s, %-3s (%5d trials, %d with something of the file left): own file first %s, in the first five %s, among the best-tied %s"
                  " (and at most 3 tied %s); its folder first %s, in the first five %s; the first file has the very presses %s; nothing found %s; tied at the top: median %d, 90%% %d, max %d; %.3f ms a lookup"
                  % (k, "" if k == 1 else "es", scope, n, findable, pct(top1), pct(top5), pct(tie_ok), pct(single), pct(fold1), pct(fold5), pct(exact), pct(none),
                     ties[len(ties) // 2] if ties else 0, ties[len(ties) * 9 // 10] if ties else 0, ties[-1] if ties else 0, 1000 * t_all / n))


if __name__ == "__main__":
    main()

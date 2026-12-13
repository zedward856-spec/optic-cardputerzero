#!/usr/bin/env python3
"""Builds the "extra remotes" packs for the Remote page and the manifest that lists them: the
tree that is published as github.com/zedward856-spec/optic-remotes.

    python3 -I tools/make-ir-packs.py --out ~/optic-remotes \\
        --flipper ~/.cache/irdb/Flipper-IRDB --smartir ~/.cache/irdb/SmartIR

What it writes under --out (everything else there, README.md and LICENSE, is kept by hand):

    packs.json                              the manifest the app reads (see MANIFEST below)
    packs/flipper-irdb/flipper-irdb.tar.gz  Flipper-IRDB's .ir files and nothing else (no
                                            "_Converted_" copy, no pictures): what "Download all
                                            remotes" fetches. Laid out like GitHub's own archive
                                            (one top folder), so the app unpacks both the same way.
    packs/smartir/smartir.tar.gz            SmartIR's codes as Flipper .ir files:
        smartir/db/<Kind>/<Brand>/<Brand>_<Model>_<SmartIR number>.ir
        smartir/index/000.txt ...           lookup lists for "Find my remote", in pieces (each a
                                            whole list as tools/make-ir-index.py writes it), so
                                            the device never holds more than one piece in memory
        smartir/PACK                        id, version and counts, one "key value" a line
        smartir/LICENSE, ATTRIBUTION.md     the licence travels with every copy, onto the device too
    packs/<id>/LICENSE, ATTRIBUTION.md      the source's licence text and where it came from
    packs/<id>/CONVERSION.txt               what went in, what came out, what was left out and why

Why one archive a pack: SmartIR's 160 000 codes are 150 MB as .ir text but about 9 MB gzipped
(an air conditioner's states differ in a few bits each), so a pack is one small download, one
checksum, and works offline afterwards; fetching models one by one would save nothing.

The archives are made the same way every time (sorted, no dates, no owners): the same sources
give the same bytes and the same sha256.

MANIFEST (packs.json):
    {"format": 1, "updated": "<ISO date>", "packs": [{
        "id": "smartir",                 letters, digits and '-': the folder name here and on the device
        "role": "extra" | "base",        base: the main database ("Download all remotes")
        "title": "...", "description": "one line",
        "source": {"name", "url", "licence", "commit", "date"},
        "version": "<source date>.<source commit, 7>.<converter revision>",
        "date": "<ISO date of the source commit>",
        "counts": {"remotes": n, "buttons": n, "kinds": {"ACs": n, ...}},
        "size": {"download": bytes, "installed": bytes},
        "files": [{"path": "packs/smartir/smartir.tar.gz", "bytes": n, "sha256": "<hex>"}]}]}

Standard library only. The sources are untrusted text: parsed, never run; names are cut down to
what the app accepts (ir_db_name_ok); run this with -I.
"""
import argparse
import gzip
import hashlib
import importlib.util
import io
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import time
from collections import Counter, OrderedDict

HERE = os.path.dirname(os.path.abspath(__file__))
CONVERTER_REVISION = 1
MAX_FILE_BYTES = 3 * 1024 * 1024       # the app reads .ir files up to 4 MB
MAX_BUTTONS = 1200                     # more than this in one remote: one file per mode
MAX_SIGNAL_TIMINGS = 2048
INDEX_PIECE_BUTTONS = 12000            # about this many buttons to a piece of the lookup list
KIND_FOLDERS = {"climate": "ACs", "fan": "Fans", "media_player": "Media_Players", "light": "Lights"}
MODE_WORDS = {"fan_only": "Fan", "heat_cool": "Auto", "auto": "Auto", "cool": "Cool", "heat": "Heat", "dry": "Dry", "fan": "Fan", "off": "Off"}


def load(name, file):
    spec = importlib.util.spec_from_file_location(name, os.path.join(HERE, file))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


convert = load("ir_convert", "ir_convert.py")
mkindex = load("make_ir_index", "make-ir-index.py")


# ---------------------------------------------------------------- names

def safe_part(text, limit=48, fallback="Unknown"):
    """A folder or file name the app will touch: [A-Za-z0-9.+-] and '_' for everything else."""
    out = re.sub(r"[^A-Za-z0-9.+-]+", "_", str(text))
    out = re.sub(r"_+", "_", out).strip("_.")[:limit].strip("_.")
    return out or fallback


def words_of(text):
    """'mediumHigh' -> ['medium', 'High'], 'fan_only' -> ['fan', 'only'], 'super high' -> ['super', 'high']."""
    text = re.sub(r"([a-z])([A-Z])", r"\1 \2", str(text))
    return [w for w in re.split(r"[^A-Za-z0-9.+-]+", text) if w]


def one_word(text):
    """A setting as one word of a button's name: 'mediumHigh' -> 'MediumHigh', 'level1' -> 'Level1'."""
    return "".join(w[:1].upper() + w[1:] for w in words_of(text)) or "?"


def phrase(text):
    """A plain command as a button name: 'volumeUp' -> 'Volume up', 'previousChannel' -> 'Previous channel'."""
    ws = words_of(text)
    if not ws:
        return "?"
    return " ".join([ws[0][:1].upper() + ws[0][1:]] + [w if w.isupper() or any(c.isdigit() for c in w) else w.lower() for w in ws[1:]])


def number_key(text):
    try:
        return (0, float(text), str(text))
    except (TypeError, ValueError):
        return (1, 0.0, str(text))


def is_number(text):
    return number_key(text)[0] == 0


# ---------------------------------------------------------------- SmartIR

def decode_code(value, controller, encoding):
    """One SmartIR code -> (timings, carrier Hz). Raises convert.ConvertError with the reason."""
    if value is None or (isinstance(value, str) and not value.strip()):
        raise convert.ConvertError("empty")
    if controller == "Broadlink" and encoding == "Base64":
        if not isinstance(value, str):
            raise convert.ConvertError("empty")
        if value.strip().lower().startswith("same as"):
            raise convert.ConvertError("a note, not a code")
        timings, repeats, closing = convert.broadlink_decode(value)
        if repeats:                                # sent again and again: written out, the closing pause between
            gap = min(max(closing, 20000), 120000)
            again = min(repeats, 7)
            if (len(timings) + 1) * (again + 1) <= MAX_SIGNAL_TIMINGS:
                once = list(timings)
                for _ in range(again):
                    timings = timings + [gap] + once
        return timings, 38000
    if encoding == "Pronto":
        return convert.pronto_decode(value)
    if encoding == "Raw" and controller in ("ESPHome", "LOOKin"):
        return convert.signed_raw_decode(value), 38000
    if controller == "Xiaomi":
        raise convert.ConvertError("Xiaomi's packed format (not decoded here)")
    raise convert.ConvertError("encoding %s / %s (not decoded here)" % (controller, encoding))


def flatten(node, path=()):
    if isinstance(node, dict):
        for k, v in node.items():
            yield from flatten(v, path + (str(k),))
    elif isinstance(node, list):
        for i, v in enumerate(node):
            yield from flatten(v, path + (str(i + 1),))
    else:
        yield path, node


def climate_buttons(j, decode, skipped):
    """An air conditioner's commands -> [(mode word or "", name, timings, hz)], readable and in order:
    Off, the other single commands, then per mode every temperature, each with its fan speeds
    (and swing positions): "Cool 24 Auto", "Heat 22 High Swing". A setting that changes nothing
    in a mode (the fan speed while drying, say) is left out of the names there."""
    commands = j.get("commands")
    out = []
    modes = [str(m) for m in j.get("operationModes") or []]
    both_autos = "auto" in commands and "heat_cool" in commands
    singles, tables = [], []
    for key, node in commands.items():
        key = str(key)
        if isinstance(node, dict) and (key in modes or all(isinstance(v, dict) for v in node.values())) and node:
            tables.append((key, node))
        else:
            singles.append((key, node))
    singles.sort(key=lambda kv: kv[0] != "off")
    for key, node in singles:
        for path, value in flatten(node, (key,)):
            try:
                timings, hz = decode(value)
            except convert.ConvertError as e:
                skipped[str(e)] += 1
                continue
            out.append(("", " ".join([phrase(path[0])] + [one_word(p) for p in path[1:]]), timings, hz))
    for mode, node in tables:
        word = "HeatCool" if (mode == "heat_cool" and both_autos) else MODE_WORDS.get(mode, one_word(mode))
        rows = []                                  # (temperature, fan, swing or None, timings, hz)
        for path, value in flatten(node):
            try:
                timings, hz = decode(value)
            except convert.ConvertError as e:
                skipped[str(e)] += 1
                continue
            if len(path) == 2 and is_number(path[1]):
                rows.append((path[1], path[0], None, timings, hz))
            elif len(path) == 3 and is_number(path[2]):
                rows.append((path[2], path[0], path[1], timings, hz))
            else:                                  # not a table of temperatures after all
                rows.append((None, " ".join(one_word(p) for p in path), None, timings, hz))
        table = [r for r in rows if r[0] is not None]
        fans = list(OrderedDict.fromkeys(r[1] for r in table))
        swings = list(OrderedDict.fromkeys(r[2] for r in table if r[2] is not None))

        def same_over(index):
            seen = {}
            for r in table:
                key = tuple(v for i, v in enumerate(r[:3]) if i != index)
                if seen.setdefault(key, r[3]) != r[3]:
                    return False
            return True
        drop_swing = len(swings) > 1 and same_over(2)
        drop_fan = len(fans) > 1 and same_over(1)
        named = OrderedDict()
        for temp, fan, swing, timings, hz in sorted(table, key=lambda r: (number_key(r[0]), fans.index(r[1]), swings.index(r[2]) if r[2] is not None else 0)):
            parts = [word, str(temp)]
            if not drop_fan:
                parts.append(one_word(fan))
            if swing is not None and not drop_swing:
                parts.append(one_word(swing))
            named.setdefault(" ".join(parts), (timings, hz))
        for name, (timings, hz) in named.items():
            out.append((word, name, timings, hz))
        for _, name, _, timings, hz in (r for r in rows if r[0] is None):
            out.append((word, word + " " + name, timings, hz))
    return out


def plain_buttons(j, decode, skipped):
    """Fans, media players, lights: every command by its path, "Volume up", "Source HDMI1", "Low"."""
    out = []
    items = list(j.get("commands").items())
    items.sort(key=lambda kv: (str(kv[0]) not in ("off", "on"), str(kv[0]) != "off"))
    for key, node in items:
        for path, value in flatten(node, (str(key),)):
            try:
                timings, hz = decode(value)
            except convert.ConvertError as e:
                skipped[str(e)] += 1
                continue
            parts = [p for p in path if p not in ("default",)] or list(path)
            if parts[0] == "sources":
                parts[0] = "source"
            if len(parts) > 1 and parts[-1] == "1" and isinstance(node, list) and len(node) == 1:
                parts.pop()
            out.append(("", " ".join([phrase(parts[0])] + [p if (p.isupper() or not p.isalnum()) else one_word(p) for p in parts[1:]]), timings, hz))
    return out


def ir_text(header, buttons):
    """A Flipper .ir file. `buttons`: (name, timings, hz)."""
    lines = ["Filetype: IR signals file", "Version: 1"] + ["# " + h for h in header]
    taken = Counter()
    for name, timings, hz in buttons:
        name = "".join(c if 32 <= ord(c) < 127 else "?" for c in name).strip()[:36] or "Button"
        taken[name] += 1
        if taken[name] > 1:
            name = "%s %d" % (name, taken[name])
        lines += ["#", "name: " + name, "type: raw", "frequency: %d" % hz, "duty_cycle: 0.330000", "data: " + " ".join(str(t) for t in timings)]
    return ("\n".join(lines) + "\n").encode("ascii")


def convert_smartir(root, commit, date):
    """-> ({relative path: bytes}, report dict)."""
    files, report = OrderedDict(), OrderedDict()
    skipped, odd = Counter(), Counter()
    files_in = files_out_src = signals_in = signals_out = same_dropped = 0
    file_reasons = Counter()
    kinds = Counter()
    brands = {}                                    # folder, whatever the spelling
    for kind in sorted(KIND_FOLDERS):
        folder = os.path.join(root, "codes", kind)
        if not os.path.isdir(folder):
            continue
        for name in sorted(os.listdir(folder)):
            full = os.path.join(folder, name)
            if not name.endswith(".json") or os.path.islink(full) or not os.path.isfile(full):
                continue
            files_in += 1
            number = safe_part(name[:-5], 12)
            try:
                with open(full, "rb") as f:
                    j = json.loads(f.read(64 << 20).decode("utf-8-sig"))
            except (OSError, ValueError):
                file_reasons["not valid JSON"] += 1
                continue
            if not isinstance(j, dict) or not isinstance(j.get("commands"), dict):
                file_reasons["no commands"] += 1
                continue
            controller, encoding = str(j.get("supportedController")), str(j.get("commandsEncoding"))
            n_leaves = sum(1 for _ in flatten(j["commands"]))
            signals_in += n_leaves
            before = sum(skipped.values())

            def decode(value):
                timings, hz = decode_code(value, controller, encoding)
                ok, why = convert.looks_real(timings)
                if not ok:
                    raise convert.ConvertError("not a plausible signal: " + why)
                if len(timings) > MAX_SIGNAL_TIMINGS:
                    raise convert.ConvertError("too long")
                return timings, hz
            buttons = (climate_buttons if kind == "climate" else plain_buttons)(j, decode, skipped)
            same_dropped += n_leaves - (sum(skipped.values()) - before) - len(buttons)
            if not buttons:
                file_reasons["no code could be converted (%s / %s)" % (controller, encoding)] += 1
                continue
            models = [str(m) for m in (j.get("supportedModels") or []) if str(m).strip()] if isinstance(j.get("supportedModels"), list) else []
            maker = str(j.get("manufacturer") or "Unknown").strip() or "Unknown"
            brand = brands.setdefault((kind, safe_part(maker, 32).lower()), safe_part(maker, 32))
            model_part = ""
            for m in models:
                piece = safe_part(m, 28, "")
                if not piece or piece.lower() in ("unknown", "generic"):
                    continue
                if model_part and len(model_part) + 1 + len(piece) > 34:
                    break
                model_part = model_part + "+" + piece if model_part else piece
            stem = "_".join(p for p in (brand, model_part, number) if p)
            header = ["SmartIR %s/%s.json, converted to raw timings by Optic Suite's tools/make-ir-packs.py" % (kind, number),
                      "Source: https://github.com/smartHomeHub/SmartIR (MIT licence), commit %s" % commit[:12],
                      "Manufacturer: " + "".join(c if 32 <= ord(c) < 127 else "?" for c in maker)[:80],
                      "Models: " + "".join(c if 32 <= ord(c) < 127 else "?" for c in ", ".join(models))[:300],
                      "Recorded with: " + safe_part(controller, 20) + " (" + safe_part(encoding, 20) + ")"]
            whole = ir_text(header, [(n, t, hz) for _, n, t, hz in buttons])
            parts = []
            if len(buttons) > MAX_BUTTONS or len(whole) > MAX_FILE_BYTES:
                modes = list(OrderedDict.fromkeys(m for m, _, _, _ in buttons if m))
                common = [(n, t, hz) for m, n, t, hz in buttons if not m]
                for m in modes:
                    part = common + [(n, t, hz) for mm, n, t, hz in buttons if mm == m]
                    text = ir_text(header + ["Part: " + m + " (of " + ", ".join(modes) + ")"], part)
                    if len(text) > MAX_FILE_BYTES + (1 << 20) - 4096:
                        odd["a mode of one remote is over the app's 4 MB (left out)"] += 1
                        skipped["remote too big for the app"] += len(part) - len(common)
                        continue
                    parts.append((stem + "_" + safe_part(m, 12), text, len(part)))
                odd["remotes split into one file per mode (over %d buttons)" % MAX_BUTTONS] += 1
            else:
                parts.append((stem, whole, len(buttons)))
            if parts:
                files_out_src += 1
            for stem_part, text, n in parts:
                rel = "%s/%s/%s.ir" % (KIND_FOLDERS[kind], brand, stem_part)
                if rel in files:
                    raise SystemExit("two remotes at " + rel)
                files[rel] = text
                kinds[KIND_FOLDERS[kind]] += 1
            signals_out += len(buttons)
    report["source files read"] = files_in
    report["source files converted"] = files_out_src
    report["source files left out"] = dict(file_reasons)
    report["remotes written (.ir files)"] = len(files)
    report["remotes by kind"] = dict(kinds)
    report["codes in the source"] = signals_in
    report["buttons converted"] = signals_out
    report["buttons in the .ir files (a remote split by mode has its Off and the like in each file)"] = sum(d.count(b"\nname:") for d in files.values())
    report["codes that only repeat another button of their remote (a setting that changes nothing; left out)"] = same_dropped
    report["codes left out, by reason"] = dict(skipped.most_common())
    report["notes"] = dict(odd)
    return files, report


# ---------------------------------------------------------------- Flipper-IRDB

def flipper_files(root):
    files = OrderedDict()
    for rel, full in mkindex.ir_files(root):
        with open(full, "rb") as f:
            files[rel] = f.read()
    return files


# ---------------------------------------------------------------- archives

def tar_gz(top, members):
    """A tar.gz of {path under top: bytes}: sorted, no dates, no owners."""
    raw = io.BytesIO()
    with tarfile.open(fileobj=raw, mode="w", format=tarfile.GNU_FORMAT) as tar:
        folders = set()
        for rel in sorted(members):
            parts = (top + "/" + rel).split("/")
            for i in range(1, len(parts)):
                folder = "/".join(parts[:i])
                if folder not in folders:
                    folders.add(folder)
                    info = tarfile.TarInfo(folder)
                    info.type, info.mode = tarfile.DIRTYPE, 0o755
                    tar.addfile(info)
            info = tarfile.TarInfo(top + "/" + rel)
            info.size, info.mode = len(members[rel]), 0o644
            tar.addfile(info, io.BytesIO(members[rel]))
    out = io.BytesIO()
    with gzip.GzipFile(fileobj=out, mode="wb", compresslevel=9, mtime=0, filename="") as gz:
        gz.write(raw.getvalue())
    return out.getvalue()


def index_pieces(files, commit, date, work):
    """The lookup lists of {rel: bytes}, in pieces of about INDEX_PIECE_BUTTONS buttons."""
    shutil.rmtree(work, ignore_errors=True)
    listed = []
    for rel, data in files.items():
        full = os.path.join(work, rel)
        os.makedirs(os.path.dirname(full), exist_ok=True)
        with open(full, "wb") as f:
            f.write(data)
        listed.append((rel, full, data.count(b"\nname:")))
    pieces, cur, n = [], [], 0
    for rel, full, buttons in listed:
        if cur and n + buttons > INDEX_PIECE_BUTTONS:
            pieces.append(cur)
            cur, n = [], 0
        cur.append((rel, full))
        n += buttons
    if cur:
        pieces.append(cur)
    out, totals = OrderedDict(), Counter()
    for i, piece in enumerate(pieces):
        text, in_list, groups, codes, raws, _ = mkindex.build_index(piece, commit, date)
        out["index/%03d.txt" % i] = text
        totals.update({"listed": in_list, "groups": groups, "codes": codes, "raws": raws, "bytes": len(text)})
    shutil.rmtree(work, ignore_errors=True)
    return out, totals


def git_version(root):
    try:
        out = subprocess.run(["git", "--no-pager", "-c", "core.fsmonitor=false", "-C", root, "log", "-1", "--format=%H %cI"],
                             capture_output=True, text=True, timeout=30, check=True,
                             env={"PATH": os.environ.get("PATH", "/usr/bin:/bin"), "GIT_CONFIG_NOSYSTEM": "1", "GIT_TERMINAL_PROMPT": "0", "HOME": "/nonexistent"}).stdout.split()
        if len(out) == 2 and re.fullmatch(r"[0-9a-f]{40}", out[0]) and re.fullmatch(r"[0-9T:+-]{10,32}", out[1]):
            return out[0], out[1][:10]
    except (OSError, subprocess.SubprocessError):
        pass
    return "unknown", "unknown"


def write(path, data):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path + ".tmp", "wb") as f:
        f.write(data)
    os.replace(path + ".tmp", path)


def report_text(title, report, extra):
    lines = [title, "=" * len(title), ""]
    for key, value in list(report.items()) + list(extra.items()):
        if isinstance(value, dict):
            lines.append(key + ":" + ("" if value else " none"))
            for k, v in value.items():
                lines.append("    %-60s %s" % (k, v))
        else:
            lines.append("%s: %s" % (key, value))
    return ("\n".join(lines) + "\n").encode("utf-8")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--out", required=True, help="the publishable tree (a folder; made if missing)")
    ap.add_argument("--flipper", help="a clone of Lucaslhm/Flipper-IRDB")
    ap.add_argument("--smartir", help="a clone of smartHomeHub/SmartIR")
    args = ap.parse_args()
    out = os.path.abspath(args.out)
    work = os.path.join(out, ".build-tmp")
    t0 = time.time()
    packs = []

    def publish(pack_id, role, title, description, source, files, members, report, licence_file, attribution, installed):
        with open(licence_file, "rb") as f:
            licence = f.read(1 << 20)
        members = OrderedDict(members)
        members["LICENSE"] = licence                # the licence goes wherever the pack goes
        members["ATTRIBUTION.md"] = attribution.encode("utf-8")
        installed += len(licence) + len(attribution.encode("utf-8")) if role == "extra" else 0
        archive = tar_gz(pack_id, members)
        rel = "packs/%s/%s.tar.gz" % (pack_id, pack_id)
        write(os.path.join(out, rel), archive)
        write(os.path.join(out, "packs", pack_id, "LICENSE"), licence)
        write(os.path.join(out, "packs", pack_id, "ATTRIBUTION.md"), attribution.encode("utf-8"))
        buttons = sum(d.count(b"\nname:") for d in files.values())
        kinds = Counter(rel_.split("/")[0] for rel_ in files)
        version = "%s.%s.%d" % (source["date"], source["commit"][:7], CONVERTER_REVISION)
        sizes = OrderedDict([("download (tar.gz), bytes", len(archive)), ("installed on the device, bytes", installed),
                             (".ir files as text, bytes", sum(len(d) for d in files.values()))])
        write(os.path.join(out, "packs", pack_id, "CONVERSION.txt"),
              report_text("%s -> %s (version %s)" % (source["name"], rel, version), report, OrderedDict([("sizes", sizes), ("sha256", hashlib.sha256(archive).hexdigest())])))
        packs.append(OrderedDict([
            ("id", pack_id), ("role", role), ("title", title), ("description", description), ("source", source), ("version", version),
            ("date", source["date"]), ("counts", OrderedDict([("remotes", len(files)), ("buttons", buttons), ("kinds", OrderedDict(sorted(kinds.items())))])),
            ("size", OrderedDict([("download", len(archive)), ("installed", installed)])),
            ("files", [OrderedDict([("path", rel), ("bytes", len(archive)), ("sha256", hashlib.sha256(archive).hexdigest())])])]))
        print("%s: %d remotes, %d buttons, %.1f MB as text, %.2f MB to download" % (rel, len(files), buttons, sum(len(d) for d in files.values()) / 1e6, len(archive) / 1e6))
        for key, value in report.items():
            print("    %s: %s" % (key, value))

    if args.flipper:
        commit, date = git_version(args.flipper)
        files = flipper_files(args.flipper)
        report = OrderedDict([("source", ".ir files outside folders whose name starts with '.' or '_' (\"_Converted_\" is a machine-made copy of another database)"),
                              (".ir files taken, unchanged", len(files))])
        publish("flipper-irdb", "base", "Flipper-IRDB", "The main database: TVs, audio, projectors, fans, air conditioners and more",
                OrderedDict([("name", "Flipper-IRDB"), ("url", "https://github.com/Lucaslhm/Flipper-IRDB"), ("licence", "CC0-1.0"), ("commit", commit), ("date", date)]),
                files, files, report, os.path.join(args.flipper, "LICENSE"),
                "# Flipper-IRDB\n\nThe `.ir` files of https://github.com/Lucaslhm/Flipper-IRDB at commit `%s` (%s), unchanged, without the\n"
                "`_Converted_` folder and everything that is not a remote. Flipper-IRDB is dedicated to the public domain\n(CC0 1.0 Universal, see `LICENSE`). Thanks to Lucaslhm and every contributor.\n" % (commit, date),
                sum(len(d) for d in files.values()))
    if args.smartir:
        commit, date = git_version(args.smartir)
        files, report = convert_smartir(args.smartir, commit, date)
        pieces, totals = index_pieces(files, commit, date, work)
        members = OrderedDict(("db/" + rel, data) for rel, data in files.items())
        members.update(pieces)
        buttons = sum(d.count(b"\nname:") for d in files.values())
        version = "%s.%s.%d" % (date, commit[:7], CONVERTER_REVISION)
        members["PACK"] = ("id smartir\nversion %s\nfiles %d\nbuttons %d\nlisted %d\npieces %d\n" % (version, len(files), buttons, totals["listed"], len(pieces))).encode("ascii")
        report["lookup lists (Find my remote)"] = "%d pieces, %d bytes; %d remotes listed, %d recordings to compare by likeness" % (len(pieces), totals["bytes"], totals["listed"], totals["raws"])
        publish("smartir", "extra", "SmartIR", "Air conditioners by model (every mode, temperature and fan speed), fans, media players, lights",
                OrderedDict([("name", "SmartIR"), ("url", "https://github.com/smartHomeHub/SmartIR"), ("licence", "MIT"), ("commit", commit), ("date", date)]),
                files, members, report, os.path.join(args.smartir, "LICENSE"),
                "# SmartIR\n\nConverted from the device code files (`codes/`) of https://github.com/smartHomeHub/SmartIR at commit `%s` (%s).\n"
                "SmartIR is Copyright (c) 2019 Vassilis Panos and contributors, under the MIT licence (see `LICENSE`, which\nmust stay with every copy). "
                "The codes were turned into Flipper `.ir` files with raw timings by\n`tools/make-ir-packs.py` of Optic Suite; what was left out and why is in `CONVERSION.txt`.\n" % (commit, date),
                sum(len(d) for name, d in members.items() if name != "PACK"))
    manifest = OrderedDict([("format", 1), ("updated", time.strftime("%Y-%m-%d", time.gmtime())), ("packs", packs)])
    write(os.path.join(out, "packs.json"), (json.dumps(manifest, indent=1) + "\n").encode("utf-8"))
    print("packs.json: %d packs; %.1f s" % (len(packs), time.time() - t0))


if __name__ == "__main__":
    main()

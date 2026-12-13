"""Other databases' infrared codes -> timings in microseconds (pulse first, then pause, ...).

Used by tools/make-ir-packs.py; `python3 -I tools/ir_convert.py --selftest` checks every decoder
against signals built here from known protocols. Standard library only. Everything read is
treated as untrusted text: it is parsed, never run, and what does not look like a signal is
refused with a reason (ConvertError) that the pack maker counts.

  Broadlink packets (SmartIR "Broadlink" / "Base64"; the format of the python-broadlink project's
  protocol notes): byte 0 is the kind (0x26 infrared; 0xb2 / 0xd7 are 433 / 315 MHz radio and are
  refused), byte 1 how many more times it is sent, bytes 2-3 the payload's length (little-endian),
  then the durations, pulse first, each a count of 2^-15 s units, in practice microseconds * 269 /
  8192 (so one unit is 8192/269 = 30.45 us, NOT 269/8192 ms: with that reading every NEC header
  in SmartIR comes out at 9.7 ms instead of 9.0): one byte, or 0x00 followed by a big-endian
  16-bit value. Packets end with a long closing pause (00 0D 05 by convention), which is dropped;
  where that closing value stands in a pulse's place (the code has one duration too many or too
  few before it) it is dropped together with the pause before it.
  Pronto hex (learned, 0000): word 1 gives the carrier (1000000 / (n * 0.241246) Hz), words 2 and
  3 the number of burst pairs of the once and the repeat part; durations count carrier periods.
  ESPHome / LOOKin "Raw": signed microseconds, positive a pulse, negative a pause.
"""
import base64
import binascii
import re
import sys

BROADLINK_UNIT_NUM, BROADLINK_UNIT_DEN = 8192, 269   # microseconds per unit: 30.45
BROADLINK_CLOSING_US = 60000                             # a "pulse" this long is the closing pause, misplaced
MAX_TIMINGS = 4096
MAX_US = 0x00FFFFFF


class ConvertError(ValueError):
    """Why a code was left out: a few words, counted per reason."""


def _tidy(timings):
    """Pulse first, neighbours of one kind joined, zero-long entries dropped, ends with a pulse."""
    out, last = [], None
    for mark, us in timings:
        if us <= 0:
            continue
        if not out:
            if not mark:
                continue
            out.append(us)
        elif mark == last:
            out[-1] += us
            continue
        else:
            out.append(us)
        last = mark
    if out and not last:
        out.pop()
    if len(out) < 8:
        raise ConvertError("too short to be a signal")
    if len(out) > MAX_TIMINGS:
        raise ConvertError("too long")
    return [min(us, MAX_US) for us in out]


def _unbase64(text):
    """Base64 as SmartIR's files have it: often with too many or too few '=' at the end."""
    compact = "".join(text.split()).rstrip("=")
    if not compact or not re.fullmatch(r"[A-Za-z0-9+/]+", compact):
        raise ConvertError("not base64")
    if len(compact) % 4 == 1:
        compact = compact[:-1]                     # six stray bits
    try:
        return base64.b64decode(compact + "=" * (-len(compact) % 4), validate=True)
    except (binascii.Error, ValueError):
        raise ConvertError("not base64")


def broadlink_decode(text):
    """A Broadlink packet in base64 -> (timings, repeats, closing pause in us). Infrared only."""
    if not isinstance(text, str) or not text.strip():
        raise ConvertError("empty")
    raw = _unbase64(text)
    if len(raw) < 6:
        raise ConvertError("too short to be a signal")
    if raw[0] in (0xB2, 0xD7):
        raise ConvertError("radio (433 / 315 MHz), not infrared")
    if raw[0] != 0x26:
        raise ConvertError("not a Broadlink infrared packet")
    repeats = raw[1]
    length = raw[2] | (raw[3] << 8)
    if length < 4 or 4 + length > len(raw):
        raise ConvertError("Broadlink length field does not fit the packet")
    body, units, i = raw[4:4 + length], [], 0
    while i < len(body):
        v = body[i]
        i += 1
        if v == 0:
            if i + 2 > len(body):
                break                              # (padding)
            v = (body[i] << 8) | body[i + 1]
            i += 2
            if v == 0:
                break
        units.append(v)
    us = [(u * BROADLINK_UNIT_NUM + BROADLINK_UNIT_DEN // 2) // BROADLINK_UNIT_DEN for u in units]
    closing = 0
    if len(us) % 2 == 0 and us:                    # ends with a pause: the closing one
        closing = us.pop()
    elif us and us[-1] >= BROADLINK_CLOSING_US:    # the closing pause in a pulse's place
        closing = us.pop()
        if us:
            us.pop()
    return _tidy([(k % 2 == 0, d) for k, d in enumerate(us)]), repeats, closing


def broadlink_encode(timings, repeats=0):
    """Timings -> a Broadlink packet in base64 (for the self-test and for comparing)."""
    body = bytearray()
    for us in list(timings) + [0x0D05 * BROADLINK_UNIT_NUM // BROADLINK_UNIT_DEN + 1]:
        u = max(1, (us * BROADLINK_UNIT_DEN + BROADLINK_UNIT_NUM // 2) // BROADLINK_UNIT_NUM)
        if u < 256:
            body.append(u)
        else:
            body += bytes([0, min(u, 0xFFFF) >> 8, min(u, 0xFFFF) & 0xFF])
    packet = bytes([0x26, repeats, len(body) & 0xFF, len(body) >> 8]) + bytes(body)
    packet += bytes(-len(packet) % 16)
    return base64.b64encode(packet).decode("ascii")


def pronto_decode(text):
    """Learned Pronto hex -> (timings, carrier in Hz). The once part, then the repeat part once."""
    if not isinstance(text, str):
        raise ConvertError("empty")
    words = text.split()
    if len(words) < 6 or any(not re.fullmatch(r"[0-9A-Fa-f]{4}", w) for w in words):
        raise ConvertError("not Pronto hex")
    w = [int(x, 16) for x in words]
    if w[0] != 0x0000:
        raise ConvertError("Pronto format %04X (not a learned code)" % w[0])
    if w[1] == 0:
        raise ConvertError("Pronto carrier is zero")
    period_us = w[1] * 0.241246
    carrier = int(round(1e6 / period_us))
    pairs = w[2] + w[3]
    if pairs == 0 or 4 + 2 * pairs > len(w):
        raise ConvertError("Pronto length fields do not fit the code")
    timings = [(k % 2 == 0, int(round(n * period_us))) for k, n in enumerate(w[4:4 + 2 * pairs])]
    return _tidy(timings), carrier


def signed_raw_decode(value):
    """ESPHome / LOOKin raw: signed microseconds as a list, a JSON-like "[a, -b, ...]" or "a -b ..."."""
    if isinstance(value, str):
        parts = re.sub(r"[\[\],]", " ", value).split()
    elif isinstance(value, list):
        parts = value
    else:
        raise ConvertError("empty")
    nums = []
    for p in parts:
        try:
            n = int(p)
        except (TypeError, ValueError):
            raise ConvertError("not a list of durations")
        nums.append(n)
    if not nums:
        raise ConvertError("empty")
    if all(n > 0 for n in nums):                   # unsigned: pulse and pause by turns
        return _tidy([(k % 2 == 0, n) for k, n in enumerate(nums)])
    return _tidy([(n > 0, abs(n)) for n in nums])


# ---- reading timings as bytes, to check that a conversion gave a real signal ----

def frames_of(timings):
    """Splits pulse-distance timings into frames: (header mark, header space, bytes LSB first, bits).
    None if the signal is not pulse-distance coded with one short and one long pause."""
    marks = sorted(timings[0::2])
    spaces = sorted(timings[1::2])
    if not spaces:
        return None
    short_m = marks[len(marks) // 4]
    short_s = spaces[len(spaces) // 10]
    frames, cur, header = [], [], (0, 0)
    k = 0
    n = len(timings)
    while k < n:
        m = timings[k]
        s = timings[k + 1] if k + 1 < n else None
        if m > short_m * 3.4 and s is not None and not cur:
            header = (m, s)
        elif s is None or s > short_s * 5.5:
            if cur:
                frames.append((header, cur))
            cur, header = [], (0, 0)
        else:
            cur.append(1 if s > short_s * 1.7 else 0)
        k += 2
    if cur:
        frames.append((header, cur))
    out = []
    for (hm, hs), bits in frames:
        data = bytearray((len(bits) + 7) // 8)
        for i, b in enumerate(bits):
            if b:
                data[i // 8] |= 1 << (i % 8)
        out.append((hm, hs, bytes(data), len(bits)))
    return out


def looks_real(timings):
    """(ok, why not): a plausible infrared signal: pulses and pauses between 80 us and 200 ms."""
    if len(timings) % 2 == 0:
        return False, "does not end with a pulse"
    if min(timings) < 60:
        return False, "a duration under 60 us"
    if max(timings[0::2]) > 60000:                 # (Hitachi's long air conditioner frames open with a 30 ms pulse)
        return False, "a pulse over 60 ms"
    if max(timings) > 400000:
        return False, "a pause over 400 ms"
    return True, ""


# ---- self-test ----

def _nec(address, command, unit=560):
    bits = []
    for byte in (address & 0xFF, ~address & 0xFF, command & 0xFF, ~command & 0xFF):
        bits += [(byte >> i) & 1 for i in range(8)]
    t = [9000, 4500]
    for b in bits:
        t += [unit, 1690 if b else unit]
    t.append(unit)
    return t


def selftest():
    passed = failed = 0

    def check(ok, what):
        nonlocal passed, failed
        print("  %s  %s" % ("ok  " if ok else "FAIL", what))
        if ok:
            passed += 1
        else:
            failed += 1

    def close(a, b, tol):
        return len(a) == len(b) and all(abs(x - y) <= tol for x, y in zip(a, b))

    print("[ir_convert self-test]")
    nec = _nec(0x04, 0x08)
    # Broadlink
    packet = broadlink_encode(nec)
    got, rep, closing = broadlink_decode(packet)
    check(rep == 0 and close(got, nec, 16) and closing > 100000, "Broadlink: NEC 04/08 written as a packet reads back within half a unit (16 us) of every timing")
    f = frames_of(got)
    check(f and len(f) == 1 and f[0][2] == bytes([0x04, 0xFB, 0x08, 0xF7]) and f[0][3] == 32, "Broadlink: and those timings say 04 FB 08 F7")
    # a packet written out by hand: 0x26, no repeat, length 14; 9000 / 4500 us are 296 / 148 units (0x0128 needs the long form)
    by_hand = bytes([0x26, 0x00, 0x0E, 0x00, 0x00, 0x01, 0x28, 0x94, 0x12, 0x12, 0x12, 0x37, 0x12, 0x37, 0x12, 0x00, 0x0D, 0x05]) + bytes(6)
    got, rep, closing = broadlink_decode(base64.b64encode(by_hand).decode())
    check(got == [9014, 4507, 548, 548, 548, 1675, 548, 1675, 548] and closing == 101502,
          "Broadlink: a packet written by hand: 0x0128 units -> 9014 us, 0x94 -> 4507, 0x12 -> 548, 0x37 -> 1675; the closing 0x0D05 pause (101 ms) is dropped: %r" % (got,))
    # a real one, from SmartIR (media_player): NEC as a Broadlink device recorded it
    real = "JgBQAAABKZMUEhQSFDcUEhQSFBIUEhQSFDcUNxQSFDcUNxQ3FDcUNxQSFBIUEhQ3FBIUEhQSFBIUNxQ3FDcUEhQ3FDcUNxQ3FAAFdQABKUkUAA0FAAAAAAAAAAA="
    got, rep, closing = broadlink_decode(real)
    f = frames_of(got)
    check(abs(got[0] - 9000) < 100 and abs(got[1] - 4500) < 50 and f and f[0][2] == bytes([0x04, 0xFB, 0x08, 0xF7]),
          "Broadlink: a packet a real device recorded reads as NEC 04/08 with a %d / %d us header (9000 / 4500 by the book)" % (got[0], got[1]))
    two_byte = bytes([0x26, 0x02, 0x0C, 0x00, 0x60, 0x30, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x00, 0x03, 0x00])
    got, rep, closing = broadlink_decode(base64.b64encode(two_byte + bytes(4)).decode())
    check(rep == 2 and len(got) == 9 and got[0] == 2924 and closing == 23388, "Broadlink: the repeat count (byte 1) is reported; the last pause is the closing one")
    odd = bytes([0x26, 0x00, 0x0D, 0x00, 0x60, 0x30, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x00, 0x0D, 0x05]) + bytes(3)
    got, rep, closing = broadlink_decode(base64.b64encode(odd).decode())
    check(len(got) == 9 and closing == 101502, "Broadlink: a closing pause that stands in a pulse's place goes, with the pause before it")
    check(broadlink_decode(real + "==")[0] == broadlink_decode(real.rstrip("="))[0] == broadlink_decode(real)[0], "Broadlink: too many or too few '=' at the end are forgiven")
    for bad, why in ((base64.b64encode(bytes([0xB2, 0, 4, 0, 1, 2, 3, 4])).decode(), "radio (433 / 315 MHz), not infrared"),
                     (base64.b64encode(bytes([0xD7, 0, 4, 0, 1, 2, 3, 4])).decode(), "radio (433 / 315 MHz), not infrared"),
                     (base64.b64encode(bytes([0x27, 0, 4, 0, 1, 2, 3, 4])).decode(), "not a Broadlink infrared packet"),
                     (base64.b64encode(bytes([0x26, 0, 0xFF, 0x7F, 1, 2, 3, 4])).decode(), "Broadlink length field does not fit the packet"),
                     ("JgA$$$", "not base64"), ("Same as dry-low.", "not base64"), ("", "empty"), (None, "empty"),
                     (base64.b64encode(bytes([0x26, 0, 4, 0, 0x60, 0x30, 0x11, 0x11])).decode(), "too short to be a signal")):
        try:
            broadlink_decode(bad)
            check(False, "Broadlink refuses %r" % (bad,))
        except ConvertError as e:
            check(str(e) == why, "Broadlink refuses %.24r: %s" % (bad, e))
    # Pronto: NEC at 38 kHz (0x006D), one period = 26.3 us
    period = 0x6D * 0.241246
    words = ["0000", "006D", "%04X" % ((len(nec) + 1) // 2), "0000"] + ["%04X" % int(round(us / period)) for us in nec + [40000]]
    got, hz = pronto_decode(" ".join(words))
    check(hz == 38029 and close(got, nec, 14), "Pronto: NEC 04/08 at 006D reads back within half a carrier period, carrier %d Hz" % hz)
    f = frames_of(got)
    check(f and f[0][2] == bytes([0x04, 0xFB, 0x08, 0xF7]), "Pronto: and those timings say 04 FB 08 F7")
    got, hz = pronto_decode("0000 0068 0002 0003 0010 0020 0010 0020 0010 0020 0010 0020 0010 0020 0010 0020 0010 0020 0010 0020 0030 0400")
    check(hz == 39857 and len(got) == 9 and got[0] == 401 and got[1] == 803, "Pronto: once part and repeat part follow each other (0068 -> 39857 Hz, 0x10 periods -> 401 us)")
    for bad, why in (("0100 006D 0001 0000 0010 0020", "Pronto format 0100 (not a learned code)"), ("0000 006D 0040 0000 0010 0020", "Pronto length fields do not fit the code"),
                     ("0000 0000 0001 0000 0010 0020", "Pronto carrier is zero"), ("hello world this is not pronto", "not Pronto hex")):
        try:
            pronto_decode(bad)
            check(False, "Pronto refuses %r" % bad)
        except ConvertError as e:
            check(str(e) == why, "Pronto refuses %.30r: %s" % (bad, e))
    # signed raw
    signed = [n if k % 2 == 0 else -n for k, n in enumerate(nec)]
    check(signed_raw_decode(str(signed)) == nec, "raw (ESPHome): \"[9000, -4500, ...]\" gives the timings as they are")
    check(signed_raw_decode(" ".join(str(n) for n in signed)) == nec, "raw (LOOKin): \"9000 -4500 ...\" the same")
    check(signed_raw_decode(signed + [-30000]) == nec, "raw: a list, and a closing pause is dropped")
    check(signed_raw_decode([-5000] + signed) == nec, "raw: a pause before the first pulse is dropped")
    check(signed_raw_decode([4000, 5000] + signed[1:]) == nec, "raw: two pulses in a row are one pulse")
    for bad, why in (("[1, 2, x]", "not a list of durations"), ("", "empty"), ([500, -500, 500], "too short to be a signal")):
        try:
            signed_raw_decode(bad)
            check(False, "raw refuses %r" % (bad,))
        except ConvertError as e:
            check(str(e) == why, "raw refuses %r: %s" % (bad, e))
    check(looks_real(nec)[0] and not looks_real([9000, 4500, 20, 500, 500])[0] and not looks_real(nec + [500])[0], "plausibility: NEC passes; a 20 us pulse or an even count does not")
    print("[ir_convert self-test] %d passed, %d failed" % (passed, failed))
    return failed


if __name__ == "__main__":
    if "--selftest" in sys.argv:
        sys.exit(1 if selftest() else 0)
    sys.exit(__doc__)

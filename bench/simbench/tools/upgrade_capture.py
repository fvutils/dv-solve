#!/usr/bin/env python3
"""Rewrite the problem images of a DVS_CAPTURE file from format 6 to 9.

    upgrade_capture.py OLD.dvscap NEW.dvscap

A capture holds problem images (src/c/dvs_problem.h), which a library reads
only in its own format (DVS_PROBLEM_FORMAT_VERSION), so a capture kept as a
bench stops loading when the format changes. Between 6 and 9 a problem without
foreachs differs in two ways: the header gained two empty lists, and an
ArraySpec grew and moved two fields. The calls are copied as they are.

After it, run dvs_capture_replay on NEW: "check 0 mismatches" says this solver
still gives the recorded values. If only values differ because the sampler
changed, check the new ones and record them:

    DVS_VALIDATE=1 dvs_capture_replay --passes 1 NEW     # no "result" mismatch
    DVS_CAPTURE=NEWER dvs_capture_replay --passes 1 NEW

When the format changes again, extend this (src/c/dvs_image.c pins the layout).
"""
import struct
import sys

FILE_MAGIC, IMAGE_MAGIC, NULL = b"DVSCAP2\n", 0x50535644, 0xFFFFFFFF
OLD, NEW = 6, 9
REC = struct.Struct("<cIBQ")                 # 'H' id canonical size
OLD_ARRAY = struct.Struct("<IIIBBBBII")      # next id width signed kind order size_random slot pad
NEW_ARRAY = struct.Struct("<IIIBBBBIHHII")   # next id width signed kind size_random pad slot
                                             # order pad import_spec pad


def upgrade_image(img):
    w = struct.unpack_from("<26I", img)
    if w[1] != OLD:
        raise SystemExit("image format %d: this tool reads %d" % (w[1], OLD))
    if w[18]:
        raise SystemExit("the problem has foreachs: not supported")
    pool, n_arrays, ref = bytearray(img[104:]), w[16], w[17]
    arrays = []
    for _ in range(n_arrays):
        a = OLD_ARRAY.unpack_from(pool, ref)
        arrays.append(a)
        ref = a[0]
    if arrays:
        # Nothing but the list refers to an ArraySpec: append the new ones.
        pool += bytes(-len(pool) % 8)
        head = len(pool)
        for k, (_, aid, width, signed, kind, order, size_random, slot, _) in enumerate(arrays, 1):
            nxt = head + k * NEW_ARRAY.size if k < n_arrays else NULL
            pool += NEW_ARRAY.pack(nxt, aid, width, signed, kind, size_random, 0, slot,
                                   order, 0, NULL, 0)
        struct.pack_into("<2I", pool, 0, len(pool) - 16, len(pool) - 16)   # capacity, used
        img = img[:68] + struct.pack("<I", head) + img[72:]
    return (img[:4] + struct.pack("<I", NEW) + img[8:100]
            + struct.pack("<5I", 0, NULL, 0, NULL, 0) + bytes(pool))


def upgrade(data):
    if not data.startswith(FILE_MAGIC):
        raise SystemExit("not a DVS_CAPTURE file")
    out, done, at, n = b"", 0, len(FILE_MAGIC), 0
    while (at := data.find(b"H", at)) >= 0 and at + REC.size + 8 <= len(data):
        _, hid, canonical, size = REC.unpack_from(data, at)
        body = at + REC.size
        # Other records may hold an 'H' byte: an image has its magic after it.
        if (canonical > 1 or size > len(data) - body
                or struct.unpack_from("<I", data, body)[0] != IMAGE_MAGIC):
            at += 1
            continue
        img = upgrade_image(data[body:body + size])
        out += data[done:at] + REC.pack(b"H", hid, canonical, len(img)) + img
        at = done = body + size
        n += 1
    return out + data[done:], n


if __name__ == "__main__":
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    with open(sys.argv[1], "rb") as fp:
        new, count = upgrade(fp.read())
    with open(sys.argv[2], "wb") as fp:
        fp.write(new)
    print("%d images upgraded" % count)

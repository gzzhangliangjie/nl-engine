#!/usr/bin/env python3
# M-TOOL0 independent verification (python twin, no dependency on bake-bc7).
# Validates the baked .ktx2 container byte-by-byte against the KTX2 spec +
# thirdparty/ktx-format/VENDOR.md contract, checks log anchors and evidence
# PNGs. Exit 0 = all green.
import argparse
import os
import struct
import sys

KTX2_ID = bytes([0xAB, 0x4B, 0x54, 0x58, 0x20, 0x32, 0x30, 0xBB, 0x0D, 0x0A, 0x1A, 0x0A])

failures = []


def check(cond, msg):
    if cond:
        print("  OK  " + msg)
    else:
        failures.append(msg)
        print("  FAIL " + msg)


def verify_ktx2(path):
    data = open(path, "rb").read()
    print("== container: %s (%d bytes)" % (path, len(data)))
    check(data[:12] == KTX2_ID, "identifier is KTX2")
    vk_format, type_size, w, h, depth, layers, faces, levels, scheme = \
        struct.unpack_from("<9I", data, 12)
    check(vk_format == 146, "vkFormat=146 (BC7_SRGB), got %d" % vk_format)
    check(type_size == 1, "typeSize=1, got %d" % type_size)
    check(w > 0 and h > 0, "pixelWidth/Height positive (%dx%d)" % (w, h))
    check(depth == 0, "pixelDepth=0 (2D)")
    check(layers == 0, "layerCount=0 (single layer)")
    check(faces == 1, "faceCount=1")
    check(0 < levels <= 32, "levelCount in 1..32, got %d" % levels)
    check(scheme == 0, "supercompressionScheme=0")

    dfd_off, dfd_len = struct.unpack_from("<2Q", data, 48)
    kvd_off, kvd_len = struct.unpack_from("<2Q", data, 64)
    check(kvd_len == 0, "no key/value data")
    check(dfd_len == 44, "DFD length 44 (BC7 single sample), got %d" % dfd_len)
    total, = struct.unpack_from("<I", data, dfd_off)
    check(total == 44, "dfdTotalSize=44, got %d" % total)
    # word1: vendorId(0)|descriptorType(0); word2: version(1.3=2)<<16|blockSize(40)
    w1, w2 = struct.unpack_from("<2I", data, dfd_off + 4)
    check(w1 == 0, "vendorId/descriptorType = KHRONOS/basicformat")
    check(w2 == 40 | (2 << 16), "descriptorBlockSize=40 + version 1.3, got 0x%X" % w2)
    model, = struct.unpack_from("<I", data, dfd_off + 12)
    check(model & 0xFF == 134, "colorModel=KHR_DF_MODEL_BC7(134), got %d" % (model & 0xFF))
    check((model >> 8) & 0xFF == 1, "colorPrimaries=BT709(1)")
    check((model >> 16) & 0xFF == 2, "transferFunction=SRGB(2)")
    check((model >> 24) & 0xFF == 0, "flags=ALPHA_STRAIGHT(0)")
    tbd, = struct.unpack_from("<I", data, dfd_off + 16)
    check((tbd & 0xFF) == 3 and ((tbd >> 8) & 0xFF) == 3, "texelBlockDimension 4x4")
    bp0, = struct.unpack_from("<I", data, dfd_off + 20)
    check(bp0 == 16, "bytesPlane0=16 (BC7 block size)")
    sample0, = struct.unpack_from("<I", data, dfd_off + 28)
    check((sample0 >> 8) & 0xFFFF == 127, "sample bitLength=127 (128 bits)")
    check((sample0 >> 24) & 0xFF == 0, "sample channel=BC7_COLOR(0)")

    data_start = dfd_off + dfd_len
    off = data_start
    for m in range(levels):
        boff, blen, rlen = struct.unpack_from("<3Q", data, 80 + m * 24)
        mw, mh = max(1, w >> m), max(1, h >> m)
        expect = ((mw + 3) // 4) * ((mh + 3) // 4) * 16
        check(rlen == blen, "level %d rawLength==byteLength (scheme=0)" % m)
        check(blen == expect, "level %d size %d == ceil(%d/4)*ceil(%d/4)*16" % (m, blen, mw, mh))
        check(boff == off, "level %d offset contiguous (%d)" % (m, boff))
        off += blen
    check(off == len(data), "file ends exactly after last level")


def verify_log(path, needle, msg):
    ok = os.path.exists(path) and needle in open(path, encoding="utf-8", errors="replace").read()
    check(ok, msg)


def verify_png(path, msg):
    ok = os.path.exists(path) and os.path.getsize(path) > 20000
    check(ok, msg + (" (%d bytes)" % os.path.getsize(path) if os.path.exists(path) else " (missing)"))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", required=True)
    ap.add_argument("--dir", required=True)
    args = ap.parse_args()
    d = args.dir

    verify_log(os.path.join(d, "selftest.log"), "bake-bc7 selftest: PASS",
               "selftest PASS anchor")
    verify_log(os.path.join(d, "bake.log"), "self-verify OK",
               "bake self-verify anchor")
    verify_log(os.path.join(d, "usage.log"), "usage:", "usage printed on no-args")
    verify_log(os.path.join(d, "negative.log"), "unknown option",
               "negative: unknown option rejected")

    verify_ktx2(os.path.join(d, "tier1-baked.ktx2"))

    verify_log(os.path.join(d, "viewer-dx12.log"), "ktx2: loaded",
               "DX12 viewer loaded ktx2")
    verify_log(os.path.join(d, "viewer-dx12.log"), "deviceErrors=0",
               "DX12 deviceErrors=0")
    verify_log(os.path.join(d, "viewer-vulkan.log"), "ktx2: loaded",
               "VULKAN viewer loaded ktx2")
    verify_log(os.path.join(d, "viewer-vulkan.log"), "deviceErrors=0",
               "VULKAN deviceErrors=0")
    verify_png(os.path.join(d, "ktx2-tier1-dx12.png"), "DX12 screenshot evidence")
    verify_png(os.path.join(d, "ktx2-tier1-vulkan.png"), "VULKAN screenshot evidence")

    if failures:
        print("VERIFY: %d FAILURE(S)" % len(failures))
        return 1
    print("VERIFY: ALL GREEN")
    return 0


if __name__ == "__main__":
    sys.exit(main())

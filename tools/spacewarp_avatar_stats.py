#!/usr/bin/env python3
"""Read-only WVD1 v3 avatar coverage diagnostics. Counts MV texels, not fragments."""
import argparse
import mmap
import struct
import time

import numpy as np

import mock_external_depth as abi


def coverage(depth, q, near):
    """q includes a zero ring around the uploaded bbox, clipped to the eye."""
    valid = np.any(q != 0, axis=-1)
    zero = np.all(q == -32768, axis=-1)
    close = depth < near
    missing = close & ~valid
    candidates = np.zeros_like(valid)
    # Four neighbours from the unmodified field. Never wrap at an eye edge.
    for axis in (0, 1):
        for direction in (-1, 1):
            d = np.roll(depth, direction, axis=axis)
            ok = np.roll(valid, direction, axis=axis)
            if axis == 0:
                ok[0 if direction == 1 else -1, :] = False
            else:
                ok[:, 0 if direction == 1 else -1] = False
            candidates |= ok & (np.abs(depth - d) <= np.maximum(0.03, depth * 0.08))
    return tuple(np.count_nonzero(mask) for mask in
                 (valid, zero, missing, missing & candidates))


def snapshot(mm, seq):
    base = abi.SLOTS_OFFSET + seq % abi.NUM_SLOTS * abi.SLOT_STRIDE
    h = struct.unpack_from(abi.SLOT_HDR_FMT, mm, base)
    if h[0] & 1 or not h[0] or h[2] != seq or not h[1] & abi.SLOT_FLAG_VALID:
        return None
    w, height = h[5:7]
    if not (0 < w <= abi.MAX_DIM and 0 < height <= abi.MAX_DIM and
            h[7] == 1 and 10 <= h[8] <= 16 and h[14] == w * height * 4):
        return None
    start = base + abi.SLOT_HDR_SIZE
    codes = mm[start:start + h[14]]
    start = base + abi.SLOT_MV_OFFSET
    if h[47] > abi.SLOT_MV_PAYLOAD_SIZE:
        return None
    payload = mm[start:start + h[47]]
    if struct.unpack_from("<I", mm, base)[0] != h[0]:
        return None
    return h, codes, payload


def report(frame, scale, near):
    h, codes, payload = frame
    if not h[1] & abi.SLOT_FLAG_HAS_RESIDUAL_MV:
        print(f"{h[2]},none,-,0,0,-,-")
        return
    w, height = h[5:7]
    if h[56:58] != (w, height) or h[46] not in (0, 1):
        raise ValueError("expected DXVK equal depth/MV grids and a known MV mode")
    mode = "absolute" if h[46] else "residual"
    planes = np.frombuffer(codes, dtype="<u2").reshape(2, height, w)
    offset = 0
    for eye in range(2):
        x0, y0, x1, y1 = h[48 + eye * 4:52 + eye * 4]
        if x0 == x1 or y0 == y1:
            continue
        if not (x0 < x1 <= w and y0 < y1 <= height):
            raise ValueError("invalid bbox")
        count = (x1 - x0) * (y1 - y0) * 2
        src = np.frombuffer(payload, dtype="<i2", count=count, offset=offset)
        offset += count * 2
        l, t, r, b = max(0, x0 - 1), max(0, y0 - 1), min(w, x1 + 1), min(height, y1 + 1)
        q = np.zeros((b - t, r - l, 2), np.int16)
        q[y0-t:y1-t, x0-l:x1-l] = src.reshape(y1-y0, x1-x0, 2)
        u = planes[eye, t:b, l:r].astype(np.float32) / ((1 << h[8]) - 1)
        z = scale * h[10 + eye] * np.power(h[12 + eye] / h[10 + eye], u)
        print(h[2], mode, eye, *coverage(z, q, near), sep=",", flush=True)
    if offset != len(payload):
        raise ValueError("inconsistent packed bbox length")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--shm", default="/dev/shm/wivrn_ext_depth")
    parser.add_argument("--scale", type=float, default=1, help="app_delta scale times client depth scale")
    parser.add_argument("--near", type=float, default=0.6, help="near region in metres")
    parser.add_argument("--seconds", type=float, default=0, help="default: sample latest frame once")
    args = parser.parse_args()
    with open(args.shm, "rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as mm:
        if len(mm) != abi.EXPECTED_SHM_SIZE or struct.unpack_from("<II", mm) != (abi.SHM_MAGIC, 3):
            parser.error("expected WVD1 v3")
        print("fseq,mode,eye,valid,valid_zero,near_missing,near_fill_candidates")
        end = time.monotonic() + args.seconds
        last = 0
        while True:
            seq = struct.unpack_from("<Q", mm, abi.PRODUCER_HDR_OFFSET + 16)[0]
            if seq and seq != last:
                frame = snapshot(mm, seq)
                if frame:
                    report(frame, args.scale, args.near)
                    last = seq
            if time.monotonic() >= end:
                break
            time.sleep(0.002)


if __name__ == "__main__":
    main()

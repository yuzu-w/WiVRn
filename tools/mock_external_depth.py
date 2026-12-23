#!/usr/bin/env python3
"""
Standalone mock external depth producer for WiVRn Application SpaceWarp Stage 3.

Publishes synthetic stereo depth scenes into WiVRn's lock-free 4-slot shared-memory
ring (/dev/shm/wivrn_ext_depth, WVD1 ABI) + optional loopback UDP ping (127.0.0.1:9022,
WVDP ABI) so the WiVRn server IPC receiver and Stage 2 compression/network pipeline
can be tested end-to-end without VRChat or a patched DXVK build.
"""

from __future__ import annotations

import argparse
import array
import math
import mmap
import os
import socket
import struct
import sys
import time

SHM_MAGIC = 0x31445657  # "WVD1"
SHM_VERSION = 3
NUM_SLOTS = 4
MAX_DIM = 512
MAX_PIXELS = MAX_DIM * MAX_DIM * 2
MAX_MV_SAMPLES = MAX_DIM * MAX_DIM * 2
SLOT_HDR_SIZE = 256
SLOT_PAYLOAD_SIZE = MAX_PIXELS * 2
SLOT_MV_PAYLOAD_SIZE = MAX_MV_SAMPLES * 4
SLOT_MV_OFFSET = SLOT_HDR_SIZE + SLOT_PAYLOAD_SIZE
SLOT_STRIDE = SLOT_HDR_SIZE + SLOT_PAYLOAD_SIZE + SLOT_MV_PAYLOAD_SIZE
SERVER_CTRL_OFFSET = 0
PRODUCER_HDR_OFFSET = 64
SLOTS_OFFSET = 128
EXPECTED_SHM_SIZE = SLOTS_OFFSET + NUM_SLOTS * SLOT_STRIDE

UDP_MAGIC = 0x50445657  # "WVDP"
UDP_VERSION = 1

SLOT_FLAG_VALID = 1 << 0
SLOT_FLAG_INFINITE_FAR = 1 << 2
SLOT_FLAG_DISCONTINUITY = 1 << 3
SLOT_FLAG_CAMERA_POSE = 1 << 6
SLOT_FLAG_DETECTED_CLIP_Z = 1 << 7
SLOT_FLAG_HAS_RESIDUAL_MV = 1 << 8

POSE_FLAG_VERIFIED_BY_VP = 1 << 0
POSE_FLAG_LEFT_HANDED_WORLD = 1 << 1

SERVER_CTRL_FMT = "<IIIIHHBBBBQqI5I"
PRODUCER_HDR_FMT = "<IIIIQQ8I"
SLOT_HDR_FMT = "<IIQqQHHBBH2f2fII24fIf2f2fII8HHHfII8I"
UDP_PKT_FMT = "<IHHQq"

assert struct.calcsize(SERVER_CTRL_FMT) == 64
assert struct.calcsize(PRODUCER_HDR_FMT) == 64
assert struct.calcsize(SLOT_HDR_FMT) == 256
assert struct.calcsize(UDP_PKT_FMT) == 24
assert SLOT_STRIDE == 3145984
assert EXPECTED_SHM_SIZE == 12584064


def quantize_log_depth(z: float, near_z: float, far_z: float, precision_bits: int) -> int:
    qmax = (1 << precision_bits) - 1
    z_clamped = min(max(z, near_z), far_z)
    u = math.log2(z_clamped / near_z) / math.log2(far_z / near_z)
    u = min(max(u, 0.0), 1.0)
    return int(round(u * qmax))


def synthesize_stereo_depth(
    pattern: str,
    width: int,
    height: int,
    near_z: float,
    far_z: float,
    precision_bits: int,
    phase: float,
) -> bytes:
    """Returns planar little-endian uint16 stereo depth: Eye0 [0..W*H), Eye1 [W*H..2*W*H)."""
    buf = array.array("H", [0]) * (width * height * 2)
    qmax = (1 << precision_bits) - 1
    inv_log_range = 1.0 / math.log2(far_z / near_z)

    def q_of(z: float) -> int:
        zc = min(max(z, near_z), far_z)
        u = min(max(math.log2(zc / near_z) * inv_log_range, 0.0), 1.0)
        return int(round(u * qmax))

    if pattern == "flat":
        q_val = q_of(2.0)
        for i in range(width * height * 2):
            buf[i] = q_val
    elif pattern == "ramp":
        # Smooth planar gradient + stereo disparity offset
        for eye in range(2):
            base = eye * width * height
            eye_shift = -0.02 if eye == 0 else 0.02
            for y in range(height):
                row_off = base + y * width
                ty = y / max(height - 1, 1)
                for x in range(width):
                    tx = x / max(width - 1, 1)
                    z = 0.5 + 15.0 * (0.65 * tx + 0.35 * ty) + eye_shift
                    buf[row_off + x] = q_of(z)
    else:
        # "boxes" / "pulse": background wall 10m, mid frame 3m, moving near cube 1.2m with stereo parallax
        q_bg = q_of(10.0)
        q_mid = q_of(3.0)
        q_near = q_of(1.2)
        cx_norm = 0.5 + 0.12 * math.sin(phase)
        cy_norm = 0.5 + 0.08 * math.cos(phase * 0.7)

        for eye in range(2):
            base = eye * width * height
            # Approximate stereo disparity shift in normalized UV space (IPD ~ 64mm)
            disp_mid = (0.032 / 3.0) * (1.0 if eye == 0 else -1.0)
            disp_near = (0.032 / 1.2) * (1.0 if eye == 0 else -1.0)

            mid_x0 = max(0, min(width, int((0.22 + disp_mid) * width)))
            mid_x1 = max(0, min(width, int((0.78 + disp_mid) * width)))
            mid_y0 = max(0, min(height, int(0.22 * height)))
            mid_y1 = max(0, min(height, int(0.78 * height)))

            near_x0 = max(0, min(width, int((cx_norm - 0.12 + disp_near) * width)))
            near_x1 = max(0, min(width, int((cx_norm + 0.12 + disp_near) * width)))
            near_y0 = max(0, min(height, int((cy_norm - 0.12) * height)))
            near_y1 = max(0, min(height, int((cy_norm + 0.12) * height)))

            bg_row = array.array("H", [q_bg]) * width

            mid_row = array.array("H", bg_row)
            if mid_x1 > mid_x0:
                mid_row[mid_x0:mid_x1] = array.array("H", [q_mid]) * (mid_x1 - mid_x0)

            near_only_row = array.array("H", bg_row)
            if near_x1 > near_x0:
                near_only_row[near_x0:near_x1] = array.array("H", [q_near]) * (near_x1 - near_x0)

            both_row = array.array("H", mid_row)
            if near_x1 > near_x0:
                both_row[near_x0:near_x1] = array.array("H", [q_near]) * (near_x1 - near_x0)

            for y in range(height):
                row_off = base + y * width
                in_mid_y = mid_y0 <= y < mid_y1
                in_near_y = near_y0 <= y < near_y1
                if in_near_y and in_mid_y:
                    buf[row_off : row_off + width] = both_row
                elif in_near_y:
                    buf[row_off : row_off + width] = near_only_row
                elif in_mid_y:
                    buf[row_off : row_off + width] = mid_row
                else:
                    buf[row_off : row_off + width] = bg_row

    if sys.byteorder != "little":
        buf.byteswap()
    return buf.tobytes()


def synthesize_avatar_residual_mv(
    width: int,
    height: int,
    phase: float,
    max_abs_ndc: float = 2.0,
) -> tuple[tuple[int, int, int, int], tuple[int, int, int, int], bytes]:
    """Synthesizes per-eye tight-bbox residual MV (WVD1 v3 sentinel encoding)."""
    cx_norm = 0.5 + 0.12 * math.sin(phase)
    cy_norm = 0.5 + 0.08 * math.cos(phase * 0.7)
    dx_ndc = 0.12 * 0.08 * 2.0 * math.cos(phase)
    dy_ndc = -0.08 * 0.056 * 2.0 * math.sin(phase * 0.7)
    qx = max(-32767, min(32767, int(round(dx_ndc / max_abs_ndc * 32767.0))))
    qy = max(-32767, min(32767, int(round(dy_ndc / max_abs_ndc * 32767.0))))
    if qx == 0 and qy == 0:
        qx, qy = -32768, -32768

    bboxes: list[tuple[int, int, int, int]] = []
    out = array.array("h")
    for eye in range(2):
        disp_near = (0.032 / 1.2) * (1.0 if eye == 0 else -1.0)
        x0 = max(0, min(width, int((cx_norm - 0.12 + disp_near) * width)))
        x1 = max(0, min(width, int((cx_norm + 0.12 + disp_near) * width)))
        y0 = max(0, min(height, int((cy_norm - 0.12) * height)))
        y1 = max(0, min(height, int((cy_norm + 0.12) * height)))
        if x0 >= x1 or y0 >= y1:
            bboxes.append((0, 0, 0, 0))
            continue
        bboxes.append((x0, y0, x1, y1))
        bw = x1 - x0
        bh = y1 - y0
        for row in range(bh):
            for col in range(bw):
                if row == 0 and col == 0:
                    # Corner static pixel
                    out.append(0)
                    out.append(0)
                elif row == bh - 1 and col == bw - 1:
                    # Stationary avatar sentinel (-32768, -32768)
                    out.append(-32768)
                    out.append(-32768)
                else:
                    out.append(qx)
                    out.append(qy)

    if sys.byteorder != "little":
        out.byteswap()
    return bboxes[0], bboxes[1], out.tobytes()


def write_slot(
    mm: mmap.mmap,
    frame_seq: int,
    width: int,
    height: int,
    near_z: float,
    far_z: float,
    precision_bits: int,
    echoed_server_frame: int,
    payload: bytes,
    flags: int,
    view_matrices: tuple[float, ...] | None = None,
    pose_flags: int = 0,
    ipd_world: float = 0.0,
    detected_near_z: tuple[float, float] = (0.0, 0.0),
    detected_far_z: tuple[float, float] = (0.0, 0.0),
    mv_bbox0: tuple[int, int, int, int] = (0, 0, 0, 0),
    mv_bbox1: tuple[int, int, int, int] = (0, 0, 0, 0),
    mv_payload: bytes = b"",
    mv_max_abs_ndc: float = 2.0,
    mv_avatar_draws: int = 0,
    mv_skipped_draws: int = 0,
) -> tuple[int, int]:
    slot_idx = frame_seq % NUM_SLOTS
    slot_off = SLOTS_OFFSET + slot_idx * SLOT_STRIDE

    # Read current state_seq and publish odd value first (writer busy)
    old_seq = struct.unpack_from("<I", mm, slot_off)[0]
    seq_odd = (old_seq + 1) | 1
    struct.pack_into("<I", mm, slot_off, seq_odd)

    now_ns = time.monotonic_ns()
    if payload:
        mm[slot_off + SLOT_HDR_SIZE : slot_off + SLOT_HDR_SIZE + len(payload)] = payload
    if mv_payload:
        mm[slot_off + SLOT_MV_OFFSET : slot_off + SLOT_MV_OFFSET + len(mv_payload)] = mv_payload

    vm = view_matrices if view_matrices is not None else (0.0,) * 24
    mv_w = width if mv_payload else 0
    mv_h = height if mv_payload else 0

    # Write rest of slot header (keeping state_seq odd until payload copy finishes)
    hdr_bytes = struct.pack(
        SLOT_HDR_FMT,
        seq_odd,
        flags,
        frame_seq,
        now_ns,
        echoed_server_frame,
        width,
        height,
        1,  # d16_log_depth
        precision_bits,
        0,
        near_z,
        near_z,
        far_z,
        far_z,
        len(payload),
        0,
        *vm,
        pose_flags,
        ipd_world,
        detected_near_z[0],
        detected_near_z[1],
        detected_far_z[0],
        detected_far_z[1],
        0,  # mv_flags
        len(mv_payload),
        *mv_bbox0,
        *mv_bbox1,
        mv_w,
        mv_h,
        mv_max_abs_ndc,
        mv_avatar_draws,
        mv_skipped_draws,
        0, 0, 0, 0, 0, 0, 0, 0,
    )
    mm[slot_off + 4 : slot_off + SLOT_HDR_SIZE] = hdr_bytes[4:]

    # Finalize slot with even state_seq
    seq_even = (seq_odd + 1) & 0xFFFFFFFF
    struct.pack_into("<I", mm, slot_off, seq_even)

    # Publish producer metadata first, then commit authoritative latest_frame_seq last
    struct.pack_into("<IIII", mm, PRODUCER_HDR_OFFSET, SHM_MAGIC, SHM_VERSION, slot_idx, 0)
    struct.pack_into("<Q", mm, PRODUCER_HDR_OFFSET + 24, os.getpid())
    struct.pack_into("<Q", mm, PRODUCER_HDR_OFFSET + 16, frame_seq)
    return slot_idx, now_ns


def main() -> int:
    parser = argparse.ArgumentParser(description="WiVRn Stage 3 mock external depth producer")
    parser.add_argument("--shm-path", default="/dev/shm/wivrn_ext_depth", help="Path to WVD1 SHM file")
    parser.add_argument("--udp-port", type=int, default=9022, help="Loopback UDP notification port (0 = disable)")
    parser.add_argument("--fps", type=float, default=45.0, help="Publish rate in Hz")
    parser.add_argument("--frames", type=int, default=0, help="Number of frames to send (0 = infinite)")
    parser.add_argument("--pattern", choices=["boxes", "ramp", "flat", "pulse"], default="boxes")
    parser.add_argument("--width", type=int, default=0, help="Override per-eye width (0 = use server requested)")
    parser.add_argument("--height", type=int, default=0, help="Override per-eye height (0 = use server requested)")
    parser.add_argument("--precision", type=int, default=0, help="Override precision bits (0 = use server requested)")
    parser.add_argument("--near-z", type=float, default=0.05)
    parser.add_argument("--far-z", type=float, default=1000.0)
    parser.add_argument("--drop-every", type=int, default=0, help="Send discontinuity-only frame every N frames")
    parser.add_argument("--camera-pose", action="store_true", help="Emit stereo LH-world to RH-view camera matrices")
    parser.add_argument("--avatar-mv", action="store_true", help="Emit WVD1 v3 sparse per-eye-bbox residual avatar MV")
    parser.add_argument("--ignore-inactive", action="store_true", help="Write even if server_active == 0")
    parser.add_argument("--quiet", action="store_true")
    args = parser.parse_args()

    fd = os.open(args.shm_path, os.O_RDWR)
    try:
        st = os.fstat(fd)
        if st.st_size < EXPECTED_SHM_SIZE:
            print(f"ERROR: {args.shm_path} size {st.st_size} < expected {EXPECTED_SHM_SIZE}", file=sys.stderr)
            return 1

        mm = mmap.mmap(fd, EXPECTED_SHM_SIZE, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE)
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM) if args.udp_port > 0 else None
        try:
            # Start after any existing producer sequence
            prod_magic, prod_ver, _, _, prev_seq = struct.unpack_from("<IIIIQ", mm, PRODUCER_HDR_OFFSET)
            frame_seq = (prev_seq + 1) if (prod_magic == SHM_MAGIC and prod_ver == SHM_VERSION) else 1

            period = 1.0 / max(args.fps, 1.0)
            sent = 0
            last_log = time.monotonic()
            sent_since_log = 0

            cached_static: tuple[int, int, int, bytes] | None = None

            while args.frames == 0 or sent < args.frames:
                t0 = time.monotonic()
                ctrl = struct.unpack_from(SERVER_CTRL_FMT, mm, SERVER_CTRL_OFFSET)
                magic, version, _, server_active, req_w, req_h, _, req_prec, fps_div, _, srv_frame_id = ctrl[:11]

                if magic != SHM_MAGIC or version != SHM_VERSION:
                    if not args.quiet:
                        print("Waiting for WiVRn WVD1 SHM header...", file=sys.stderr)
                    time.sleep(0.1)
                    continue

                if not server_active and not args.ignore_inactive:
                    time.sleep(0.05)
                    continue

                width = args.width or req_w or 384
                height = args.height or req_h or 384
                precision = args.precision or req_prec or 12
                width &= ~1
                height &= ~1

                discontinuity = (args.drop_every > 0 and (sent + 1) % args.drop_every == 0) or (
                    args.pattern == "pulse" and (sent % 30 == 29)
                )

                if discontinuity:
                    payload = b""
                    flags = SLOT_FLAG_DISCONTINUITY
                else:
                    if args.pattern in ("flat", "ramp"):
                        if cached_static is None or cached_static[:3] != (width, height, precision):
                            payload = synthesize_stereo_depth(
                                args.pattern, width, height, args.near_z, args.far_z, precision, 0.0
                            )
                            cached_static = (width, height, precision, payload)
                        else:
                            payload = cached_static[3]
                    else:
                        payload = synthesize_stereo_depth(
                            args.pattern, width, height, args.near_z, args.far_z, precision, sent * 0.08
                        )
                    flags = SLOT_FLAG_VALID

                view_matrices = None
                pose_flags = 0
                ipd_world = 0.0
                detected_near_z = (0.0, 0.0)
                detected_far_z = (0.0, 0.0)
                if not discontinuity and args.camera_pose:
                    # Unity LH world (+Z forward) -> RH view (-Z forward), R = diag(1, 1, -1), det = -1
                    ipd_world = 0.064
                    cam_z = 0.01 * math.sin(sent * 0.05)
                    half_ipd = 0.5 * ipd_world
                    view_matrices = (
                        1.0, 0.0, 0.0, half_ipd,
                        0.0, 1.0, 0.0, -1.6,
                        0.0, 0.0, -1.0, cam_z,
                        1.0, 0.0, 0.0, -half_ipd,
                        0.0, 1.0, 0.0, -1.6,
                        0.0, 0.0, -1.0, cam_z,
                    )
                    pose_flags = POSE_FLAG_VERIFIED_BY_VP | POSE_FLAG_LEFT_HANDED_WORLD
                    detected_near_z = (args.near_z, args.near_z)
                    detected_far_z = (args.far_z, args.far_z)
                    flags |= SLOT_FLAG_CAMERA_POSE | SLOT_FLAG_DETECTED_CLIP_Z

                mv_bbox0 = (0, 0, 0, 0)
                mv_bbox1 = (0, 0, 0, 0)
                mv_payload = b""
                mv_draws = 0
                if not discontinuity and args.avatar_mv:
                    mv_bbox0, mv_bbox1, mv_payload = synthesize_avatar_residual_mv(width, height, sent * 0.08)
                    if mv_payload:
                        flags |= SLOT_FLAG_HAS_RESIDUAL_MV
                        mv_draws = 12

                slot_idx, ts_ns = write_slot(
                    mm,
                    frame_seq,
                    width,
                    height,
                    args.near_z,
                    args.far_z,
                    precision,
                    srv_frame_id,
                    payload,
                    flags,
                    view_matrices=view_matrices,
                    pose_flags=pose_flags,
                    ipd_world=ipd_world,
                    detected_near_z=detected_near_z,
                    detected_far_z=detected_far_z,
                    mv_bbox0=mv_bbox0,
                    mv_bbox1=mv_bbox1,
                    mv_payload=mv_payload,
                    mv_avatar_draws=mv_draws,
                )

                if sock is not None:
                    pkt = struct.pack(UDP_PKT_FMT, UDP_MAGIC, UDP_VERSION, slot_idx, frame_seq, ts_ns)
                    sock.sendto(pkt, ("127.0.0.1", args.udp_port))

                frame_seq += 1
                sent += 1
                sent_since_log += 1

                now = time.monotonic()
                if not args.quiet and (now - last_log) >= 2.0:
                    rate = sent_since_log / (now - last_log)
                    print(
                        f"[mock_external_depth] {rate:.1f} fps | seq={frame_seq - 1} | {width}x{height} {precision}b | "
                        f"server_frame={srv_frame_id} fps_div={fps_div}"
                    )
                    sent_since_log = 0
                    last_log = now

                elapsed = time.monotonic() - t0
                if args.frames == 0 or sent < args.frames:
                    if elapsed < period:
                        time.sleep(period - elapsed)
        finally:
            if sock is not None:
                sock.close()
            mm.close()
    finally:
        os.close(fd)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())

#!/usr/bin/env python3
"""Stage 4b: render residual_flow dumps (WIVRN_FLOW_DUMP) as PNG for visual checks.

For each flow_<frame>_prev_<prev>.npy / luma_<frame>_prev_<prev>.npy pair, writes
<frame>.png with, per eye (left/right):
  row 1: current luma | previous luma
  row 2: flow colour wheel (hue = direction of motion, saturation = magnitude)
         | current luma with motion arrows (prev -> cur, i.e. where things moved to)
  row 3: |cur - prev| | |cur - warp(prev, flow)|  (motion compensation check: the
         right one should be darker where the flow is right)
  row 4 (4b.2, when residual_*.npy / proj_*.npy exist):
         residual sent to the headset (colour wheel, white = 0)
         | block reliability: black = flat (dropped), grey = edge (normal only), white = textured

Flow convention: pos_prev = pos_cur + v (luma pixels, 8x8 blocks); motion = -v.

Usage: flow_dump_view.py <dump dir> [--out <dir>] [--scale-arrows N]
"""

import argparse
import glob
import os
import re

import numpy as np
from PIL import Image, ImageDraw

LUMA_MIP = 2  # residual_flow::dump_mip


def flow_to_rgb(motion, max_mag):
    mag = np.hypot(motion[..., 0], motion[..., 1])
    hue = (np.arctan2(motion[..., 1], motion[..., 0]) / (2 * np.pi)) % 1.0
    sat = np.clip(mag / max(max_mag, 1e-6), 0, 1)
    # vectorised HSV -> RGB with V = 1
    i = np.floor(hue * 6).astype(int) % 6
    f = hue * 6 - np.floor(hue * 6)
    p = 1 - sat
    q = 1 - sat * f
    t = 1 - sat * (1 - f)
    one = np.ones_like(sat)
    r = np.choose(i, [one, q, p, p, t, one])
    g = np.choose(i, [t, one, one, q, p, p])
    b = np.choose(i, [p, p, t, one, one, q])
    return (np.stack([r, g, b], axis=-1) * 255).astype(np.uint8)


def warp_prev(prev, flow, scale):
    """Backward warp: cur_est(p) = prev(p + v(p))  (mip-scaled)."""
    h, w = prev.shape
    fh, fw, _ = flow.shape
    ys, xs = np.mgrid[0:h, 0:w]
    bx = np.clip((xs * scale) // 8, 0, fw - 1)
    by = np.clip((ys * scale) // 8, 0, fh - 1)
    v = flow[by, bx].astype(np.float32) / scale
    sx = np.clip(np.round(xs + v[..., 0]).astype(int), 0, w - 1)
    sy = np.clip(np.round(ys + v[..., 1]).astype(int), 0, h - 1)
    return prev[sy, sx]


def render(flow_path, luma_path, out_path, arrow_step):
    flow = np.load(flow_path)  # [eye][fh][fw][2] int16
    luma = np.load(luma_path)  # [cur/prev][eye][h][w] uint8
    stem = re.sub(r"^flow_", "", os.path.basename(flow_path))[:-4]
    d_dir = os.path.dirname(flow_path)
    res_path = os.path.join(d_dir, "residual_" + stem + ".npy")
    proj_path = os.path.join(d_dir, "proj_" + stem + ".npy")
    residual = np.load(res_path) if os.path.exists(res_path) else None  # [eye][fh][fw][2] int8
    proj = np.load(proj_path) if os.path.exists(proj_path) else None  # [eye][fh][fw] packed int8
    scale = 1 << LUMA_MIP
    panels = []
    for eye in range(2):
        cur = luma[0, eye]
        prev = luma[1, eye]
        f = flow[eye]
        h, w = cur.shape
        motion = -f.astype(np.float32)
        max_mag = max(4.0, np.percentile(np.hypot(motion[..., 0], motion[..., 1]), 99.5))
        wheel = Image.fromarray(flow_to_rgb(motion, max_mag)).resize((w, h), Image.NEAREST)

        arrows = Image.fromarray(cur).convert("RGB")
        d = ImageDraw.Draw(arrows)
        fh, fw, _ = f.shape
        step = arrow_step
        for by in range(0, fh, step):
            for bx in range(0, fw, step):
                mx, my = motion[by, bx]
                if mx == 0 and my == 0:
                    continue
                # arrow from previous position to current position (luma mip coordinates)
                x1 = (bx * 8 + 4) / scale
                y1 = (by * 8 + 4) / scale
                x0 = x1 - mx / scale
                y0 = y1 - my / scale
                d.line([(x0, y0), (x1, y1)], fill=(255, 40, 40), width=1)
                d.ellipse([x1 - 1, y1 - 1, x1 + 1, y1 + 1], fill=(255, 255, 0))

        diff = np.abs(cur.astype(np.int16) - prev.astype(np.int16)).astype(np.uint8)
        comp = np.abs(cur.astype(np.int16) - warp_prev(prev, f, scale).astype(np.int16)).astype(np.uint8)
        gain = 4
        diff_img = Image.fromarray(np.clip(diff.astype(np.int32) * gain, 0, 255).astype(np.uint8)).convert("RGB")
        comp_img = Image.fromarray(np.clip(comp.astype(np.int32) * gain, 0, 255).astype(np.uint8)).convert("RGB")

        rows = 4 if (residual is not None or proj is not None) else 3
        grid = Image.new("RGB", (2 * w, rows * h))
        grid.paste(Image.fromarray(cur).convert("RGB"), (0, 0))
        grid.paste(Image.fromarray(prev).convert("RGB"), (w, 0))
        grid.paste(wheel, (0, h))
        grid.paste(arrows, (w, h))
        grid.paste(diff_img, (0, 2 * h))
        grid.paste(comp_img, (w, 2 * h))
        extra = ""
        if residual is not None:
            r = residual[eye].astype(np.float32)
            rmag = max(4.0, np.percentile(np.hypot(r[..., 0], r[..., 1]), 99.5))
            grid.paste(Image.fromarray(flow_to_rgb(r, rmag)).resize((w, h), Image.NEAREST), (0, 3 * h))
            rnz = np.count_nonzero(np.any(residual[eye] != 0, axis=-1))
            extra += f"  residual nonzero {100 * rnz / (fh * fw):.2f}%"
        if proj is not None:
            pk = proj[eye].astype(np.uint32)
            pxx = ((pk & 0xFF).astype(np.uint8).view(np.int8)).astype(np.float32) / 127
            pyy = (((pk >> 16) & 0xFF).astype(np.uint8).view(np.int8)).astype(np.float32) / 127
            trace = np.clip((pxx + pyy) / 2, 0, 1)
            grid.paste(Image.fromarray((trace * 255).astype(np.uint8)).convert("RGB").resize((w, h), Image.NEAREST), (w, 3 * h))
            extra += f"  textured {100 * np.mean(trace > 0.9):.0f}% edge {100 * np.mean((trace > 0.3) & (trace <= 0.9)):.0f}% flat {100 * np.mean(trace <= 0.3):.0f}%"
        panels.append(grid)

        nz = np.count_nonzero(np.any(f != 0, axis=-1))
        print(
            f"{os.path.basename(flow_path)} eye{eye}: nonzero {100 * nz / (fh * fw):.1f}% "
            f"p99.5|motion| {max_mag:.1f}px  mean|cur-prev| {diff.mean():.2f} -> compensated {comp.mean():.2f}{extra}"
        )

    out = Image.new("RGB", (panels[0].width * 2 + 16, panels[0].height))
    out.paste(panels[0], (0, 0))
    out.paste(panels[1], (panels[0].width + 16, 0))
    out.save(out_path)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dir")
    ap.add_argument("--out", default=None)
    ap.add_argument("--arrow-step", type=int, default=6, help="draw one arrow every N blocks")
    args = ap.parse_args()
    out_dir = args.out or args.dir
    os.makedirs(out_dir, exist_ok=True)
    for flow_path in sorted(glob.glob(os.path.join(args.dir, "flow_*.npy"))):
        stem = re.sub(r"^flow_", "", os.path.basename(flow_path))[:-4]
        luma_path = os.path.join(args.dir, "luma_" + stem + ".npy")
        if not os.path.exists(luma_path):
            continue
        render(flow_path, luma_path, os.path.join(out_dir, stem + ".png"), args.arrow_step)


if __name__ == "__main__":
    main()

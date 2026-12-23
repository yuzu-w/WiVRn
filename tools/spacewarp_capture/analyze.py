#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Measure the SWProbe bar split in a Quest side-by-side screenrecord clip."""
import argparse
import csv
import json
import subprocess
from pathlib import Path

import numpy as np


def centers(eye):
    # Cr separates the two colors. Work in the canted display's 2D coordinates,
    # and report distances in full-resolution pixels (chroma is subsampled 2x).
    result = []
    for mask in (eye < 76, eye > 180):
        y, x = np.nonzero(mask)
        if len(x) < 60:
            return None
        result.append([2 * x.mean(), 2 * y.mean()])
    return np.array(result)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("video", type=Path)
    args = parser.parse_args()
    path = args.video
    info = json.loads(subprocess.check_output([
        "ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries",
        "stream=width,height:frame=best_effort_timestamp_time", "-of", "json", str(path)
    ]))
    stream = info["streams"][0]
    w, h = stream["width"] // 2, stream["height"] // 2
    cmd = ["ffmpeg", "-v", "error", "-i", str(path), "-map", "0:v:0",
           "-vf", "format=yuv420p,extractplanes=v", "-fps_mode", "passthrough",
           "-f", "rawvideo", "-"]
    with path.with_suffix(".csv").open("x", newline="") as out, subprocess.Popen(cmd, stdout=subprocess.PIPE) as proc:
        writer = csv.writer(out)
        writer.writerow(["frame_0based", "pts_s", "green_L_px", "purple_L_px",
                         "green_R_px", "purple_R_px", "transition"])
        prev = None
        counts = {"green_only": 0, "both": 0, "other": 0}
        for i, frame in enumerate(info["frames"]):
            data = proc.stdout.read(w * h)
            if len(data) != w * h:
                raise RuntimeError("Truncated video")
            cr = np.frombuffer(data, np.uint8).reshape(h, w)
            a, b = centers(cr[:, :w//2]), centers(cr[:, w//2:])
            current = None if a is None or b is None else np.vstack([a, b])
            distances = [""] * 4
            kind = "other"
            if current is not None and prev is not None:
                distances = np.linalg.norm(current - prev, axis=1)
                # Both eyes must agree. This is evidence of differential motion,
                # not a count of synthesized frames or a display refresh estimate.
                if min(distances[::2]) > w * .005:
                    if max(distances[1::2]) < w * .0025:
                        kind = "green_only"
                    elif min(distances[1::2]) > w * .008:
                        kind = "both"
            prev = current
            writer.writerow([i, frame["best_effort_timestamp_time"], *distances, kind])
            counts[kind] += 1
        if proc.wait():
            raise RuntimeError("ffmpeg failed")
    print(counts)


if __name__ == "__main__":
    main()

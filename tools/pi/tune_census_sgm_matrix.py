#!/usr/bin/env python3
"""Two-stage Raspberry Pi 5 hyperparameter tuning and live qualification matrix for census_sgm."""

from __future__ import annotations

import argparse
import json
import subprocess
import tempfile
import time
from pathlib import Path
import urllib.request


STAGE_A_EPSILONS = (0, 1, 2)
STAGE_A_PENALTIES = ((8, 80), (10, 96), (10, 120), (14, 140))
STAGE_A_MODES = ("3way", "hh")


def run_stage_a(benchmark_bin: Path, pairs_dir: Path, output_json: Path,
                threads: int, iterations: int, warmup: int) -> dict:
    pairs = sorted(pairs_dir.glob("*_left.png"))
    if not pairs:
        raise ValueError(f"no *_left.png rectified stereo pairs found in {pairs_dir}")

    results = []
    for scene_left in pairs:
        scene_name = scene_left.name[: -len("_left.png")]
        scene_right = pairs_dir / f"{scene_name}_right.png"
        if not scene_right.is_file():
            raise ValueError(f"missing matching right image {scene_right}")

        # Baseline OpenCV StereoSGBM 3-way on the same Gray8 pair
        base_cmd = [
            str(benchmark_bin), "--left", str(scene_left), "--right", str(scene_right),
            "--gray8", "--algorithm", "sgbm", "--sgbm-mode", "3way",
            "--working-width", "728", "--working-height", "544",
            "--working-disparities", "128", "--full-disparity-limit", "128",
            "--uniqueness-ratio", "0", "--opencv-threads", str(threads),
            "--iterations", str(iterations), "--warmup", str(warmup),
            "--target-hz", "60",
        ]
        base_metrics = json.loads(subprocess.check_output(base_cmd, text=True))
        results.append({"scene": scene_name, "kind": "baseline_sgbm_3way", **base_metrics})

        for mode in STAGE_A_MODES:
            for eps in STAGE_A_EPSILONS:
                for p1, p2 in STAGE_A_PENALTIES:
                    cmd = [
                        str(benchmark_bin), "--left", str(scene_left), "--right", str(scene_right),
                        "--gray8", "--algorithm", "census_sgm", "--sgbm-mode", mode,
                        "--working-width", "728", "--working-height", "544",
                        "--working-disparities", "128", "--full-disparity-limit", "128",
                        "--uniqueness-ratio", "0", "--opencv-threads", str(threads),
                        "--census-epsilon", str(eps), "--census-p1", str(p1), "--census-p2", str(p2),
                        "--iterations", str(iterations), "--warmup", str(warmup),
                        "--target-hz", "60",
                    ]
                    metrics = json.loads(subprocess.check_output(cmd, text=True))
                    results.append({
                        "scene": scene_name,
                        "kind": f"census_{mode}_eps{eps}_p{p1}_{p2}",
                        **metrics,
                    })

    summary = {"stage": "stage_a_offline_sweep", "threads": threads, "runs": results}
    output_json.parent.mkdir(parents=True, exist_ok=True)
    output_json.write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    return summary


def http_get_json(origin: str, path: str) -> tuple[dict, str | None]:
    req = urllib.request.Request(f"{origin.rstrip('/')}{path}")
    with urllib.request.urlopen(req, timeout=10) as resp:
        return json.loads(resp.read().decode("utf-8")), resp.headers.get("ETag")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="stage", required=True)

    pa = sub.add_parser("stage-a", help="Run offline deterministic (eps, P1, P2) sweep via depthd_sgbm_benchmark")
    pa.add_argument("--benchmark", type=Path, required=True)
    pa.add_argument("--pairs-dir", type=Path, required=True)
    pa.add_argument("--output", type=Path, required=True)
    pa.add_argument("--threads", type=int, default=2)
    pa.add_argument("--iterations", type=int, default=15)
    pa.add_argument("--warmup", type=int, default=3)

    args = parser.parse_args()
    if args.stage == "stage-a":
        out = run_stage_a(args.benchmark, args.pairs_dir, args.output,
                          args.threads, args.iterations, args.warmup)
        print(f"Stage A complete: {len(out['runs'])} runs written to {args.output}")


if __name__ == "__main__":
    main()

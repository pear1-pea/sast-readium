#!/usr/bin/env python3
"""Run supplied benchmark binaries and retain raw trials, logs, and summaries."""

import argparse
import collections
import hashlib
import json
import math
import os
from pathlib import Path
import statistics
import subprocess
import sys


def distribution(values):
    ordered = sorted(values)
    return {
        "n": len(ordered),
        "median": statistics.median(ordered),
        "p95": ordered[math.ceil(len(ordered) * 0.95) - 1],
        "max": ordered[-1],
    }


def summarize(raw):
    groups = collections.defaultdict(lambda: collections.defaultdict(list))
    statuses = collections.Counter()
    for trial in raw.get("trials", []):
        key = f"{trial['fixture']}/{trial['cache']}/{trial.get('zoom_resolution', 'unknown')}"
        statuses[f"{key}/{trial.get('status', 'unknown')}"] += 1
        if trial.get("status") != "ok":
            continue
        for metric in (
            "initial_content_grab_ms",
            "input_to_grab_ms",
            "zoom_final_grab_ms",
            "page_rendered_successes",
            "zoom_page_rendered_successes",
            "cache_bytes",
            "rss_process_high_water_bytes",
        ):
            value = trial.get(metric)
            if isinstance(value, (int, float)) and math.isfinite(value):
                groups[key][metric].append(value)
        for rotation in trial.get("rotations", []):
            rotation_key = f"{key}/rotation_{rotation['angle']}"
            for metric in (
                "input_to_grab_ms",
                "final_grab_ms",
                "page_rendered_successes",
            ):
                value = rotation.get(metric)
                if isinstance(value, (int, float)) and math.isfinite(value):
                    groups[rotation_key][metric].append(value)
            add_deltas(groups[rotation_key], rotation)
        add_deltas(groups[key], trial)
    return {
        "variant": raw.get("variant"),
        "trial_status_counts": dict(sorted(statuses.items())),
        "successful_trials_only": True,
        "percentile_method": "nearest rank",
        "measurements": {
            key: {
                metric: distribution(values)
                for metric, values in sorted(metrics.items())
            }
            for key, metrics in sorted(groups.items())
        },
    }


def add_deltas(group, row):
    before = row.get("optimized_statistics_before", {})
    after = row.get("optimized_statistics_after", {})
    for metric in ("submitted", "completed", "cancelled", "failed", "render_time_ms"):
        if metric in before and metric in after:
            group[f"optimized_{metric}_delta"].append(after[metric] - before[metric])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baseline", type=Path, required=True)
    parser.add_argument("--optimized", type=Path, required=True)
    parser.add_argument("--output-dir", type=Path, required=True)
    parser.add_argument(
        "--fixture-dir", type=Path, help="Shared PDFs; generated once if absent"
    )
    parser.add_argument("--runs", type=int, default=20)
    parser.add_argument(
        "--timeout",
        type=float,
        default=3600,
        help="Hard timeout in seconds for each executable",
    )
    args = parser.parse_args()
    if args.runs < 1 or not math.isfinite(args.timeout) or args.timeout <= 0:
        parser.error("runs and timeout must be positive")
    args.output_dir.mkdir(parents=True, exist_ok=True)
    fixture_dir = (args.fixture_dir or args.output_dir / "samples").resolve()
    environment = dict(
        os.environ,
        QT_QPA_PLATFORM="offscreen",
        QT_OPENGL="software",
        QT_SCALE_FACTOR="1",
    )
    summary = {
        "measurement": "Offscreen synchronous grab completion, not display latency",
        "rss": "Cumulative process peak; macOS ru_maxrss uses bytes",
        "runs": args.runs,
        "results": {},
    }
    failed = False
    identities = {}
    for label, executable in (
        ("baseline", args.baseline),
        ("optimized", args.optimized),
    ):
        raw_path = (args.output_dir / f"{label}-raw.json").resolve()
        log_path = args.output_dir / f"{label}.log"
        if raw_path.exists():
            parser.error(f"Refusing to overwrite existing raw trials: {raw_path}")
        command = [
            str(executable.resolve()),
            "--output",
            str(raw_path),
            "--runs",
            str(args.runs),
            "--fixture-dir",
            str(fixture_dir),
        ]
        result = {
            "command": command,
            "raw": str(raw_path),
            "log": str(log_path.resolve()),
        }
        with log_path.open("w", encoding="utf-8") as log:
            try:
                process = subprocess.run(
                    command,
                    env=environment,
                    stdout=log,
                    stderr=subprocess.STDOUT,
                    timeout=args.timeout,
                    check=False,
                )
                result["returncode"] = process.returncode
                failed |= process.returncode != 0
            except (subprocess.TimeoutExpired, OSError) as error:
                result["error"] = str(error)
                failed = True
        if raw_path.exists():
            try:
                raw = json.loads(raw_path.read_text(encoding="utf-8"))
                result["summary"] = summarize(raw)
                identities[label] = {
                    name: sample["sha256"]
                    for name, sample in raw.get("samples", {}).items()
                }
                hashes_valid = bool(identities[label])
                for name, sample in raw.get("samples", {}).items():
                    hashes_valid &= (
                        hashlib.sha256(Path(sample["path"]).read_bytes()).hexdigest()
                        == sample["sha256"]
                    )
                result["sample_hashes_verified"] = hashes_valid
                failed |= not hashes_valid
                complete = len(raw.get("trials", [])) == args.runs * 12
                complete &= all(t.get("status") == "ok" for t in raw.get("trials", []))
                complete &= raw.get("variant") == label
                result["complete"] = complete
                failed |= not complete
            except (ValueError, KeyError, TypeError, OSError) as error:
                result["parse_error"] = str(error)
                failed = True
        else:
            result["error"] = result.get("error", "Executable produced no raw JSON")
            failed = True
        summary["results"][label] = result
        (args.output_dir / "summary.json").write_text(
            json.dumps(summary, indent=2) + "\n", encoding="utf-8"
        )
    summary["same_sample_bytes"] = (
        identities.get("baseline") == identities.get("optimized")
        and len(identities.get("baseline", {})) == 6
    )
    failed |= not summary["same_sample_bytes"]
    (args.output_dir / "summary.json").write_text(
        json.dumps(summary, indent=2) + "\n", encoding="utf-8"
    )
    print(args.output_dir / "summary.json")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())

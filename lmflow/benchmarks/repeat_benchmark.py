#!/usr/bin/env python3
"""Run a JSON benchmark repeatedly and archive raw samples plus robust summaries.

Example:
    python lmflow/benchmarks/repeat_benchmark.py --samples 7 --warmup-runs 1 \
        --output report.json -- ./build-bench/lmflow/benchmarks/lmflow_native_throughput 10000 --json
"""

from __future__ import annotations

import argparse
from datetime import datetime, timezone
import json
import math
import platform
from pathlib import Path
import statistics
import subprocess
import sys
from typing import Any


_EXCLUDED_NUMERIC_FIELDS = {"iterations", "payload_bytes"}


def _is_number(value: Any) -> bool:
    return isinstance(value, (int, float)) and not isinstance(value, bool)


def _git_commit() -> str | None:
    try:
        return subprocess.run(
            ["git", "rev-parse", "HEAD"],
            check=True,
            capture_output=True,
            text=True,
        ).stdout.strip()
    except (OSError, subprocess.CalledProcessError):
        return None


def host_fingerprint() -> dict[str, Any]:
    return {
        "system": platform.system(),
        "release": platform.release(),
        "machine": platform.machine(),
        "processor": platform.processor() or None,
        "logical_cpu_count": __import__("os").cpu_count(),
        "python": platform.python_version(),
        "hostname": platform.node() or None,
    }


def parse_sample(stdout: str, sample_index: int) -> dict[str, Any]:
    try:
        report = json.loads(stdout)
    except json.JSONDecodeError as error:
        raise ValueError(f"sample {sample_index}: benchmark stdout is not valid JSON: {error}") from error
    if not isinstance(report, dict) or not isinstance(report.get("results"), list):
        raise ValueError(f"sample {sample_index}: expected a JSON object with a results array")
    if not isinstance(report.get("language"), str):
        raise ValueError(f"sample {sample_index}: missing string language field")
    names = []
    for result in report["results"]:
        if not isinstance(result, dict) or not isinstance(result.get("name"), str):
            raise ValueError(f"sample {sample_index}: each result must have a string name")
        names.append(result["name"])
        for key, value in result.items():
            if _is_number(value) and not math.isfinite(float(value)):
                raise ValueError(f"sample {sample_index}: {result['name']}.{key} is not finite")
    if len(names) != len(set(names)):
        raise ValueError(f"sample {sample_index}: duplicate benchmark result names")
    return report


def build_report(
    samples: list[dict[str, Any]],
    command: list[str],
    warmup_runs: int,
    environment: dict[str, Any] | None = None,
) -> dict[str, Any]:
    if not samples:
        raise ValueError("at least one measured sample is required")
    language = samples[0]["language"]
    expected_names = {item["name"] for item in samples[0]["results"]}
    for index, sample in enumerate(samples[1:], start=2):
        if sample["language"] != language:
            raise ValueError(f"sample {index}: language changed between runs")
        if {item["name"] for item in sample["results"]} != expected_names:
            raise ValueError(f"sample {index}: benchmark result names changed between runs")

    by_sample = [{item["name"]: item for item in sample["results"]} for sample in samples]
    aggregated = []
    for name in sorted(expected_names):
        rows = [sample[name] for sample in by_sample]
        result: dict[str, Any] = {"name": name, "sample_count": len(rows)}
        invariant_fields = set.intersection(*(set(row) for row in rows))
        for field in sorted(invariant_fields - {"name"}):
            values = [row[field] for row in rows]
            if field in _EXCLUDED_NUMERIC_FIELDS or not all(_is_number(v) for v in values):
                if all(value == values[0] for value in values):
                    result[field] = values[0]
                continue
            numeric = [float(value) for value in values]
            median = statistics.median(numeric)
            mad = statistics.median(abs(value - median) for value in numeric)
            result[field] = median
            result.setdefault("dispersion", {})[field] = {
                "median_absolute_deviation": mad,
                "minimum": min(numeric),
                "maximum": max(numeric),
            }
        result["raw_samples"] = rows
        aggregated.append(result)

    return {
        "schema_version": 1,
        "language": language,
        "metadata": {
            "captured_at_utc": datetime.now(timezone.utc).isoformat(),
            "source_commit": _git_commit(),
            "host": environment if environment is not None else host_fingerprint(),
            "command": command,
            "sample_count": len(samples),
            "warmup_runs": warmup_runs,
            # Preserve device name/type and any benchmark-specific metadata for every run.
            "sample_runs": [
                {key: value for key, value in sample.items() if key not in {"language", "results"}}
                for sample in samples
            ],
        },
        "results": aggregated,
    }


def run_command(command: list[str], samples: int, warmup_runs: int) -> list[dict[str, Any]]:
    collected = []
    total = warmup_runs + samples
    for index in range(total):
        completed = subprocess.run(command, check=True, capture_output=True, text=True)
        report = parse_sample(completed.stdout, index + 1)
        if index >= warmup_runs:
            collected.append(report)
    return collected


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--samples", type=int, default=7, help="measured process runs (default: 7)")
    parser.add_argument("--warmup-runs", type=int, default=1, help="discarded process runs (default: 1)")
    parser.add_argument("--output", type=Path, required=True, help="report JSON destination")
    parser.add_argument("command", nargs=argparse.REMAINDER, help="benchmark command; pass --json to it")
    args = parser.parse_args()
    command = args.command[1:] if args.command[:1] == ["--"] else args.command
    if args.samples < 1 or args.warmup_runs < 0:
        parser.error("--samples must be positive and --warmup-runs cannot be negative")
    if not command:
        parser.error("provide a benchmark command after --")
    reports = run_command(command, args.samples, args.warmup_runs)
    report = build_report(reports, command, args.warmup_runs)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    print(f"wrote {args.samples} samples for {len(report['results'])} benchmarks to {args.output}")


if __name__ == "__main__":
    main()

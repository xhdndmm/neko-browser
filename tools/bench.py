#!/usr/bin/env python3
"""Run the project's reproducible benchmarks and record the numbers.

This is the front door of the performance work: every optimization starts with
a measurement from here and ends with the same measurement re-run.  It only
orchestrates tools that already exist in the repository -- it invents no new
timing code:

  load      neko_browser --headless --dump-dom --perf-report   (a URL or file)
            summarized by tools/perf_report.py
  rss       peak RSS of a command, via tools/measure_rss.py
  ctest     selected unit test binaries, via ctest --preset <preset>

Each scenario runs |--repeat| times (default 3) and the median is what gets
compared, because wall-clock numbers on this project are noisy and are evidence,
never a gate (TESTING.md "时间相关测试", AGENTS.md 44).

Usage:
  tools/bench.py load --url file://$PWD/tests/pages/forms.html
  tools/bench.py load --url https://example.com --repeat 5
  tools/bench.py build --preset release
  tools/bench.py all --preset release --url file://$PWD/tests/pages/forms.html
  tools/bench.py rss --label dump-dom -- build/release/bin/neko_browser --version

Results are written to build/benchmarks/<timestamp>/ as:
  load.jsonl  -- every raw --perf-report line
  summary.tsv -- one row per measured metric with its median
  summary.md  -- the same table, for pasting into docs
Keep the directory: comparing two runs is `diff` on summary.tsv.
"""

from __future__ import annotations

import argparse
import json
import statistics
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

COUNTER_KEYS = ("requests", "connections_opened", "connections_reused", "bytes")
PHASE_KEYS = (
    "document",
    "first_frame",
    "stylesheets1",
    "fonts1",
    "scripts",
    "scripts_modules",
    "scripts_modules_wait",
    "scripts_modules_eval",
    "stylesheets2",
    "images",
    "pump",
    "post_load",
)
PUMP_KEYS = ("pump_turns", "pump_total_ms", "pump_max")


def find_browser(preset: str) -> Path:
    path = ROOT / "build" / preset / "bin" / "neko_browser"
    if not path.exists():
        sys.exit(f"error: {path} not found -- build the preset first (cmake --workflow --preset {preset})")
    return path


def run_load(browser: Path, url: str, repeat: int, out_dir: Path) -> list[dict]:
    reports = []
    raw_path = out_dir / "load.jsonl"
    with raw_path.open("w", encoding="utf-8") as raw:
        for _ in range(repeat):
            result = subprocess.run(
                [
                    str(browser),
                    "--headless",
                    "--url",
                    url,
                    "--dump-dom",
                    "--perf-report",
                ],
                capture_output=True,
                text=True,
            )
            if result.returncode != 0:
                sys.exit(f"error: browser exited {result.returncode} for {url}")
            for line in result.stdout.splitlines():
                start = line.find('{"wall_ms"')
                if start < 0:
                    continue
                report = json.loads(line[start:])
                reports.append(report)
                raw.write(line[start:] + "\n")
    if not reports:
        sys.exit("error: no --perf-report line produced (old build without the flag?)")
    return reports


def summary_rows(reports: list[dict]) -> list[tuple[str, str, float]]:
    """(group, metric, median) for the metrics worth comparing."""
    rows: list[tuple[str, str, float]] = [("wall", "wall_ms", statistics.median(r["wall_ms"] for r in reports))]
    for key in COUNTER_KEYS:
        values = [r.get(key, 0) for r in reports]
        # Counters are deterministic for the same page content; flag drift.
        mark = "" if len(set(values)) == 1 else " (varies)"
        rows.append(("counter", key + mark, statistics.median(values)))
    for key in PHASE_KEYS:
        rows.append(("phase", key, statistics.median(r.get("phases", {}).get(key, 0) for r in reports)))
    for key in PUMP_KEYS:
        rows.append(("pump", key, statistics.median(r.get(key, 0) for r in reports)))
    return rows


def write_summary(rows: list[tuple[str, str, float]], out_dir: Path, meta: dict) -> None:
    with (out_dir / "summary.tsv").open("w", encoding="utf-8") as tsv:
        tsv.write("# " + json.dumps(meta, ensure_ascii=False) + "\n")
        tsv.write("group\tmetric\tmedian\n")
        for group, metric, value in rows:
            tsv.write(f"{group}\t{metric}\t{value:g}\n")
    with (out_dir / "summary.md").open("w", encoding="utf-8") as md:
        md.write(f"# Benchmark {meta['when']}\n\n")
        md.write(f"- preset: `{meta.get('preset')}`\n- url: `{meta.get('url')}`\n")
        md.write(f"- repeat: {meta.get('repeat')}\n\n")
        md.write("| group | metric | median |\n| --- | --- | --- |\n")
        for group, metric, value in rows:
            md.write(f"| {group} | {metric} | {value:g} |\n")
    print(f"results in {out_dir}")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Run and record the project benchmarks.")
    sub = parser.add_subparsers(dest="scenario", required=True)

    load = sub.add_parser("load", help="page-load phases/counters on a URL or file")
    load.add_argument("--url", required=True)
    load.add_argument("--preset", default="release")
    load.add_argument("--repeat", type=int, default=3)

    rss = sub.add_parser("rss", help="peak RSS of a command")
    rss.add_argument("--label", default=None)
    rss.add_argument("command", nargs=argparse.REMAINDER)

    build = sub.add_parser("build", help="wall time of a full build of a preset")
    build.add_argument("--preset", default="release")

    all_ = sub.add_parser("all", help="build + load on one URL")
    all_.add_argument("--preset", default="release")
    all_.add_argument("--url", required=True)
    all_.add_argument("--repeat", type=int, default=3)

    args = parser.parse_args(argv)
    stamp = time.strftime("%Y%m%d-%H%M%S")
    out_dir = ROOT / "build" / "benchmarks" / stamp
    out_dir.mkdir(parents=True, exist_ok=True)

    if args.scenario == "rss":
        command = args.command
        if command and command[0] == "--":
            command = command[1:]
        argv_rss = [sys.executable, str(ROOT / "tools" / "measure_rss.py"), "--json"]
        if args.label:
            argv_rss += ["--label", args.label]
        argv_rss += ["--"] + command
        return subprocess.run(argv_rss).returncode

    if args.scenario == "build":
        start = time.monotonic()
        result = subprocess.run(["cmake", "--build", "--preset", args.preset, "--parallel"], cwd=ROOT)
        wall = time.monotonic() - start
        if result.returncode != 0:
            return result.returncode
        rows = [("build", f"wall_s ({args.preset})", wall)]
        write_summary(rows, out_dir, {"when": stamp, "preset": args.preset, "repeat": 1})
        return 0

    if args.scenario == "all":
        start = time.monotonic()
        result = subprocess.run(["cmake", "--build", "--preset", args.preset, "--parallel"], cwd=ROOT)
        if result.returncode != 0:
            return result.returncode
        build_s = time.monotonic() - start
        browser = find_browser(args.preset)
        reports = run_load(browser, args.url, args.repeat, out_dir)
        rows = [("build", f"wall_s ({args.preset})", build_s)] + summary_rows(reports)
        write_summary(rows, out_dir, {"when": stamp, "preset": args.preset, "url": args.url, "repeat": args.repeat})
        return 0

    # load
    browser = find_browser(args.preset)
    reports = run_load(browser, args.url, args.repeat, out_dir)
    write_summary(
        summary_rows(reports),
        out_dir,
        {"when": stamp, "preset": args.preset, "url": args.url, "repeat": args.repeat},
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

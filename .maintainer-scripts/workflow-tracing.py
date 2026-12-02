#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright (c) Marcus Holland-Moritz
# SPDX-License-Identifier: MIT

import argparse
import heapq
import json
import math
import re
import subprocess
import sys
import xml.etree.ElementTree as ET
from datetime import datetime, timezone
from functools import lru_cache
from pathlib import Path

US = 1_000_000
REPO = "/repos/mhx/dwarfs/actions/runs"
PHASES = ("lib", "tools", "fuse")
FULL_PHASES = ("lib-tools-fuse", "lib-tools", "lib-fuse", "tools-fuse", *PHASES)


def warn(message):
    print(f"Warning: {message}", file=sys.stderr)


def timestamp(value):
    # GitHub timestamps and the Linux container logs use UTC. Naive CTest
    # timestamps are resolved separately against their enclosing steps.
    dt = datetime.fromisoformat(value.replace("Z", "+00:00"))
    return round(dt.replace(tzinfo=dt.tzinfo or timezone.utc).timestamp() * US)


def span(name, category, start, duration, runner, lane=0, **details):
    event = dict(
        name=name, cat=category, ph="X", ts=start, dur=duration, pid=runner, tid=lane
    )
    if details:
        event["args"] = details
    return event


def interval(entry, category, runner):
    if not entry.get("started_at") or not entry.get("completed_at"):
        return None
    start = timestamp(entry["started_at"])
    duration = timestamp(entry["completed_at"]) - start
    if duration <= 0:
        return None
    return span(entry.get("name", "(unnamed)"), category, start, duration, runner)


def gh_json(endpoint, paginate=False):
    args = ["gh", "api"]
    if paginate:
        args += ["--paginate", "--slurp"]
    result = subprocess.run([*args, endpoint], check=True, capture_output=True)
    return json.loads(result.stdout)


def load_jobs(args):
    if args.input:
        data = json.loads(args.input.read_text())
    else:
        endpoint = f"{REPO}/{args.job}"
        if args.attempt is not None:
            endpoint += f"/attempts/{args.attempt}"
        pages = gh_json(f"{endpoint}/jobs?per_page=100", paginate=True)
        data = {"jobs": [job for page in pages for job in page["jobs"]]}
    return data.get("jobs", data) if isinstance(data, dict) else data


@lru_cache(maxsize=None)
def run_metadata(run_id):
    return gh_json(f"{REPO}/{run_id}")


def linux_config(name):
    match = re.match(r"linux \(([^)]+)\)", name, re.I)
    if not match:
        return None
    fields = match[1].split(", ")
    if len(fields) < 3:
        return None
    arch, dist, config = fields[:3]
    cross = ""
    if len(fields) > 3 and fields[3] not in ("true", "false"):
        cross = fields[3]
    return arch, dist, config, cross


@lru_cache(maxsize=None)
def workflow_log_dir(log_base, run_id, attempt):
    legacy = log_base / str(run_id)
    if attempt is None:
        return legacy
    current = legacy.with_name(f"{run_id}.{attempt}")
    if current.is_dir() or not legacy.is_dir():
        return current
    warn(
        f"{current} not found; falling back to {legacy}. "
        "Legacy logs may belong to a different attempt."
    )
    return legacy


def read_build_log(path, runner, earliest):
    events = []
    pending = {}
    with path.open() as stream:
        for line in stream:
            stamp, marker = line.strip().split("\t", 1)
            action, name = marker.split(":", 1)
            start = timestamp(stamp)
            if start < earliest:
                continue
            if action == "begin":
                pending[name] = start
            elif action == "end" and name in pending:
                begin = pending.pop(name)
                if start > begin:
                    events.append(span(name, "command", begin, start - begin, runner))
    return events


def linux_logs(args, job, config, step, attempt, earliest):
    arch, dist, build_type, cross = config
    run_id = job.get("run_id") or args.job
    directory = workflow_log_dir(args.log_base, run_id, attempt)
    suffix = f"{arch},{cross},{dist},{build_type}.log"
    build_log = directory / f"build-{suffix}"
    ninja_log = directory / f"ninja-{suffix}"
    commands = []
    if build_log.is_file():
        try:
            commands = read_build_log(build_log, step["pid"], earliest)
        except (OSError, ValueError) as exc:
            warn(f"Skipping {build_log}: {exc}")
        commands = [
            event
            for event in commands
            if step["ts"] - 2 * US <= event["ts"]
            and event["ts"] + event["dur"] <= step["ts"] + step["dur"] + 2 * US
        ]
    elif args.ninja:
        warn(f"Log file not found: {build_log}")
    if not args.ninja:
        return commands, []
    if not ninja_log.is_file():
        warn(f"Log file not found: {ninja_log}")
        return commands, []
    build_start = next((e["ts"] for e in commands if e["name"] == "build"), step["ts"])
    result = subprocess.run(
        [args.ninjatracing, str(ninja_log)], capture_output=True, check=True
    )
    targets = []
    for event in json.loads(result.stdout):
        if event.get("dur", 0) > 0:
            event["ts"] += build_start
            event["pid"] = step["pid"]
            targets.append(event)
    return commands, targets


def report_specs(name, steps, commands):
    """Yield (possible config IDs, phase suffixes, containing trace interval)."""
    config = linux_config(name)
    if config:
        arch, dist, build_type, cross = config
        if "notest" in build_type.split("-") or "Run Build" not in steps:
            return
        ids = (f"linux-{arch}-{dist}-{cross or 'native'}-{build_type}",)
        if "split" in build_type.split("-"):
            for phase in PHASES:
                yield ids, (phase,), steps["Run Build"]
        else:
            window = next(
                (e for e in commands if e["name"] == "test"), steps["Run Build"]
            )
            yield ids, FULL_PHASES, window
        return

    match = re.fullmatch(r"Windows \(([^,]+), ([^)]+)\)", name, re.I)
    if match and "Run Test" in steps:
        arch, config = match.groups()
        yield (
            f"windows-{arch}-{config.lower().replace(' ', '-')}",
        ), FULL_PHASES, steps["Run Test"]
        return

    match = re.fullmatch(
        r"macos \(([^,]+), ([^,]+), ([^,)]+)(?:, [^)]*)?\)", name, re.I
    )
    if match:
        arch, mode, config = match.groups()
        prefix = f"macos-{arch}-{mode}-"
        # The X64 matrix in older workflows used a sequence for config.
        ids = (
            (prefix + config, prefix + "default")
            if arch == "X64"
            else (prefix + config,)
        )
        for step, phases in (
            ("Run Full Test", FULL_PHASES),
            ("Run Library Test", ("lib",)),
            ("Run Tools Test", ("tools",)),
            ("Run FUSE Driver Test", ("fuse",)),
        ):
            if step in steps:
                # Full builds must not accidentally pick up split reports.
                if step == "Run Full Test":
                    phases = FULL_PHASES[:4]
                yield ids, phases, steps[step]
        return

    match = re.fullmatch(r"freebsd \(([^,]+), ([^)]+)\)", name, re.I)
    if match and "Run Build" in steps:
        arch, mode = match.groups()
        yield (f"freebsd-{arch}-{mode}",), FULL_PHASES, steps["Run Build"]


@lru_cache(maxsize=None)
def report_directory(base, run_number, attempt):
    matches = sorted(p for p in base.glob(f"{run_number}.{attempt}-*") if p.is_dir())
    if len(matches) != 1:
        warn(
            f"Expected one CTest directory for {run_number}.{attempt} in {base}; "
            f"found {len(matches)}"
            + (f": {', '.join(map(str, matches))}" if matches else "")
        )
        return None
    return matches[0]


def find_report(directory, ids, phases):
    # For ordinary build directories, also require the version in the filename
    # to agree with the directory name. Explicit release/archive paths can
    # have other directory naming conventions.
    match = re.fullmatch(r"\d+\.\d+-(.+)", directory.name)
    version = match[1] if match else "*"
    matches = sorted(
        {
            path
            for config in ids
            for phase in phases
            for path in directory.glob(f"dwarfs-{version}-{config}-{phase}-ctest.xml")
        }
    )
    if len(matches) != 1:
        warn(
            f"Expected one CTest report for {' / '.join(ids)} ({', '.join(phases)}) "
            f"in {directory}; found {len(matches)}"
            + (f": {', '.join(p.name for p in matches)}" if matches else "")
        )
        return None
    return matches[0]


def read_report(path):
    root = ET.parse(path).getroot()
    if root.tag != "testsuite":
        raise ValueError("expected a CTest JUnit testsuite")
    duration = float(root.attrib["time"])
    if not math.isfinite(duration) or duration < 0:
        raise ValueError("invalid run duration")
    cases = []
    for case in root.findall("testcase"):
        seconds = float(case.attrib["time"])
        if not math.isfinite(seconds) or seconds < 0:
            raise ValueError("invalid testcase duration")
        status = case.get("status", "run")
        cases.append((case.attrib["name"], round(seconds * US), status))
    if len(cases) != int(root.attrib["tests"]):
        raise ValueError("incomplete CTest report")
    return root.attrib["timestamp"], round(duration * US), cases


def report_start(stamp, duration, window, report_mtime):
    """Resolve a timezone-less CTest local timestamp using its enclosing CI step.

    CTest reports whole seconds for both start and elapsed time. Allow that
    rounding and GitHub's second-resolution step timestamps when matching.
    """
    dt = datetime.fromisoformat(stamp.replace("Z", "+00:00"))
    raw = timestamp(stamp)
    lo = window["ts"] - 2 * US
    hi = window["ts"] + window["dur"] + 2 * US - duration
    if dt.tzinfo is not None:
        return raw if lo <= raw <= hi else None
    # A naive timestamp may come from a runner in a different timezone.
    candidates = [
        raw - offset * 60 * US
        for offset in range(-12 * 60, 14 * 60 + 1, 15)
        if lo <= raw - offset * 60 * US <= hi
    ]
    if len(candidates) == 1:
        return candidates[0]
    # copy_test_logs runs immediately after CTest. The archived reports usually
    # retain this mtime, which helps disambiguate long split-build steps. Do
    # not depend on it for unambiguous matches (e.g. extracted archives).
    copied = [
        start
        for start in candidates
        if -2 * US <= report_mtime - start - duration <= 60 * US
    ]
    return copied[0] if len(copied) == 1 else None


def packed_cases(cases, capacity):
    """Pack measured durations into synthetic lanes, NOT a replay of CTest.

    Longest-first packing makes the duration distribution easy to inspect.
    Use at least ceil(sum / capacity) lanes, adding more if necessary. The
    resulting lane count is not the actual CTest parallelism.
    """
    active = sorted(
        (c for c in cases if c[1] > 0 and c[2] != "disabled"), key=lambda c: -c[1]
    )
    if not active:
        return []
    count = max(1, math.ceil(sum(c[1] for c in active) / capacity))
    lanes = [(0, i) for i in range(count)]
    heapq.heapify(lanes)
    packed = []
    for name, length, status in active:
        start, lane = heapq.heappop(lanes)
        if start + length > capacity:
            heapq.heappush(lanes, (start, lane))
            start, lane = 0, count
            count += 1
        heapq.heappush(lanes, (start + length, lane))
        packed.append((name, start, length, status, lane))
    return packed


def ctest_events(path, window):
    try:
        stamp, duration, cases = read_report(path)
        start = report_start(stamp, duration, window, round(path.stat().st_mtime * US))
        if start is None:
            raise ValueError(
                f"timestamp {stamp} cannot be uniquely placed in {window['name']}"
            )
    except (OSError, ET.ParseError, KeyError, ValueError) as exc:
        warn(f"Skipping {path}: {exc}")
        return []
    # Reuse the same numeric worker lanes as ninjatracing.
    # Account for the report's whole-second resolution, but keep the
    # synthetic events inside their enclosing interval.
    longest = max(
        (length for _, length, status in cases if status != "disabled"), default=0
    )
    if not longest:
        return []
    if longest > window["dur"]:
        warn(f"Skipping {path}: a test exceeds its enclosing {window['name']} interval")
        return []
    end = window["ts"] + window["dur"]
    start = max(window["ts"], min(start, end - longest))
    capacity = min(max(duration + US, longest), end - start)
    return [
        span(
            name,
            "ctest-estimated",
            start + offset,
            length,
            window["pid"],
            lane,
            report=path.name,
            status=status,
            timing="Measured duration; synthetic start and lane",
        )
        for name, offset, length, status, lane in packed_cases(cases, capacity)
    ]


def job_attempt(args, job):
    attempt = job.get("run_attempt") or args.attempt
    if attempt is None and not args.input:
        attempt = run_metadata(job.get("run_id") or args.job).get("run_attempt")
    return attempt


def job_report_directory(args, job, attempt):
    if args.ctest_dir:
        return args.ctest_dir
    if attempt is None:
        warn(
            "CTest reports require an attempt number; use --attempt with archived jobs"
        )
        return None
    number = args.run_number or job.get("run_number")
    if number is None:
        run_id = job.get("run_id") or args.job
        if not run_id:
            warn("No workflow run ID; use --run-number or --ctest-dir")
            return None
        number = run_metadata(run_id).get("run_number")
    if number is None:
        warn("No workflow run number; use --run-number or --ctest-dir")
        return None
    return report_directory(args.builds_base, number, attempt)


def job_ctest_events(args, job, attempt, steps, commands):
    specs = list(report_specs(job.get("name", ""), steps, commands))
    if not specs:
        return []
    directory = job_report_directory(args, job, attempt)
    if not directory:
        return []
    events = []
    for ids, phases, window in specs:
        path = find_report(directory, ids, phases)
        if path:
            events.extend(ctest_events(path, window))
    return events


def trace_job(args, job, earliest):
    runner = job.get("runner_name") or f"runner-{job.get('id', 0)}"
    job_event = interval(job, "job", runner)
    if not job_event:
        return []
    events = [job_event]
    steps = {}
    for step in job.get("steps", []):
        event = interval(step, "step", runner)
        if event:
            steps[event["name"]] = event
            events.append(event)
    if not (args.ninja or args.ctest):
        return events
    attempt = job_attempt(args, job)
    config = linux_config(job_event["name"])
    commands = []
    if config and "Run Build" in steps:
        commands, targets = linux_logs(
            args, job, config, steps["Run Build"], attempt, earliest
        )
        if args.ninja:
            events.extend(commands)
            events.extend(targets)
        elif args.ctest:
            # Keep the existing test command as the parent even without --ninja.
            events.extend(e for e in commands if e["name"] == "test")
    if args.ctest:
        events.extend(job_ctest_events(args, job, attempt, steps, commands))
    return events


def parse_args():
    parser = argparse.ArgumentParser(
        description="Convert GitHub Actions timings into a Chrome trace"
    )
    parser.add_argument("-i", "--input", type=Path, help="Archived GitHub jobs JSON")
    parser.add_argument("-j", "--job", help="GitHub Actions workflow run ID")
    parser.add_argument(
        "-a", "--attempt", type=int, help="Workflow run attempt (default: latest)"
    )
    parser.add_argument("-o", "--output", type=Path, default=Path("trace.json"))
    parser.add_argument(
        "-n", "--ninja", action="store_true", help="Include Ninja and build logs"
    )
    parser.add_argument(
        "--log-base",
        type=Path,
        default=Path("/mnt/opensource/artifacts/dwarfs/workflow-logs"),
    )
    parser.add_argument(
        "--ninjatracing", default="/home/mhx/git/github/ninjatracing/ninjatracing"
    )
    parser.add_argument(
        "--ctest",
        action="store_true",
        help="Include individual CTest durations in synthetic worker lanes from JUnit XML",
    )
    parser.add_argument(
        "--builds-base",
        type=Path,
        default=Path("/mnt/opensource/artifacts/dwarfs/builds"),
    )
    parser.add_argument(
        "--run-number", type=int, help="Workflow run number (avoids metadata lookup)"
    )
    parser.add_argument(
        "--ctest-dir",
        type=Path,
        help="Explicit report directory (e.g. archived or release reports)",
    )
    args = parser.parse_args()
    if not (args.input or args.job):
        parser.error("--input or --job is required")
    if args.attempt is not None and args.attempt < 1:
        parser.error("--attempt must be a positive integer")
    if args.run_number is not None and args.run_number < 1:
        parser.error("--run-number must be a positive integer")
    if args.ctest and args.ctest_dir and not args.ctest_dir.is_dir():
        parser.error(f"CTest report directory does not exist: {args.ctest_dir}")
    return parser, args


def main():
    parser, args = parse_args()
    jobs = load_jobs(args)
    starts = [timestamp(job["started_at"]) for job in jobs if job.get("started_at")]
    if not starts:
        parser.error("No started jobs found in the selected run")
    earliest = min(starts)
    print(
        f"Trace start time: {datetime.fromtimestamp(earliest / US, timezone.utc).isoformat()}"
    )
    events = []
    for job in jobs:
        events.extend(trace_job(args, job, earliest))
    with args.output.open("w") as stream:
        json.dump({"traceEvents": events}, stream, indent=2)
    counts = {
        category: sum(e.get("cat") == category for e in events)
        for category in ("job", "ctest-estimated")
    }
    reports = {e["args"]["report"] for e in events if e.get("cat") == "ctest-estimated"}
    print(
        f"Wrote {len(events)} events ({counts['job']} jobs, {len(reports)} CTest reports, "
        f"{counts['ctest-estimated']} estimated test events) to {args.output}"
    )


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright (c) Marcus Holland-Moritz
# SPDX-License-Identifier: MIT

"""Run the full CI test suite with bounded, last-successful-run CTest costs."""

import argparse
import math
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET

MAX_TESTS = 256
MIN_SECONDS = 1.0
MAX_SEED_BYTES = 1024 * 1024
COST_FILE = Path("Testing/Temporary/CTestCostData.txt")
REPORT = Path("ctest.xml")


def supported_name(name, allow_spaces):
    return (bool(name) and name != "---" and name == name.strip()
            and not any(c in name for c in "\r\n\0")
            and (allow_spaces or not any(c.isspace() for c in name)))


def render_seed(costs, allow_spaces):
    selected = sorted(
        ((name, cost) for name, cost in costs.items()
         if supported_name(name, allow_spaces) and cost >= MIN_SECONDS),
        key=lambda item: (-item[1], item[0]),
    )[:MAX_TESTS]
    lines = []
    remaining = MAX_SEED_BYTES - len("---\n")
    for name, cost in selected:
        line = f"{name} 1 {cost:.9g}\n"
        size = len(line.encode("utf-8"))
        if size <= remaining:
            lines.append(line)
            remaining -= size
    return "".join(lines) + "---\n"


def read_seed(path, allow_spaces):
    # Treat a stale, malformed or oversized cache as a cold start. In particular,
    # never pass a failed-test list or an unbounded cost history to CTest.
    with path.open("rb") as stream:
        data = stream.read(MAX_SEED_BYTES + 1)
    if len(data) > MAX_SEED_BYTES:
        raise ValueError("oversized timing seed")
    lines = data.decode("utf-8").rstrip("\n").split("\n")
    if not lines or lines[-1] != "---" or len(lines) > MAX_TESTS + 1:
        raise ValueError("invalid timing seed")
    costs = {}
    for line in lines[:-1]:
        name, runs, duration = line.rsplit(" ", 2)
        seconds = float(duration)
        if runs != "1" or not math.isfinite(seconds) or seconds < MIN_SECONDS:
            raise ValueError("invalid timing record")
        if not supported_name(name, True) or name in costs:
            raise ValueError("invalid or duplicate test name in timing seed")
        costs[name] = seconds
    return render_seed(costs, allow_spaces)


def seed_from_report(report, allow_spaces):
    root = ET.parse(report).getroot()
    if root.tag != "testsuite" or "tests" not in root.attrib:
        raise ValueError("expected a CTest JUnit report")
    cases = root.findall("testcase")
    if not cases or len(cases) != int(root.attrib["tests"]):
        raise ValueError("empty or incomplete test report")
    if int(root.get("failures", "0")) or int(root.get("errors", "0")):
        raise ValueError("test failures in report")
    costs = {}
    for case in cases:
        if case.find("failure") is not None or case.find("error") is not None:
            raise ValueError("test failure in report")
        if case.find("skipped") is not None or case.get("status") != "run":
            continue
        name = case.attrib["name"]
        seconds = float(case.attrib["time"])
        if not math.isfinite(seconds) or seconds < 0:
            raise ValueError("invalid test duration")
        # CTest can register more than one test with the same name.
        costs[name] = max(seconds, costs.get(name, 0.0))
    return render_seed(costs, allow_spaces)


def atomic_write(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    # Same-directory temporary file, so replacement is atomic even with
    # concurrent CI jobs. Close it before replacing (required on Windows).
    with tempfile.NamedTemporaryFile(mode="w", encoding="utf-8", newline="\n",
                                     dir=path.parent, delete=False) as stream:
        tmp = Path(stream.name)
        try:
            stream.write(data)
            stream.close()
            os.replace(tmp, path)
        finally:
            tmp.unlink(missing_ok=True)


def warn(exc):
    print(f"CTest timing seed: {exc}", file=sys.stderr, flush=True)


def run(seed, allow_spaces, command):
    # A previous interrupted or direct CTest run may have left an unbounded
    # local history. Always start from the bounded seed (or an empty file).
    data = "---\n"
    try:
        data = read_seed(seed, allow_spaces)
    except FileNotFoundError:
        pass
    except (OSError, ValueError) as exc:
        warn(exc)
    try:
        atomic_write(COST_FILE, data)
        print(f"CTest timing seed: loaded {len(data.splitlines()) - 1} hints", flush=True)
    except OSError as exc:
        warn(exc)

    # Never publish an old report if this invocation does not create one.
    can_publish = True
    try:
        REPORT.unlink(missing_ok=True)
    except OSError as exc:
        warn(exc)
        can_publish = False

    result = subprocess.call(command)
    if result == 0 and can_publish:
        try:
            data = seed_from_report(REPORT, allow_spaces)
            atomic_write(seed, data)
            print(f"CTest timing seed: saved {len(data.splitlines()) - 1} hints to {seed}",
                  flush=True)
        except (OSError, ValueError, KeyError, ET.ParseError) as exc:
            warn(exc)
        else:
            # Keep the local file bounded too; on failure leave CTest's own
            # data untouched for debugging / --rerun-failed.
            try:
                atomic_write(COST_FILE, data)
            except OSError as exc:
                warn(exc)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--seed", type=Path, required=True)
    parser.add_argument("--ctest-version", required=True)
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    command = args.command[1:] if args.command[:1] == ["--"] else args.command
    if not command:
        parser.error("missing CTest command")
    # CTest < 4.0 splits the cost record at the first spaces instead of
    # the last two. Safe names still provide useful scheduling hints there.
    allow_spaces = int(args.ctest_version.split(".", 1)[0]) >= 4
    return run(args.seed, allow_spaces, command)


if __name__ == "__main__":
    sys.exit(main())

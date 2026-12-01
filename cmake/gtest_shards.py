# SPDX-FileCopyrightText: Copyright (c) Marcus Holland-Moritz
# SPDX-License-Identifier: MIT

from collections import Counter
from pathlib import Path
import hashlib
import json
import os
import re
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET

BATCH_SIZE = 32


def cases(path, *, executed=False):
    root = ET.parse(path).getroot()
    if root.tag != "testsuites":
        raise ValueError(f"Not a Google Test report: {path}")
    if executed and any(int(root.get(key, "0")) for key in ("failures", "errors")):
        raise ValueError(f"Unsuccessful Google Test report: {path}")
    names = []
    for suite in root.findall("testsuite"):
        tests = suite.findall("testcase")
        if int(suite.attrib["tests"]) != len(tests):
            raise ValueError(f"Incomplete suite in {path}")
        for test in tests:
            name = suite.attrib["name"] + "." + test.attrib["name"]
            if not re.fullmatch(r"[a-zA-Z0-9_./]+", name):
                raise ValueError(f"Cannot use as an exact Google Test filter: {name!r}")
            if executed and (
                test.get("status") != "run"
                or test.get("result") not in ("completed", "skipped")
            ):
                raise ValueError(f"Test did not run: {name}")
            names.append(name)
    if len(set(names)) != len(names):
        raise ValueError(f"Duplicate test names in {path}")
    return names


def disabled(name):
    return any(part.startswith("DISABLED_") for part in re.split(r"[/.]", name))


def quote(arg):
    """Quote an argument in a generated CTest include file."""
    eq = "="
    while f"]{eq}]" in arg:
        eq += "="
    return f"[{eq}[{arg}]{eq}]"


def command(name, *args):
    return f"{name}({' '.join(quote(str(arg)) for arg in args)})\n"


def discover(filter_, target, suffix, env, output, executor):
    with tempfile.TemporaryDirectory(prefix="dwarfs-gtest-") as tmp:
        report = Path(tmp) / "list.xml"
        subprocess.run(
            [
                *executor,
                "--gtest_list_tests",
                f"--gtest_filter={filter_}",
                f"--gtest_output=xml:{report}",
            ],
            check=True,
            timeout=120,
            env=dict(os.environ, GTEST_TOTAL_SHARDS="1", GTEST_SHARD_INDEX="0"),
            stdout=subprocess.DEVNULL,
        )
        names = sorted(cases(report))

    output = Path(output)
    workdir = Path.cwd()
    script = ""
    enabled = [name for name in names if not disabled(name)]
    for name in names:
        if disabled(name):
            ctest_name = f"{target}.disabled.{name}{suffix}"
            script += command(
                "add_test",
                ctest_name,
                *executor,
                f"--gtest_filter={name}",
                "--gtest_also_run_disabled_tests",
            )
            script += command(
                "set_tests_properties",
                ctest_name,
                "PROPERTIES",
                "DISABLED",
                "TRUE",
                "WORKING_DIRECTORY",
                workdir,
                "ENVIRONMENT",
                env,
            )

    count = (len(enabled) + BATCH_SIZE - 1) // BATCH_SIZE
    for i in range(count):
        batch = ":".join(enabled[i::count])
        # Do not reuse a CTest timing hint for a different batch
        digest = hashlib.sha256(batch.encode("utf-8")).hexdigest()[:12]
        name = f"{target}.shard.{i:03d}.{digest}{suffix}"
        report = output.with_name(f"{output.stem}.{i:03d}.xml")
        script += command(
            "add_test",
            name,
            sys.executable,
            Path(__file__).resolve(),
            "run",
            batch,
            report,
            "--",
            *executor,
        )
        script += command(
            "set_tests_properties",
            name,
            "PROPERTIES",
            "WORKING_DIRECTORY",
            workdir,
            "ENVIRONMENT",
            env,
        )

    temp = output.with_suffix(".tmp")
    temp.write_text(script, encoding="utf-8")
    temp.replace(output)
    if names:
        print(
            f"Google Test discovery: {target}{suffix}: "
            f"{len(enabled)} cases in {count} batches, "
            f"{len(names) - len(enabled)} disabled cases",
            file=sys.stderr,
            flush=True,
        )


def run(batch, report, executor):
    report = Path(report)
    report.unlink(missing_ok=True)
    result = subprocess.run(
        [
            *executor,
            f"--gtest_filter={batch}",
            "--gtest_repeat=1",
            "--gtest_also_run_disabled_tests=0",
            f"--gtest_output=xml:{report}",
        ],
        env=dict(os.environ, GTEST_TOTAL_SHARDS="1", GTEST_SHARD_INDEX="0"),
    )
    if result.returncode:
        return 1
    expected = Counter(batch.split(":"))
    actual = Counter(cases(report, executed=True))
    if actual != expected:
        raise ValueError(
            f"Shard inventory mismatch: missing {list((expected - actual).elements())}; "
            f"unexpected {list((actual - expected).elements())}"
        )
    print(
        f"Verified all {sum(expected.values())} Google Test cases in this shard.",
        flush=True,
    )
    return 0


def summary(ctest):
    result = subprocess.run(
        [*ctest, "--show-only=json-v1"],
        check=True,
        stdout=subprocess.PIPE,
        encoding="utf-8",
    )
    tests = json.loads(result.stdout)["tests"]
    individual = batched = batches = disabled_count = 0
    helper = Path(__file__).resolve()
    for test in tests:
        cmd = test.get("command")
        if not cmd:
            raise ValueError(
                f"Test has no executable command: {test['name']}; build first"
            )
        if len(cmd) >= 5 and cmd[2] == "run" and Path(cmd[1]).resolve() == helper:
            names = cmd[3].split(":")
            if not all(re.fullmatch(r"[a-zA-Z0-9_./]+", n) for n in names):
                raise ValueError(f"Invalid batch registration: {test['name']}")
            batched += len(names)
            batches += 1
        else:
            individual += 1
            if any(
                p["name"] == "DISABLED" and p["value"]
                for p in test.get("properties", [])
            ):
                disabled_count += 1
    print("Google Test discovery summary:")
    print(f"  Individually registered cases: {individual:7d}")
    print(f"    of which disabled:           {disabled_count:7d}")
    print(f"  Batched cases:                 {batched:7d}")
    print(f"  Batches:                       {batches:7d}")
    print(f"  Total underlying cases:        {individual + batched:7d}")
    print(f"  Total CTest entries:           {len(tests):7d}")


if __name__ == "__main__":
    mode, *args = sys.argv[1:]
    try:
        sep = args.index("--")
        if mode == "discover":
            discover(*args[:sep], args[sep + 1 :])
        elif mode == "summary":
            summary(args[sep + 1 :])
        elif mode == "run":
            sys.exit(run(*args[:sep], args[sep + 1 :]))
        else:
            raise ValueError(f"Unknown mode: {mode}")
    except (
        OSError,
        ValueError,
        KeyError,
        ET.ParseError,
        subprocess.SubprocessError,
    ) as error:
        sys.exit(f"Google Test sharding: {error}")

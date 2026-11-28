#!/usr/bin/env python3
"""Write a ctest pass rate into the GitHub step summary.

Exit 0 when --report-only is set, or when the number of passes is at least
--min-passes. Otherwise exit 1. A missing JUnit file exits 1 so a build that
never produced results is not reported as a pass.
"""

import argparse
import os
import sys
import xml.etree.ElementTree as ET


def load_cases(path):
    root = ET.parse(path).getroot()
    return list(root.iter("testcase"))


def case_name(case):
    name = case.get("name") or case.get("classname") or "(unnamed)"
    classname = case.get("classname") or ""
    if classname and classname != name and not name.startswith(classname):
        return f"{classname}.{name}"
    return name


def classify(cases):
    failed = []
    skipped = []
    passed = []
    for case in cases:
        name = case_name(case)
        if case.find("failure") is not None or case.find("error") is not None:
            failed.append(name)
        elif case.find("skipped") is not None or case.get("status") == "skipped":
            skipped.append(name)
        else:
            passed.append(name)
    return passed, failed, skipped


def sanitizer_lines(path, limit):
    patterns = (
        "SUMMARY: ThreadSanitizer",
        "SUMMARY: UndefinedBehaviorSanitizer",
        "WARNING: ThreadSanitizer",
        "runtime error:",
    )
    found = []
    with open(path, errors="replace") as handle:
        for line in handle:
            text = line.rstrip()
            if any(p in text for p in patterns):
                found.append(text)
                if len(found) >= limit:
                    break
    return found


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--junit", required=True)
    parser.add_argument("--title", required=True)
    parser.add_argument("--note", default="")
    parser.add_argument("--log")
    parser.add_argument("--min-passes", type=int)
    parser.add_argument("--report-only", action="store_true")
    parser.add_argument("--log-limit", type=int, default=120)
    args = parser.parse_args()

    lines = [f"### {args.title}", ""]
    exit_code = 0
    passed, failed, skipped = [], [], []
    total = 0
    if not os.path.isfile(args.junit):
        lines.append(f"No JUnit results at `{args.junit}`.")
        exit_code = 1
    else:
        passed, failed, skipped = classify(load_cases(args.junit))
        total = len(passed) + len(failed) + len(skipped)
        if total == 0:
            lines.append("ctest produced a JUnit file with no tests.")
            exit_code = 1
        else:
            lines.append(
                f"**{len(passed)}/{total} passed** "
                f"({len(failed)} failed, {len(skipped)} skipped)."
            )
            if args.min_passes is not None:
                lines.append("")
                lines.append(
                    f"The job fails only when fewer than {args.min_passes} tests pass. "
                    "The count above is the raw ctest result."
                )
                if len(passed) < args.min_passes:
                    exit_code = 1
            elif failed:
                exit_code = 1
        if args.note:
            lines.extend(["", args.note])
        if failed:
            lines.extend(["", "#### Failed"])
            lines.extend(f"- `{name}`" for name in failed)
        if skipped:
            lines.extend(["", "#### Skipped"])
            lines.extend(f"- `{name}`" for name in skipped)

    if args.log and os.path.isfile(args.log):
        reports = sanitizer_lines(args.log, args.log_limit)
        lines.extend(["", "#### Sanitizer reports"])
        if reports:
            lines.append("")
            lines.append("```")
            lines.extend(reports)
            lines.append("```")
        else:
            lines.append("")
            lines.append("No ThreadSanitizer or UndefinedBehaviorSanitizer summary lines in the log.")

    text = "\n".join(lines) + "\n"
    sys.stdout.write(text)
    summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if summary:
        with open(summary, "a") as handle:
            handle.write(text)

    if failed:
        above = args.min_passes is not None and len(passed) >= args.min_passes
        level = "warning" if above else "error"
        for name in failed:
            print(f"::{level} title={args.title}::{name} failed")
    if args.report_only:
        return 0
    return exit_code


if __name__ == "__main__":
    sys.exit(main())

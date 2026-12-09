#!/usr/bin/env python3
"""Diagnose common LarpCity Neo startup/runtime failures from play.log.

This is a best-effort triage helper. It does not modify the installation or
claim that an unrecognized log is healthy.
"""
from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path
from typing import Callable


BUILD_RE = re.compile(r"larp build\s+([^\r\n]+)", re.IGNORECASE)
ADAPTER_RE = re.compile(
    r"host device: selected high-performance adapter adapter=(.+?) "
    r"vendor=(0x[0-9a-fA-F]+) vram_mb=(\d+)",
    re.IGNORECASE,
)
SDL_RE = re.compile(
    r"SDL3\.dll not loaded from (.+?) \(os error (\d+);",
    re.IGNORECASE,
)
CRASH_RE = re.compile(
    r"larp: (?:first-chance |unhandled )?exception (0x[0-9a-fA-F]+)",
    re.IGNORECASE,
)


def analyze(log_text: str, path_exists: Callable[[str], bool] | None = None) -> dict:
    """Return a stable, JSON-serializable summary of recognized log signatures."""
    exists = path_exists or (lambda value: Path(value).is_file())
    build_match = BUILD_RE.search(log_text)
    adapter_match = ADAPTER_RE.search(log_text)
    result = {
        "build": build_match.group(1).strip() if build_match else None,
        "adapter": (
            {
                "name": adapter_match.group(1).strip(),
                "vendor_id": adapter_match.group(2).lower(),
                "vram_mb": int(adapter_match.group(3)),
            }
            if adapter_match
            else None
        ),
        "findings": [],
    }

    sdl_match = SDL_RE.search(log_text)
    if sdl_match:
        dll_path = sdl_match.group(1).strip().strip('"')
        error = int(sdl_match.group(2))
        present = exists(dll_path)
        if present:
            code = "SDL3_DEPENDENCY_LOAD_FAILED"
            message = (
                "SDL3.dll exists at the reported path but Windows could not load it. "
                "Check its architecture and dependent runtime DLLs; Win32 error 126 "
                "can mean a dependency is missing, not that SDL3.dll itself is absent."
            )
        else:
            code = "SDL3_DLL_MISSING"
            message = (
                "SDL3.dll is absent from the reported path. Install the matching x64 "
                "SDL3 runtime beside larp.exe or set LARP_SDL_PATH to the directory "
                "that contains SDL3.dll."
            )
        result["findings"].append(
            {
                "severity": "error",
                "code": code,
                "message": message,
                "path": dll_path,
                "win32_error": error,
            }
        )
    elif re.search(r"host pads: from XInput, which sees no DualShock 4 or DualSense", log_text, re.I):
        result["findings"].append(
            {
                "severity": "warning",
                "code": "DUALSENSE_FALLBACK",
                "message": (
                    "The controller backend fell back to XInput. DualShock 4 and "
                    "DualSense devices are not exposed through that fallback; inspect "
                    "the earlier SDL3 load/init messages in this log."
                ),
            }
        )

    crash_codes = list(dict.fromkeys(match.group(1).lower() for match in CRASH_RE.finditer(log_text)))
    for code in crash_codes:
        result["findings"].append(
            {
                "severity": "error",
                "code": "TITLE_EXCEPTION",
                "message": (
                    "The log contains a title exception. The code alone is not enough "
                    "to identify the cause; preserve the surrounding stack and build identity."
                ),
                "exception": code,
            }
        )

    if "did not finish suspending in time" in log_text.lower():
        result["findings"].append(
            {
                "severity": "warning",
                "code": "SUSPEND_TIMEOUT",
                "message": (
                    "Shutdown did not finish suspending within its deadline. Compare "
                    "the final lifecycle and worker-thread messages before attributing "
                    "this to a crash or GPU hang."
                ),
            }
        )

    return result


def render_text(report: dict) -> str:
    lines = ["LarpCity Neo log diagnosis"]
    lines.append(f"Build: {report['build'] or 'not found'}")
    adapter = report["adapter"]
    if adapter:
        lines.append(
            f"Adapter: {adapter['name']} ({adapter['vendor_id']}), {adapter['vram_mb']} MiB VRAM"
        )
    else:
        lines.append("Adapter: not found")
    if not report["findings"]:
        lines.append("No recognized failure signature found; this does not prove the run is healthy.")
    for finding in report["findings"]:
        lines.append(f"[{finding['severity'].upper()}] {finding['code']}: {finding['message']}")
        if finding.get("path"):
            lines.append(f"  Path: {finding['path']}")
        if finding.get("win32_error") is not None:
            lines.append(f"  Win32 error: {finding['win32_error']}")
        if finding.get("exception"):
            lines.append(f"  Exception: {finding['exception']}")
    return "\n".join(lines)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Summarize known LarpCity Neo runtime failures in a play.log."
    )
    parser.add_argument("log", type=Path, help="path to play.log")
    parser.add_argument("--json", action="store_true", help="print machine-readable JSON")
    args = parser.parse_args(argv)
    try:
        log_text = args.log.read_text(encoding="utf-8-sig", errors="replace")
    except OSError as exc:
        print(f"Error reading {args.log}: {exc}", file=sys.stderr)
        return 2
    report = analyze(log_text)
    print(json.dumps(report, indent=2, ensure_ascii=False) if args.json else render_text(report))
    return 1 if any(item["severity"] == "error" for item in report["findings"]) else 0


if __name__ == "__main__":
    raise SystemExit(main())

#!/usr/bin/env python3
# Copyright(c) 2015-2026 Panos Karabelas
# Licensed under the Spartan Engine License. See license.md in the repository root.
# https://github.com/PanosK92/SpartanEngine/blob/master/license.md
# Commercial use requires written permission and negotiated payment terms.

"""Run the packaged editor's CPU-only startup check and retain CI diagnostics."""

import argparse
import html
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import time


def describe_exit_code(returncode):
    hex_code = f"0x{returncode & 0xffffffff:08X}"
    if sys.platform != "win32" and returncode < 0:
        sig_num = -returncode
        try:
            sig_name = signal.Signals(sig_num).name
        except ValueError:
            sig_name = f"SIG{sig_num}"
        return f"{returncode} ({hex_code}, {sig_name})"
    return f"{returncode} ({hex_code})"


def run_tool(cmd, cwd, timeout=45):
    try:
        completed = subprocess.run(
            cmd,
            cwd=cwd,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=timeout,
            check=False,
        )
        return completed.stdout.strip()
    except subprocess.TimeoutExpired as error:
        partial = error.stdout.decode("utf-8", errors="replace") if isinstance(error.stdout, bytes) else (error.stdout or "")
        return f"(timed out after {timeout}s)\n{partial.strip()}"
    except OSError as error:
        return f"(failed to run {cmd[0]}: {error})"


def format_macos_ips(ips_path):
    raw = ips_path.read_text(encoding="utf-8", errors="replace")
    lines = raw.splitlines()
    if not lines:
        return f"{ips_path.name}: empty"

    # macOS 12+ .ips files have a JSON header on line 1 followed by the full JSON body.
    try:
        body = json.loads("\n".join(lines[1:]))
    except json.JSONDecodeError:
        return f"File: {ips_path}\n" + "\n".join(lines[:120])

    out = [f"File: {ips_path}"]
    for key in ("exception", "termination", "asi", "asiBacktrace", "vmRegionInfo"):
        if key in body:
            out.append(f"{key}: {json.dumps(body[key], indent=2)}")

    images = body.get("usedImages", [])
    threads = body.get("threads", [])
    faulting = body.get("faultingThread")
    if isinstance(faulting, int) and 0 <= faulting < len(threads):
        thread = threads[faulting]
        out.append(f"\nFaulting thread {faulting} ({thread.get('name', 'unnamed')}):")
        for idx, frame in enumerate(thread.get("frames", [])[:60]):
            img_idx = frame.get("imageIndex", -1)
            img_name = images[img_idx].get("name", "?") if 0 <= img_idx < len(images) else "?"
            symbol = frame.get("symbol")
            sym_loc = frame.get("symbolLocation")
            offset = frame.get("imageOffset", 0)
            src = f" ({frame['sourceFile']}:{frame.get('sourceLine', '?')})" if "sourceFile" in frame else ""
            if symbol:
                loc = f" + {sym_loc}" if sym_loc is not None else ""
                out.append(f"  #{idx:02d} {img_name}: {symbol}{loc}{src}")
            else:
                out.append(f"  #{idx:02d} {img_name} + 0x{offset:x}{src}")

    return "\n".join(out)


def find_recent_macos_ips(executable_name, started_at):
    roots = [
        Path.home() / "Library" / "Logs" / "DiagnosticReports",
        Path("/Library/Logs/DiagnosticReports"),
    ]
    # CrashReporter writes .ips asynchronously right after SIGABRT/SIGSEGV.
    for attempt in range(8):
        candidates = []
        for root in roots:
            if not root.exists():
                continue
            for pattern in (f"{executable_name}*.ips", f"{executable_name}*.crash"):
                for path in root.glob(pattern):
                    try:
                        mtime = path.stat().st_mtime
                    except OSError:
                        continue
                    if mtime >= started_at - 2.0:
                        candidates.append((mtime, path))
        if candidates:
            candidates.sort(key=lambda item: item[0], reverse=True)
            return candidates[0][1]
        if attempt < 7:
            time.sleep(0.5)
    return None


def collect_crash_diagnostics(executable, directory, returncode, started_at, log_exists):
    notes = []

    if sys.platform == "darwin":
        if not log_exists and shutil.which("otool"):
            notes.append("=== otool -L ===\n" + run_tool(["otool", "-L", str(executable)], directory, timeout=15))

        if returncode is not None and returncode < 0:
            ips = find_recent_macos_ips(executable.name, started_at)
            if ips is not None:
                notes.append("=== macOS DiagnosticReport ===\n" + format_macos_ips(ips))
            else:
                notes.append("=== macOS DiagnosticReport ===\n(no recent .ips report found)")

            if shutil.which("lldb"):
                lldb_cmd = [
                    "lldb",
                    "--batch",
                    "-o", "settings set target.process.stop-on-sharedlibrary-events false",
                    "-o", "process launch -- --ci-smoke-test",
                    "-o", "thread backtrace all",
                    "-o", "quit",
                    "--",
                    str(executable),
                ]
                notes.append("=== lldb backtrace ===\n" + run_tool(lldb_cmd, directory, timeout=45))

    elif sys.platform.startswith("linux"):
        if not log_exists and shutil.which("ldd"):
            notes.append("=== ldd ===\n" + run_tool(["ldd", str(executable)], directory, timeout=15))

        if returncode is not None and returncode < 0 and shutil.which("gdb"):
            gdb_cmd = [
                "gdb",
                "-batch",
                "-ex", "run --ci-smoke-test",
                "-ex", "thread apply all bt",
                "--args",
                str(executable),
            ]
            notes.append("=== gdb backtrace ===\n" + run_tool(gdb_cmd, directory, timeout=45))

    return "\n\n".join(notes).strip()


def demangle_if_available(text):
    if not text or not shutil.which("c++filt"):
        return text
    try:
        completed = subprocess.run(
            ["c++filt"],
            input=text,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=10,
            check=False,
        )
        return completed.stdout if completed.returncode == 0 and completed.stdout else text
    except OSError:
        return text


def emit_ci_error_annotations(result, details):
    def escape(text):
        return text.replace("%", "%25").replace("\r", "%0D").replace("\n", "%0A")

    print(f"::error title=Startup smoke test::{escape(result)}")

    # GitHub annotations are public even when job logs/artifacts require login; chunk to ~3.5 KB each.
    payload = details.strip()
    if not payload:
        return
    chunk_size = 3500
    max_chunks = 6
    for index in range(0, min(len(payload), chunk_size * max_chunks), chunk_size):
        chunk = payload[index : index + chunk_size]
        part = index // chunk_size + 1
        print(f"::error title=Startup smoke test diagnostics ({part})::{escape(chunk)}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--timeout", type=float, default=120)
    args = parser.parse_args()
    if args.timeout <= 0:
        parser.error("--timeout must be positive")

    executable = args.executable.resolve()
    directory = executable.parent
    diagnostics = directory / "logs"
    diagnostics.mkdir(exist_ok=True)
    log = diagnostics / "log.txt"
    report = diagnostics / "smoke_test_report.txt"
    stdout = diagnostics / "smoke_test_stdout.txt"
    stderr = diagnostics / "smoke_test_stderr.txt"
    crash = diagnostics / "smoke_test_crash.txt"
    result = "FAIL: startup smoke test did not complete"
    passed = False
    returncode = None
    started_at = time.time()

    try:
        # A stale success marker or crash report must never bleed across runs.
        log.unlink(missing_ok=True)
        crash.unlink(missing_ok=True)
        if sys.platform == "win32":
            import ctypes
            # Children inherit this: loader failures/crashes must not wait on a dialog.
            ctypes.windll.kernel32.SetErrorMode(0x0001 | 0x0002 | 0x8000)
        with stdout.open("w", encoding="utf-8") as out, stderr.open("w", encoding="utf-8") as err:
            process = subprocess.run(
                [str(executable), "--ci-smoke-test"],
                cwd=directory,
                stdout=out,
                stderr=err,
                timeout=args.timeout,
                check=False,
            )
        returncode = process.returncode
        text = log.read_text(encoding="utf-8", errors="replace") if log.exists() else ""
        if process.returncode != 0:
            result = f"FAIL: editor exited with code {describe_exit_code(process.returncode)}"
        elif "STARTUP_SMOKE_TEST_PASSED" not in text:
            result = "FAIL: editor exited without confirming idle ticks and clean shutdown"
        elif any(line.startswith("Error: ") for line in text.splitlines()):
            result = "FAIL: engine logged errors during startup or shutdown"
        else:
            result = "PASS: editor initialized, completed 10 idle ticks and shut down without a GPU"
            passed = True
    except subprocess.TimeoutExpired:
        result = f"FAIL: editor timed out after {args.timeout:g} seconds (process killed)"
    except OSError as error:
        result = f"FAIL: could not run startup smoke test: {error}"

    if not passed:
        crash_info = collect_crash_diagnostics(executable, directory, returncode, started_at, log.exists())
        if crash_info:
            crash.write_text(demangle_if_available(crash_info) + "\n", encoding="utf-8")

    sections = [executable.name, result]
    for path in (log, stdout, stderr, crash):
        if path == crash and not path.exists():
            continue
        content = path.read_text(encoding="utf-8", errors="replace") if path.exists() else "(not produced)"
        if path == stderr and not passed:
            content = demangle_if_available(content)
        sections.extend([f"\n--- {path.name} (last 120 lines) ---", "\n".join(content.splitlines()[-120:])])
    details = "\n".join(sections) + "\n"
    report.write_text(details, encoding="utf-8")
    print(result)
    if not passed:
        print(details)
    summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if summary:
        with open(summary, "a", encoding="utf-8") as file:
            file.write(f"### Startup smoke test: {html.escape(executable.name)}\n\n")
            file.write(f"<pre>{html.escape(details[-20000:])}</pre>\n\n")
            if not passed:
                file.write("Download the smoke-test artifact for the full log.txt and process output.\n")
    if not passed and os.environ.get("GITHUB_ACTIONS") == "true":
        emit_ci_error_annotations(result, details)
    return 0 if passed else 1


if __name__ == "__main__":
    sys.exit(main())

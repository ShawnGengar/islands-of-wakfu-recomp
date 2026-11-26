#!/usr/bin/env python3
"""Run a command with a hard maximum timeout (<= 25s) and forced tree kill."""

from __future__ import annotations

import argparse
import os
import subprocess
import sys


MAX_ALLOWED_TIMEOUT_SEC = 25.0


def kill_process_tree(pid: int) -> None:
    if os.name == "nt":
        subprocess.run(
            ["taskkill", "/F", "/T", "/PID", str(pid)],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            check=False,
        )


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Execute a command with hard <=25s timeout and forced process-tree termination."
    )
    parser.add_argument(
        "--timeout",
        type=float,
        default=MAX_ALLOWED_TIMEOUT_SEC,
        help=f"Timeout in seconds (must be > 0 and <= {MAX_ALLOWED_TIMEOUT_SEC}).",
    )
    parser.add_argument(
        "--expect-timeout",
        action="store_true",
        help="Return 0 only if the child times out and is forcefully killed.",
    )
    parser.add_argument("cmd", nargs=argparse.REMAINDER, help="Command to execute (after --).")
    args = parser.parse_args()

    if args.timeout <= 0.0 or args.timeout > MAX_ALLOWED_TIMEOUT_SEC:
        print(
            f"[ERROR] Timeout {args.timeout}s violates project policy (0 < timeout <= {MAX_ALLOWED_TIMEOUT_SEC}s).",
            file=sys.stderr,
        )
        return 2

    cmd = list(args.cmd)
    if cmd and cmd[0] == "--":
        cmd = cmd[1:]
    if not cmd:
        print("[ERROR] No command specified after '--'.", file=sys.stderr)
        return 2

    if os.name == "nt" and os.path.exists(cmd[0]):
        cmd[0] = os.path.normpath(cmd[0])

    creation_flags = subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0
    proc = subprocess.Popen(cmd, creationflags=creation_flags)

    try:
        rc = proc.wait(timeout=args.timeout)
    except subprocess.TimeoutExpired:
        kill_process_tree(proc.pid)
        try:
            proc.kill()
            proc.wait(timeout=3.0)
        except Exception:
            pass
        print(
            f"[TIMEOUT] Process PID={proc.pid} exceeded {args.timeout:.2f}s; tree forcefully terminated.",
            file=sys.stderr,
        )
        return 0 if args.expect_timeout else 124

    if args.expect_timeout:
        print(
            f"[ERROR] Process PID={proc.pid} exited early with code {rc} instead of timing out.",
            file=sys.stderr,
        )
        return 1

    return rc


if __name__ == "__main__":
    sys.exit(main())

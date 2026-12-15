#!/usr/bin/env python3
"""Collect H200 unified logs since boot into a private, bounded local archive."""
import argparse
import datetime
import os
from pathlib import Path
import re
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--directory", type=Path, default=Path.home() / "Library/Logs/H200DriverKit")
    parser.add_argument("--full-boot", action="store_true", help="Include the entire boot session")
    args = parser.parse_args()
    args.directory.mkdir(parents=True, exist_ok=True, mode=0o700)
    boot = subprocess.check_output(["/usr/sbin/sysctl", "-n", "kern.boottime"], text=True)
    match = re.search(r"sec\s*=\s*(\d+)", boot)
    if not match:
        raise RuntimeError("Cannot determine boot time")
    seconds = int(match.group(1))
    start = datetime.datetime.fromtimestamp(seconds).strftime("%Y-%m-%d %H:%M:%S")
    dest = args.directory / ("boot-" + str(seconds) + ".log")
    end_seconds = min(int(datetime.datetime.now().timestamp()), seconds + 600)
    command = ["/usr/bin/log", "show", "--start", start, "--style", "compact",
               "--info", "--predicate", 'eventMessage BEGINSWITH "H200:"']
    if not args.full_boot:
        command += ["--end", datetime.datetime.fromtimestamp(end_seconds).strftime("%Y-%m-%d %H:%M:%S")]
    fd, temporary = tempfile.mkstemp(prefix=".h200-", dir=args.directory)
    try:
        with os.fdopen(fd, "wb") as output:
            subprocess.run(command, stdout=output, stderr=subprocess.PIPE, timeout=90, check=True)
        os.replace(temporary, dest)
    finally:
        if os.path.exists(temporary):
            os.unlink(temporary)
    cutoff = datetime.datetime.now().timestamp() - 30 * 86400
    files = sorted((p for p in args.directory.iterdir()
                    if re.fullmatch(r"boot-\d+\.log", p.name) and not p.is_symlink() and p.is_file()),
                   key=lambda p: int(p.stem.split("-")[1]), reverse=True)
    for index, path in enumerate(files):
        if index >= 10 or int(path.stem.split("-")[1]) < cutoff:
            path.unlink()
    print(dest)


if __name__ == "__main__":
    main()

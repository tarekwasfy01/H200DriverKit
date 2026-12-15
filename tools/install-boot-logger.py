#!/usr/bin/env python3
"""Install or remove the per-user H200 log collector LaunchAgent."""
import argparse
import os
from pathlib import Path
import plistlib
import subprocess
import sys

LABEL = "com.tarekwasfy.h200.bootlogs"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("install", "remove"))
    args = parser.parse_args()
    folder = Path.home() / "Library/LaunchAgents"
    path = folder / (LABEL + ".plist")
    domain = "gui/" + str(os.getuid())
    if args.action == "remove":
        if not path.exists():
            return
        data = plistlib.loads(path.read_bytes())
        if data.get("Label") != LABEL or data.get("H200Managed") is not True:
            raise SystemExit("Existing agent is not managed by this installer")
        subprocess.run(["/bin/launchctl", "bootout", domain, str(path)], check=False)
        path.unlink()
        return
    if path.exists() or path.is_symlink():
        raise SystemExit("Agent already exists; remove it first")
    collector = Path(__file__).resolve().with_name("collect-boot-logs.py")
    folder.mkdir(parents=True, exist_ok=True)
    data = {"Label": LABEL, "H200Managed": True, "RunAtLoad": True,
            "ProgramArguments": ["/usr/bin/python3", str(collector)]}
    with path.open("xb") as f:
        plistlib.dump(data, f)
    path.chmod(0o600)
    result = subprocess.run(["/bin/launchctl", "bootstrap", domain, str(path)])
    if result.returncode:
        path.unlink()
        raise SystemExit(result.returncode)
    print("Installed per-user log collector:", path)


if __name__ == "__main__":
    main()

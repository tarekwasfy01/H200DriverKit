#!/usr/bin/env python3
"""Verify a mounted volume belongs to the selected writable H200 target."""
import os
import plistlib
import re
import subprocess
import sys


def disk_number(identifier):
    match = re.fullmatch(r"(disk[0-9]+)(?:s[0-9]+)*", str(identifier))
    return match.group(1) if match else None


def target_disks(controllers, target):
    disks = set()

    def visit(node, inherited_target=None):
        if not isinstance(node, dict):
            return
        current = node.get("H200TargetIdentifier", inherited_target)
        name = node.get("BSD Name", "")
        if current == target and re.fullmatch(r"disk[0-9]+", name):
            disks.add(name)
        for child in node.get("IORegistryEntryChildren", []):
            visit(child, current)

    for controller in controllers:
        if isinstance(controller, dict) and controller.get("H200WritableTestTarget") == target:
            visit(controller)
    return disks


def verify(info, controllers, target, mount):
    if not 1 <= target <= 127 or os.path.realpath(info.get("MountPoint", "")) != mount:
        return False
    if not info.get("WritableVolume") or info.get("Bootable") or info.get("SystemImage"):
        return False
    if info.get("APFSVolumeGroupID") or info.get("APFSSnapshot"):
        return False
    if str(info.get("Content", "")).upper() in {"EFI", "APPLE_BOOT", "APPLE_RECOVERY"}:
        return False
    stores = info.get("APFSPhysicalStores")
    if stores:
        identifiers = [store.get("APFSPhysicalStore") for store in stores if isinstance(store, dict)]
        if len(identifiers) != len(stores):
            return False
    else:
        identifiers = [info.get("ParentWholeDisk") or info.get("DeviceIdentifier")]
    physical_disks = {disk_number(identifier) for identifier in identifiers}
    return bool(physical_disks) and None not in physical_disks and physical_disks <= target_disks(controllers, target)


def main():
    if len(sys.argv) != 3:
        raise SystemExit("usage: verify-h200-volume.py TARGET MOUNT")
    target, mount = int(sys.argv[1]), os.path.realpath(sys.argv[2])
    try:
        info = plistlib.loads(subprocess.check_output(["/usr/sbin/diskutil", "info", "-plist", mount]))
        controllers = plistlib.loads(subprocess.check_output([
            "/usr/sbin/ioreg", "-a", "-r", "-c", "H200SASController", "-l"]))
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        raise SystemExit(f"Could not verify the volume: {error}") from error
    if not verify(info, controllers, target, mount):
        raise SystemExit("Volume could not be verified as a writable data volume on this H200 target.")
    print(f"Verified H200 target {target} for {mount}")


if __name__ == "__main__":
    main()

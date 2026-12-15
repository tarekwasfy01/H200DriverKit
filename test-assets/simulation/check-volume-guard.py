#!/usr/bin/env python3
import runpy
from pathlib import Path

verify = runpy.run_path(str(Path(__file__).resolve().parents[1] / "verify-h200-volume.py"))["verify"]
controllers = [{"H200WritableTestTarget": 2, "IORegistryEntryChildren": [
    {"H200TargetIdentifier": 2, "IORegistryEntryChildren": [{"BSD Name": "disk8"}]},
    {"H200TargetIdentifier": 3, "IORegistryEntryChildren": [{"BSD Name": "disk9"}]},
]}]
volume = {"MountPoint": "/Volumes/Test", "WritableVolume": True, "ParentWholeDisk": "disk8"}
assert verify(volume, controllers, 2, "/Volumes/Test")
assert not verify(dict(volume, ParentWholeDisk="disk9"), controllers, 2, "/Volumes/Test")
assert not verify(dict(volume, Bootable=True), controllers, 2, "/Volumes/Test")
assert not verify(dict(volume, APFSVolumeGroupID="system"), controllers, 2, "/Volumes/Test")
assert not verify(dict(volume, Content="EFI"), controllers, 2, "/Volumes/Test")
assert verify(dict(volume, APFSPhysicalStores=[{"APFSPhysicalStore": "disk8s1"}]),
              controllers, 2, "/Volumes/Test")
assert not verify(dict(volume, APFSPhysicalStores=[{"APFSPhysicalStore": "disk8s1"},
    {"APFSPhysicalStore": "disk9s1"}]), controllers, 2, "/Volumes/Test")
assert not verify(volume, controllers, 3, "/Volumes/Test")
print("Volume mapping and protected-volume guard checks passed")

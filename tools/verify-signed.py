#!/usr/bin/env python3
"""Verify nested signatures and compare signed entitlements with local profiles."""
import argparse
import plistlib
import runpy
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SIGNING = runpy.run_path(str(ROOT / "tools/sign-development.py"))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app", type=Path)
    parser.add_argument("--builtin", action="store_true", help="Verify the PCI built-in grant as well")
    args = parser.parse_args()
    app = args.app.resolve()
    driver = app / "Contents/Library/SystemExtensions/com.tarekwasfy.h200.driver.dext"
    subprocess.run(["/usr/bin/codesign", "--verify", "--deep", "--strict", str(app)], check=True)
    for bundle, profile, template, identifier in [
        (app, app / "Contents/embedded.provisionprofile", "Host.entitlements", SIGNING["HOST_ID"]),
        (driver, driver / "embedded.provisionprofile", "H200Driver.Development.entitlements", SIGNING["DRIVER_ID"]),
    ]:
        _, required = SIGNING["prepare"](profile, ROOT / "driverkit" / template, identifier,
                                       args.builtin and identifier == SIGNING["DRIVER_ID"])
        result = subprocess.run(["/usr/bin/codesign", "-d", "--entitlements", ":-", str(bundle)],
                                capture_output=True, check=True)
        signed = plistlib.loads(result.stdout)
        if any(signed.get(key) != value for key, value in required.items()):
            raise ValueError("Signed entitlements differ from the provisioning profile")
        SIGNING["verify_certificate"](bundle, profile)
    info = plistlib.loads((driver / "Info.plist").read_bytes())
    if not info.get("OSBundleUsageDescription"):
        raise ValueError("Missing driver usage description")
    print("Nested signatures, profile entitlements and driver metadata verified")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        raise SystemExit("Verification failed: " + type(error).__name__)

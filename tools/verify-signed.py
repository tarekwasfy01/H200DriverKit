#!/usr/bin/env python3
"""Verify nested signatures and compare signed entitlements with local profiles."""
import argparse
import plistlib
import runpy
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SIGNING = runpy.run_path(str(ROOT / "tools/sign-development.py"))
CODE_SIGNATURE = runpy.run_path(str(ROOT / "tools/code_signature.py"))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app", type=Path)
    parser.add_argument("--builtin", action="store_true", help="Verify the PCI built-in grant as well")
    args = parser.parse_args()
    app = args.app.resolve()
    driver = app / "Contents/Library/SystemExtensions/com.tarekwasfy.h200.driver.dext"
    for bundle, profile, template, identifier in [
        (app, app / "Contents/embedded.provisionprofile", "Host.entitlements", SIGNING["HOST_ID"]),
        (driver, driver / "embedded.provisionprofile", "H200Driver.Development.entitlements", SIGNING["DRIVER_ID"]),
    ]:
        _, required = SIGNING["prepare"](profile, ROOT / "driverkit" / template, identifier,
                                       args.builtin and identifier == SIGNING["DRIVER_ID"])
        executable = bundle / "Contents/MacOS/H200Host" if bundle == app else bundle / "com.tarekwasfy.h200.driver"
        signed = CODE_SIGNATURE["verify_signature_and_certificate"](executable, profile)
        if signed != required:
            raise ValueError("Signed entitlements differ from the provisioning profile")
    info = plistlib.loads((driver / "Info.plist").read_bytes())
    if not info.get("OSBundleUsageDescription"):
        raise ValueError("Missing driver usage description")
    print("CMS signatures, profile certificates, XML/DER entitlements and driver metadata verified")
    print("macOS system trust evaluation is separate; run codesign --verify to check it")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        raise SystemExit("Verification failed: " + type(error).__name__)

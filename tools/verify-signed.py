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


def controller_personality(driver_info):
    personalities = driver_info.get("IOKitPersonalities")
    if not isinstance(personalities, dict) or len(personalities) != 1:
        raise ValueError("Expected exactly one controller personality")
    personality = next(iter(personalities.values()))
    if not isinstance(personality, dict):
        raise ValueError("Controller personality is not a dictionary")
    if personality.get("CFBundleIdentifier") != SIGNING["DRIVER_ID"]:
        raise ValueError("Controller personality bundle identifier does not match the DEXT")
    if personality.get("IOUserServerName") != SIGNING["DRIVER_ID"]:
        raise ValueError("Controller personality user-server name does not match the DEXT")
    return personality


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
    host_info = plistlib.loads((app / "Contents/Info.plist").read_bytes())
    driver_info = plistlib.loads((driver / "Info.plist").read_bytes())
    if host_info.get("CFBundlePackageType") != "APPL":
        raise ValueError("Host bundle package type must be APPL")
    if host_info.get("CFBundleIdentifier") != SIGNING["HOST_ID"]:
        raise ValueError("Host bundle identifier does not match the signed host")
    icon_name = host_info.get("CFBundleIconFile")
    if not icon_name or not (app / "Contents/Resources" / icon_name).is_file():
        raise ValueError("Host app icon is missing from Contents/Resources")
    icon = (app / "Contents/Resources" / icon_name).read_bytes()
    if len(icon) < 8 or icon[:4] != b"icns" or int.from_bytes(icon[4:8], "big") != len(icon):
        raise ValueError("Host app icon is not a valid ICNS container")
    if driver_info.get("CFBundlePackageType") != "DEXT":
        raise ValueError("DriverKit bundle package type must be DEXT")
    if driver_info.get("CFBundleIdentifier") != SIGNING["DRIVER_ID"]:
        raise ValueError("Driver bundle identifier does not match the signed DEXT")
    executable = driver_info.get("CFBundleExecutable")
    if not executable or not (driver / executable).is_file():
        raise ValueError("Driver executable is missing from the flat DEXT bundle")
    if driver.name != SIGNING["DRIVER_ID"] + ".dext":
        raise ValueError("Driver bundle is not embedded under the expected DEXT name")
    controller_personality(driver_info)
    if host_info.get("CFBundleVersion") != driver_info.get("CFBundleVersion"):
        raise ValueError("Host and DEXT build numbers differ")
    if not driver_info.get("OSBundleUsageDescription"):
        raise ValueError("Missing driver usage description")
    driver_icon_name = driver_info.get("CFBundleIconFile")
    if not driver_icon_name or not (driver / driver_icon_name).is_file():
        raise ValueError("Driver extension icon is missing from the flat DEXT bundle")
    driver_icon = (driver / driver_icon_name).read_bytes()
    if (len(driver_icon) < 8 or driver_icon[:4] != b"icns"
            or int.from_bytes(driver_icon[4:8], "big") != len(driver_icon)):
        raise ValueError("Driver extension icon is not a valid ICNS container")
    print("CMS signatures, profile certificates, XML/DER entitlements and driver metadata verified")
    print("macOS system trust evaluation is separate; run codesign --verify to check it")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        raise SystemExit("Verification failed: " + type(error).__name__ + ": " + str(error))

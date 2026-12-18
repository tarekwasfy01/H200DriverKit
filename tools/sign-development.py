#!/usr/bin/env python3
"""Sign a built development bundle using explicitly supplied local profiles."""
import argparse
import fnmatch
import os
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import tempfile
import runpy

ROOT = Path(__file__).resolve().parents[1]
DRIVER_ID = "com.tarekwasfy.h200.driver"
HOST_ID = "com.tarekwasfy.h200"
PCI_ENTITLEMENT = "com.apple.developer.driverkit.transport.pci"
BUILTIN_ENTITLEMENT = "com.apple.developer.driverkit.builtin"
CODE_SIGNATURE = runpy.run_path(str(ROOT / "tools/code_signature.py"))


def run(*args, capture=False):
    return subprocess.run(args, check=True, stdout=subprocess.PIPE if capture else None,
                          stderr=subprocess.PIPE if capture else None).stdout


def permitted(required, granted):
    if isinstance(required, dict):
        return isinstance(granted, dict) and all(
            k in granted and permitted(v, granted[k]) for k, v in required.items())
    if isinstance(required, list):
        return isinstance(granted, list) and all(
            any(permitted(item, candidate) for candidate in granted) for item in required)
    if isinstance(required, str) and isinstance(granted, str):
        return fnmatch.fnmatchcase(required, granted)
    return type(required) is type(granted) and required == granted


def pci_match_is_subset(required, granted):
    # DriverKit development profiles may grant a masked PCI match. A signed
    # match may only constrain additional bits of that grant.
    pattern = r"0x([0-9a-fA-F]{8})(?:&0x([0-9a-fA-F]{8}))?"
    def decode_one(value):
        match = re.fullmatch(pattern, value) if isinstance(value, str) else None
        return (int(match[1], 16), int(match[2], 16) if match[2] else 0xffffffff) if match else None
    required_matches = required.split() if isinstance(required, str) else []
    granted_matches = granted.split() if isinstance(granted, str) else []
    if not required_matches or not granted_matches:
        return False
    for required_match in required_matches:
        r = decode_one(required_match)
        if not r:
            return False
        permitted_by_grant = False
        for granted_match in granted_matches:
            g = decode_one(granted_match)
            if g and (r[1] & g[1]) == g[1] and (r[0] & g[1]) == (g[0] & g[1]):
                permitted_by_grant = True
                break
        if not permitted_by_grant:
            return False
    return True


def entitlement_permitted(key, required, granted):
    if key == PCI_ENTITLEMENT:
        return isinstance(required, list) and isinstance(granted, list) and all(
            (item == BUILTIN_ENTITLEMENT and item in granted) if isinstance(item, str) else
            isinstance(item, dict) and any(
                isinstance(grant, dict) and set(item) == set(grant) == {"IOPCIPrimaryMatch"}
                and pci_match_is_subset(item["IOPCIPrimaryMatch"], grant["IOPCIPrimaryMatch"])
                for grant in granted) for item in required)
    return permitted(required, granted)


def profile_payload(profile_path):
    # Decode the signed payload locally. macOS validates Apple trust at activation.
    return plistlib.loads(run("/usr/bin/openssl", "smime", "-verify", "-noverify",
                              "-inform", "DER", "-in", str(profile_path), capture=True))


def prepare(profile_path, template_path, bundle_id, include_builtin=False):
    profile = profile_payload(profile_path)
    import datetime
    expiry = profile.get("ExpirationDate")
    if not expiry or expiry.replace(tzinfo=datetime.timezone.utc) <= datetime.datetime.now(datetime.timezone.utc):
        raise ValueError("Provisioning profile expired or missing expiration")
    teams = profile.get("TeamIdentifier", [])
    if len(teams) != 1:
        raise ValueError("Expected one team in each profile")
    team = teams[0]
    grants = profile.get("Entitlements", {})
    app_key = next((k for k in ("com.apple.application-identifier", "application-identifier")
                    if k in grants), None)
    if not app_key or not permitted(team + "." + bundle_id, grants[app_key]):
        raise ValueError("Profile does not authorize the requested bundle ID")
    entitlements = plistlib.loads(template_path.read_bytes())
    if include_builtin:
        if BUILTIN_ENTITLEMENT not in grants.get(PCI_ENTITLEMENT, []):
            raise ValueError("Profile does not grant the PCI built-in entitlement")
        entitlements[PCI_ENTITLEMENT].append(BUILTIN_ENTITLEMENT)
    for key, value in entitlements.items():
        if key not in grants or not entitlement_permitted(key, value, grants[key]):
            raise ValueError("Profile does not authorize a required entitlement: " + key)
    entitlements[app_key] = team + "." + bundle_id
    if "com.apple.developer.team-identifier" in grants:
        if grants["com.apple.developer.team-identifier"] != team:
            raise ValueError("Inconsistent team identifier")
        entitlements["com.apple.developer.team-identifier"] = team
    if grants.get("get-task-allow") is True:
        entitlements["get-task-allow"] = True
    return team, entitlements


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--identity", required=True, help="Local codesign identity name or SHA-1")
    parser.add_argument("--host-identity", help="Host-app identity; defaults to --identity")
    parser.add_argument("--keychain", type=Path, help="Optional local signing keychain")
    parser.add_argument("--builtin", action="store_true", help="Use the PCI built-in grant if present in the profile")
    parser.add_argument("--driver-profile", required=True, type=Path)
    parser.add_argument("--host-profile", required=True, type=Path)
    parser.add_argument("--app", type=Path, default=ROOT / "build/driverkit/H200Host.app")
    parser.add_argument("--output", type=Path, default=ROOT / "build/signed/H200Host.app")
    args = parser.parse_args()
    if args.output.exists() or args.output.is_symlink():
        parser.error("Output already exists; choose a fresh output path")
    if not (args.app / "Contents/MacOS/H200Host").is_file():
        parser.error("Build the host app first")
    dt, de = prepare(args.driver_profile, ROOT / "driverkit/H200Driver.Development.entitlements", DRIVER_ID, args.builtin)
    ht, he = prepare(args.host_profile, ROOT / "driverkit/Host.entitlements", HOST_ID)
    if dt != ht:
        parser.error("Host and driver profiles must belong to the same team")
    keychain = [str(args.keychain)] if args.keychain else []
    identities = run("/usr/bin/security", "find-identity", "-v", "-p", "codesigning", *keychain, capture=True)
    if b"0 valid identities found" in identities:
        parser.error("No valid local code-signing identity is available")
    host_identity = args.host_identity or args.identity
    for identity in {args.identity, host_identity}:
        if identity.encode() not in identities:
            parser.error("A requested local code-signing identity is unavailable")
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.output.parent) as temp:
        staging = Path(temp) / "H200Host.app"
        shutil.copytree(args.app, staging)
        driver = staging / "Contents/Library/SystemExtensions" / (DRIVER_ID + ".dext")
        if not driver.is_dir():
            raise ValueError("Driver extension missing")
        shutil.copyfile(args.driver_profile, driver / "embedded.provisionprofile")
        shutil.copyfile(args.host_profile, staging / "Contents/embedded.provisionprofile")
        for name, bundle, ent, profile in (("driver", driver, de, args.driver_profile),
                                           ("host", staging, he, args.host_profile)):
            path = Path(temp) / (name + ".plist")
            # Supply the documented XML property-list form explicitly instead
            # of relying on codesign to coerce another plist representation.
            path.write_bytes(plistlib.dumps(ent, fmt=plistlib.FMT_XML, sort_keys=True))
            keychain_args = ["--keychain", str(args.keychain)] if args.keychain else []
            identity = args.identity if name == "driver" else host_identity
            run("/usr/bin/codesign", "--force", "--sign", identity, "--timestamp=none",
                *keychain_args, "--options", "runtime", "--generate-entitlement-der",
                "--entitlements", str(path), str(bundle))
            signed_entitlements = CODE_SIGNATURE["verify_signature_and_certificate"](
                bundle / "Contents/MacOS/H200Host" if name == "host" else
                bundle / "com.tarekwasfy.h200.driver", profile)
            if signed_entitlements != ent:
                raise ValueError("Embedded entitlements differ from the profile-authorized values")
        os.rename(staging, args.output)
    print("Signed development app:", args.output)
    print("No extension was installed or activated.")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        print("Signing failed:", type(error).__name__, str(error))
        raise SystemExit(1)

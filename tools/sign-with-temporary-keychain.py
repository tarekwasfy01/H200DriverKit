#!/usr/bin/env python3
"""Sign with a local certificate/key in a temporary keychain."""
import argparse
import hashlib
import os
from pathlib import Path
import secrets
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SECURITY = "/usr/bin/security"
OPENSSL = "/usr/bin/openssl"


def run(arguments, **kwargs):
    result = subprocess.run(arguments, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            stdin=subprocess.DEVNULL, **kwargs)
    if result.returncode:
        # Never include arguments, key material, passwords or tool output.
        raise RuntimeError("Local signing tool failed: " + Path(arguments[0]).name)
    return result.stdout


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("key", "certificate", "driver-profile", "host-profile", "output"):
        parser.add_argument("--" + name, required=True, type=Path)
    parser.add_argument("--intermediate-certificate", type=Path,
                        help="Optional public Apple certificate authority intermediate")
    parser.add_argument("--app", type=Path, default=ROOT / "build/driverkit/H200Host.app")
    parser.add_argument("--builtin", action="store_true", help="Require the PCI built-in profile grant")
    args = parser.parse_args()
    if args.output.exists() or args.output.is_symlink():
        parser.error("Choose a fresh output path")
    original = shlex.split(run([SECURITY, "list-keychains", "-d", "user"]).decode())
    password = secrets.token_urlsafe(32)
    with tempfile.TemporaryDirectory(prefix="h200-sign-") as directory:
        temp = Path(directory)
        keychain = temp / "signing.keychain-db"
        pem, p12 = temp / "certificate.pem", temp / "identity.p12"
        try:
            try:
                der = run([OPENSSL, "x509", "-inform", "DER", "-in", str(args.certificate),
                           "-outform", "DER"])
            except RuntimeError:
                der = run([OPENSSL, "x509", "-in", str(args.certificate), "-outform", "DER"])
            # Use a temporary public DER certificate as input to OpenSSL.
            der_path = temp / "certificate.der"
            der_path.write_bytes(der)
            pem.write_bytes(run([OPENSSL, "x509", "-inform", "DER", "-in", str(der_path), "-outform", "PEM"]))
            env = dict(os.environ, H200_TEMP_P12_PASSWORD=password)
            run([OPENSSL, "pkcs12", "-export", "-inkey", str(args.key), "-passin", "pass:",
                 "-in", str(pem), "-out", str(p12), "-passout", "env:H200_TEMP_P12_PASSWORD"], env=env)
            p12.chmod(0o600)
            run([SECURITY, "create-keychain", "-p", password, str(keychain)])
            run([SECURITY, "list-keychains", "-d", "user", "-s", str(keychain), *original])
            run([SECURITY, "unlock-keychain", "-p", password, str(keychain)])
            run([SECURITY, "import", str(p12), "-k", str(keychain), "-P", password, "-T", "/usr/bin/codesign"])
            if args.intermediate_certificate:
                run([SECURITY, "import", str(args.intermediate_certificate), "-k", str(keychain),
                     "-T", "/usr/bin/codesign"])
            run([SECURITY, "set-key-partition-list", "-S", "apple-tool:,apple:,codesign:",
                 "-s", "-k", password, str(keychain)])
            identity = hashlib.sha1(der).hexdigest()
            run(["/usr/bin/python3", "-B", str(ROOT / "tools/sign-development.py"),
                 "--identity", identity, "--keychain", str(keychain),
                 "--driver-profile", str(args.driver_profile), "--host-profile", str(args.host_profile),
                 "--app", str(args.app), "--output", str(args.output),
                 *(["--builtin"] if args.builtin else [])])
        finally:
            if keychain.exists():
                subprocess.run([SECURITY, "delete-keychain", str(keychain)], capture_output=True)
            run([SECURITY, "list-keychains", "-d", "user", "-s", *original])
    print("Signed development bundle:", args.output)


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError) as error:
        raise SystemExit(str(error))

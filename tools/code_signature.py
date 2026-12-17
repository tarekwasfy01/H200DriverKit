"""Read and cryptographically validate macOS code-signature entitlements."""
from pathlib import Path
import plistlib
import re
import subprocess
import tempfile

LC_CODE_SIGNATURE = 0x1D
CSMAGIC_EMBEDDED_SIGNATURE = 0xFADE0CC0
CSMAGIC_CODEDIRECTORY = 0xFADE0C02
CSMAGIC_ENTITLEMENTS = 0xFADE7171
CSMAGIC_DER_ENTITLEMENTS = 0xFADE7172
CSSLOT_CODEDIRECTORY = 0
CSSLOT_ENTITLEMENTS = 5
CSSLOT_DER_ENTITLEMENTS = 7
CSSLOT_SIGNATURE = 0x10000


def signature_slots(binary_path):
    data = Path(binary_path).read_bytes()
    if len(data) < 32 or data[:4] != b"\xcf\xfa\xed\xfe":
        raise ValueError("Expected a little-endian 64-bit Mach-O executable")
    ncmds = int.from_bytes(data[16:20], "little")
    offset = 32
    signature_offset = signature_size = None
    for _ in range(ncmds):
        if offset + 8 > len(data):
            raise ValueError("Truncated Mach-O load commands")
        command = int.from_bytes(data[offset:offset + 4], "little")
        command_size = int.from_bytes(data[offset + 4:offset + 8], "little")
        if command_size < 8 or offset + command_size > len(data):
            raise ValueError("Invalid Mach-O load command")
        if command == LC_CODE_SIGNATURE:
            signature_offset = int.from_bytes(data[offset + 8:offset + 12], "little")
            signature_size = int.from_bytes(data[offset + 12:offset + 16], "little")
            break
        offset += command_size
    if signature_offset is None or signature_offset + signature_size > len(data):
        raise ValueError("Mach-O code signature is missing or out of bounds")

    superblob = data[signature_offset:signature_offset + signature_size]
    if len(superblob) < 12:
        raise ValueError("Truncated code-signature superblob")
    magic = int.from_bytes(superblob[0:4], "big")
    length = int.from_bytes(superblob[4:8], "big")
    count = int.from_bytes(superblob[8:12], "big")
    if magic != CSMAGIC_EMBEDDED_SIGNATURE or length > len(superblob) or 12 + count * 8 > length:
        raise ValueError("Invalid code-signature superblob")
    slots = {}
    for index in range(count):
        slot = int.from_bytes(superblob[12 + index * 8:16 + index * 8], "big")
        relative = int.from_bytes(superblob[16 + index * 8:20 + index * 8], "big")
        if relative + 8 > length:
            raise ValueError("Code-signature slot is out of bounds")
        blob_magic = int.from_bytes(superblob[relative:relative + 4], "big")
        blob_length = int.from_bytes(superblob[relative + 4:relative + 8], "big")
        if blob_length < 8 or relative + blob_length > length:
            raise ValueError("Invalid code-signature slot length")
        slots[slot] = (blob_magic, superblob[relative:relative + blob_length])
    if slots.get(CSSLOT_CODEDIRECTORY, (None,))[0] != CSMAGIC_CODEDIRECTORY:
        raise ValueError("CodeDirectory is missing")
    if slots.get(CSSLOT_ENTITLEMENTS, (None,))[0] != CSMAGIC_ENTITLEMENTS:
        raise ValueError("XML entitlements slot is missing")
    if slots.get(CSSLOT_DER_ENTITLEMENTS, (None,))[0] != CSMAGIC_DER_ENTITLEMENTS:
        raise ValueError("DER entitlements slot is missing")
    if slots.get(CSSLOT_SIGNATURE, (None,))[0] != 0xFADE0B01:
        raise ValueError("CMS signature slot is missing")
    return slots


def signed_entitlements(binary_path):
    slots = signature_slots(binary_path)
    blob = slots[CSSLOT_ENTITLEMENTS][1]
    return plistlib.loads(blob[8:])


def verify_signature_and_certificate(binary_path, profile_path):
    """Verify CMS cryptography and that its signing certificate is profile-listed.

    This deliberately does not claim that the system trust store accepts the
    Apple certificate chain. That is a separate macOS policy check.
    """
    slots = signature_slots(binary_path)
    with tempfile.TemporaryDirectory(prefix="h200-signature-check-") as tmp:
        tmp = Path(tmp)
        cd_path, cms_path = tmp / "codedirectory", tmp / "signature.cms"
        cd_blob = slots[CSSLOT_CODEDIRECTORY][1]
        cms_blob = slots[CSSLOT_SIGNATURE][1][8:]
        cd_path.write_bytes(cd_blob)
        cms_path.write_bytes(cms_blob)
        subprocess.run([
            "/usr/bin/openssl", "cms", "-verify", "-inform", "DER",
            "-in", str(cms_path), "-content", str(cd_path), "-binary",
            "-noverify", "-out", "/dev/null",
        ], check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)

        payload = subprocess.run([
            "/usr/bin/openssl", "smime", "-verify", "-noverify", "-inform", "DER",
            "-in", str(profile_path),
        ], check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE).stdout
        allowed = plistlib.loads(payload).get("DeveloperCertificates", [])
        pem = subprocess.run([
            "/usr/bin/openssl", "pkcs7", "-inform", "DER", "-in", str(cms_path),
            "-print_certs",
        ], check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE).stdout
        matches = re.findall(rb"-----BEGIN CERTIFICATE-----.*?-----END CERTIFICATE-----", pem, re.S)
        embedded = []
        for index, cert_pem in enumerate(matches):
            pem_path, der_path = tmp / f"cert-{index}.pem", tmp / f"cert-{index}.der"
            pem_path.write_bytes(cert_pem + b"\n")
            subprocess.run([
                "/usr/bin/openssl", "x509", "-in", str(pem_path), "-outform", "DER",
                "-out", str(der_path),
            ], check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            embedded.append(der_path.read_bytes())
        if not any(cert in allowed for cert in embedded):
            raise ValueError("CMS signing certificate is not listed in the provisioning profile")
    return signed_entitlements(binary_path)

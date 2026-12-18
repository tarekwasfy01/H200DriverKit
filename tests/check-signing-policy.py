#!/usr/bin/env python3
"""Check PCI profile narrowing without accessing any signing material."""
import runpy
import plistlib
from pathlib import Path

root = Path(__file__).resolve().parents[1]
policy = runpy.run_path(str(root / 'tools/sign-development.py'))
verifier = runpy.run_path(str(root / 'tools/verify-signed.py'))
subset = policy['pci_match_is_subset']
assert subset('0x00721000', '0xFFFFFFFF&0x00000000')
assert subset('0x00701000 0x00721000 0x00741000', '0xFFFFFFFF&0x00000000')
assert subset('0x00721000', '0x00001000&0x0000FFFF')
assert not subset('0x00721000 0x00971000', '0x00721000&0xFFFF0000')
assert not subset('0x00721001', '0x00001000&0x0000FFFF')
assert not subset('0x00001000&0x0000FFFF', '0x00721000')
assert not subset('*', '0xFFFFFFFF&0x00000000')
allowed = policy['entitlement_permitted']
pci = policy['PCI_ENTITLEMENT']
builtin = policy['BUILTIN_ENTITLEMENT']
grant = [{'IOPCIPrimaryMatch': '0xFFFFFFFF&0x00000000'}]
assert not allowed(pci, [builtin], grant)
assert allowed(pci, [{'IOPCIPrimaryMatch': '0x00721000'}, builtin], grant + [builtin])
assert not allowed(pci, ['unrecognized'], ['unrecognized'])

expected = {
    '0x00701000', '0x00721000', '0x00741000', '0x00761000', '0x00771000',
    '0x00641000', '0x00651000', '0x00801000', '0x00811000', '0x00821000',
    '0x00831000', '0x00841000', '0x00851000', '0x00861000', '0x00871000',
    '0x006E1000'
}
info = plistlib.loads((root / 'driverkit/H200Driver/Info.plist').read_bytes())
personality = next(iter(info['IOKitPersonalities'].values()))
info_matches = set(personality['IOPCIPrimaryMatch'].split())
driver_entitlements = plistlib.loads((root / 'driverkit/H200Driver.Development.entitlements').read_bytes())
signed_matches = set(driver_entitlements[pci][0]['IOPCIPrimaryMatch'].split())
assert info_matches == expected
assert signed_matches == expected
assert all(subset(item, grant[0]['IOPCIPrimaryMatch']) for item in expected)
personality = {
    'CFBundleIdentifier': policy['DRIVER_ID'],
    'IOUserServerName': policy['DRIVER_ID'],
}
assert verifier['controller_personality']({
    'IOKitPersonalities': {'Fusion-MPT MPI2 SAS Controllers': personality}
}) == personality
for invalid in ({}, {'IOKitPersonalities': {}},
                {'IOKitPersonalities': {'one': personality, 'two': personality}},
                {'IOKitPersonalities': {'renamed': {'IOUserServerName': policy['DRIVER_ID']}}}):
    try:
        verifier['controller_personality'](invalid)
    except ValueError:
        pass
    else:
        raise AssertionError('Malformed controller personality was accepted')
print('PCI signing policy checks passed')

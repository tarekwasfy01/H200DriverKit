#!/usr/bin/env python3
"""Check PCI profile narrowing without accessing any signing material."""
import runpy
from pathlib import Path

root = Path(__file__).resolve().parents[1]
policy = runpy.run_path(str(root / 'tools/sign-development.py'))
subset = policy['pci_match_is_subset']
assert subset('0x00721000', '0xFFFFFFFF&0x00000000')
assert subset('0x00721000', '0x00001000&0x0000FFFF')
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
print('PCI signing policy checks passed')

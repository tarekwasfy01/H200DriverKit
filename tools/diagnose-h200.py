#!/usr/bin/env python3
"""Read-only H200 diagnostics. Omits serial numbers and raw system logs."""
import json
import plistlib
import subprocess


def command(args):
    return subprocess.run(args, capture_output=True, check=True, timeout=60).stdout


def controllers(node):
    if not isinstance(node, dict):
        return []
    found = []
    if (node.get('vendor-id') == bytes.fromhex('00100000') and
            node.get('device-id') == bytes.fromhex('72000000') and
            node.get('subsystem-id') == bytes.fromhex('1c1f0000') and
            node.get('subsystem-vendor-id') == bytes.fromhex('28100000')):
        found.append({'pci': '1000:0072', 'subsystem': '1028:1f1c',
                      'built_in_property_present': 'built-in' in node,
                      'built_in_value_hex': node['built-in'].hex() if isinstance(node.get('built-in'), bytes) else None,
                      'direct_children': len(node.get('IORegistryEntryChildren', []))})
    for child in node.get('IORegistryEntryChildren', []):
        found.extend(controllers(child))
    return found


def main():
    registry = plistlib.loads(command(['/usr/sbin/ioreg', '-a', '-p', 'IOService', '-l', '-w0']))
    extensions = command(['/usr/bin/systemextensionsctl', 'list']).decode(errors='replace')
    entries = [line.strip() for line in extensions.splitlines() if 'com.tarekwasfy.h200.driver ' in line or
               'com.tarekwasfy.h200.driver\t' in line]
    logs = command(['/usr/bin/log', 'show', '--last', '10m', '--style', 'compact', '--predicate',
                    'eventMessage CONTAINS[c] "H200Driver" AND eventMessage CONTAINS[c] "provider entitlements check failed"'])
    print(json.dumps({'controllers': controllers(registry), 'extension_status': entries,
                      'recent_provider_entitlement_failures': logs.count(b'provider entitlements check failed')}, indent=2))


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        raise SystemExit('Diagnostic failed: ' + type(error).__name__)

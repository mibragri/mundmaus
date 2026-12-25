#!/usr/bin/env python3
"""Check ota/settings.json before it is signed and published.

The firmware clamps every value into its range, so a typing error reaches the devices as the
limit of the range: 60.000 is valid JSON, but means 60 and ends at 10000. Keys and ranges are
read from firmware/arduino/src/config.cpp.

Usage: check_remote_settings.py [settings.json]
"""
import json
import re
import sys
from pathlib import Path

PROJECT = Path(__file__).resolve().parent.parent
CONFIG_CPP = PROJECT / 'firmware/arduino/src/config.cpp'


def ranges(source: str) -> dict:
    """Map each configurable key to its (min, max)."""
    names = re.search(r'CONFIGURABLE_KEYS\[NUM_CONFIGURABLE\] = \{(.*?)\};', source, re.S)
    limits = re.search(r'RANGES\[NUM_CONFIGURABLE\] = \{(.*?)\};', source, re.S)
    keys = re.findall(r'"(\w+)"', names.group(1)) if names else []
    pairs = re.findall(r'\{\s*(\d+),\s*(\d+)\s*\}', limits.group(1)) if limits else []
    if not keys or len(keys) != len(pairs):
        raise SystemExit(f'ERROR: cannot read keys and ranges from {CONFIG_CPP}')
    return {key: (int(low), int(high)) for key, (low, high) in zip(keys, pairs)}


def problems(settings, allowed: dict) -> list:
    if not isinstance(settings, dict):
        return ['not a JSON object']
    found = []
    for key, value in settings.items():
        if key not in allowed:
            found.append(f'{key}: unknown key, the firmware ignores it')
        elif type(value) is not int:  # bool is an int subclass
            found.append(f'{key}: {value!r} is not a whole number')
        elif not allowed[key][0] <= value <= allowed[key][1]:
            found.append(f'{key}: {value} is outside {allowed[key][0]} to {allowed[key][1]}')
    return found


def main(argv: list) -> None:
    path = Path(argv[1]) if len(argv) > 1 else PROJECT / 'ota/settings.json'
    try:
        settings = json.loads(path.read_text())
    except (OSError, ValueError) as exc:
        raise SystemExit(f'ERROR: {path}: {exc}')
    if found := problems(settings, ranges(CONFIG_CPP.read_text())):
        raise SystemExit(f'ERROR: {path}\n  ' + '\n  '.join(found))
    print(f'  {path.name}: {len(settings)} values, all within their ranges')


if __name__ == '__main__':
    main(sys.argv)

#!/usr/bin/env python3
"""Generate/update manifest.json by detecting file changes via SHA256."""

import argparse
import gzip
import hashlib
import json
import os
import re
import zlib
from pathlib import Path

# FIRMWARE_EXCLUDES used to live here, listing boot.py and friends as "never
# OTA-update". It was dead code — nothing read it — and the test that guarded it
# could not fail, because scan_files() builds every name as 'www/<x>.html.gz' so
# no excluded name could ever appear. What actually restricts the manifest is
# the glob below: games/*.html only.
GAME_DIR = 'games'  # Source dir in repo (mapped to www/ on ESP32)
FIRMWARE_NAME = 'firmware.bin'
PLATFORMIO_INI = Path('firmware/arduino/platformio.ini')
# The archives deploy-ota.sh uploads for www/<name>.gz (check-games.sh keeps them in step with games/).
SHIPPED_WWW = Path('firmware/arduino/data/www')


def shipped_path(project_dir, name):
    """The local file deploy-ota.sh uploads under this manifest name."""
    project_dir = Path(project_dir)
    if name.startswith('www/'):
        return project_dir / SHIPPED_WWW / name[len('www/'):]
    return project_dir / name


def _archive_problem(project_dir, archive):
    """Compare the deployed gzip payload with the source that determines its version."""
    source = Path(GAME_DIR) / archive.stem
    shipped = SHIPPED_WWW / archive.name
    if not (project_dir / source).is_file():
        return f"{shipped}: source {source} is missing"
    regenerate = f"regenerate with gzip -9 -n -c {source} > {shipped}"
    if not archive.is_file():
        return f"{shipped} is missing — {regenerate}"
    try:
        with gzip.open(archive, 'rb') as payload:
            if payload.read() == (project_dir / source).read_bytes():
                return ''
        reason = f"does not match {source}"
    except (OSError, EOFError, zlib.error) as exc:
        reason = f"cannot verify against {source} ({exc})"
    return f"{shipped} {reason} — {regenerate}"


def _with_shipped(entry, path):
    """Adds file_sha256 and file_size: the bytes the device must receive under this name.

    Firmware from 4.2.18 on installs a file only when its download has exactly this size and hash.
    The manifest is signed, so this binds every file to the key; 'sha256' of a game is the hash of
    its .html source and only decides the version bump.
    """
    entry['file_sha256'] = compute_hash(path)
    entry['file_size'] = path.stat().st_size
    return entry


def compute_hash(filepath):
    """SHA256 of file content."""
    h = hashlib.sha256()
    with open(filepath, 'rb') as f:
        while chunk := f.read(8192):
            h.update(chunk)
    return h.hexdigest()


def scan_files(project_dir):
    """Find game .html files for manifest.

    Manifest keys use .html.gz suffix (matching what the ESP32 stores
    on LittleFS and what deploy-ota.sh uploads). The hash is computed
    from the source .html file to detect content changes.

    MicroPython .py files are NOT included — the active firmware is
    Arduino C++ which does not use them.
    """
    project_dir = Path(project_dir)
    files = []

    # Game files (games/*.html → www/*.html.gz on ESP32)
    games_dir = project_dir / GAME_DIR
    if games_dir.exists():
        for p in games_dir.glob('*.html'):
            files.append({
                'name': f'www/{p.name}.gz',
                'path': p,
                'firmware': False,
            })
        # Shared JS assets (games/*.js → www/*.js.gz on ESP32), e.g. conn-guard.js.
        # Same delivery path as the games so OTA ships them to deployed devices.
        for p in games_dir.glob('*.js'):
            files.append({
                'name': f'www/{p.name}.gz',
                'path': p,
                'firmware': False,
            })

    return files


def read_firmware_version(project_dir):
    """Read MUNDMAUS_FW_VERSION from firmware/arduino/platformio.ini."""
    ini_path = Path(project_dir) / PLATFORMIO_INI
    if not ini_path.exists():
        return None

    text = ini_path.read_text(encoding='utf-8')
    match = re.search(r'-DMUNDMAUS_FW_VERSION=(\d+)', text)
    if not match:
        return None
    return int(match.group(1))


def update_manifest(project_dir, manifest_path=None):
    """Scan files, compare hashes, bump versions, write manifest.

    The previous hash of every file is kept IN the manifest, not in a side file.
    It used to live in .manifest-state.json, which is gitignored: the first run
    in any fresh clone or agent worktree therefore saw no prior hashes and bumped
    every game version despite byte-identical content, pushing seven "updates"
    that made each device rewrite its whole LittleFS game set. Versions were also
    not reproducible — two machines produced different manifests from the same
    source. Keeping the hash in the committed manifest makes the file
    self-contained, and the firmware ignores unknown keys (updater.cpp reads
    "version", "firmware", "file_sha256" and "file_size").
    """
    project_dir = Path(project_dir)
    if manifest_path is None:
        manifest_path = project_dir / 'manifest.json'
    manifest_path = Path(manifest_path)

    # Load existing manifest (current versions AND the hashes they belong to)
    old_manifest = {'manifest_version': 1, 'files': {}}
    if manifest_path.exists():
        old_manifest = json.loads(manifest_path.read_text())
    old_files = old_manifest.get('files', {})

    new_files = {}

    for f in scan_files(project_dir):
        name = f['name']
        h = compute_hash(f['path'])

        old_entry = old_files.get(name, {})
        old_hash = old_entry.get('sha256')
        old_ver = old_entry.get('version', 0)

        if old_ver == 0:
            version = 1                      # new file
        elif old_hash is None or old_hash != h:
            version = old_ver + 1            # content changed (or first hashed run)
        else:
            version = old_ver                # unchanged

        shipped = shipped_path(project_dir, name)
        if problem := _archive_problem(project_dir, shipped):
            raise SystemExit(f"ERROR: {problem}")
        entry = _with_shipped({'version': version, 'sha256': h}, shipped)
        if f['firmware']:
            entry['firmware'] = True
        new_files[name] = entry

    firmware_path = project_dir / FIRMWARE_NAME
    old_fw = old_files.get(FIRMWARE_NAME)
    fw_version = read_firmware_version(project_dir)
    if firmware_path.exists() or old_fw:
        # Fall back to the previous number only if there IS one. The old ternary
        # dereferenced old_fw unconditionally and raised AttributeError when a
        # firmware.bin existed with no prior entry and an unreadable version.
        if fw_version is None:
            fw_version = (old_fw or {}).get('version')
        if fw_version is None:
            raise SystemExit(
                f"ERROR: cannot determine firmware version — {PLATFORMIO_INI} is "
                f"missing or has no -DMUNDMAUS_FW_VERSION, and {FIRMWARE_NAME} has "
                f"no previous manifest entry to fall back to.")
        entry = {'version': fw_version, 'firmware': True}
        if firmware_path.exists():
            # Hash and size let a deploy prove it is shipping the binary the
            # manifest advertises; the manifest carried neither before.
            entry['sha256'] = compute_hash(firmware_path)
            entry['size'] = firmware_path.stat().st_size
            _with_shipped(entry, firmware_path)
        new_files[FIRMWARE_NAME] = entry

    # The device installs in this order and keeps going past a failed download
    # (updater.cpp installGameUpdates), so the shared scripts the pages load
    # (games/*.js) come first: a page must not arrive before them.
    manifest = {
        'manifest_version': 1,
        'files': dict(sorted(new_files.items(), key=lambda kv: (not kv[0].endswith('.js.gz'), kv[0]))),
    }

    # Atomic: a reader (deploy-ota.sh parses this file) must never observe a
    # half-written manifest, and an interrupted run must not leave one behind.
    tmp = manifest_path.with_suffix(manifest_path.suffix + '.tmp')
    tmp.write_text(json.dumps(manifest, indent=2) + '\n')
    os.replace(tmp, manifest_path)

    return manifest


def firmware_problem(project_dir, manifest_path=None):
    """Why manifest.json does not describe the firmware.bin next to it; '' if it does.

    Every build of a version carries the same version string, so the hash is all that ties the
    file to the build the manifest was written for.
    """
    project_dir = Path(project_dir)
    manifest_path = Path(manifest_path) if manifest_path else project_dir / 'manifest.json'
    recorded = json.loads(manifest_path.read_text()).get('files', {}).get(FIRMWARE_NAME)
    if recorded is None:
        return ''
    firmware_path = project_dir / FIRMWARE_NAME
    if not firmware_path.exists():
        return f"{FIRMWARE_NAME} is listed in manifest.json but missing on disk."
    version = read_firmware_version(project_dir)
    if version != recorded.get('version'):
        return (f"manifest.json lists firmware v{recorded.get('version')}, {PLATFORMIO_INI} says "
                f"v{version}: run tools/update_manifest.py.")
    if 'sha256' not in recorded:
        return f"manifest.json records no sha256 for {FIRMWARE_NAME}: run tools/update_manifest.py."
    actual = compute_hash(firmware_path)
    if actual != recorded['sha256']:
        return (f"{FIRMWARE_NAME} (sha256 {actual[:12]}) is not the build manifest.json records for "
                f"v{version} (sha256 {recorded['sha256'][:12]}). A rebuild is a new release: bump "
                f"MUNDMAUS_FW_VERSION, run the bench, then tools/update_manifest.py.")
    return ''


def shipped_problems(project_dir, manifest_path=None):
    """Check upload hashes and sizes, plus the source of each www archive."""
    project_dir = Path(project_dir)
    manifest_path = Path(manifest_path) if manifest_path else project_dir / 'manifest.json'
    problems = []
    for name, entry in json.loads(manifest_path.read_text()).get('files', {}).items():
        path = shipped_path(project_dir, name)
        if name.startswith('www/') and name.endswith('.gz') and path.is_file():
            if problem := _archive_problem(project_dir, path):
                problems.append(problem)
        if 'file_sha256' not in entry or 'file_size' not in entry:
            problems.append(f"{name}: no file_sha256/file_size in manifest.json — run tools/update_manifest.py")
        elif not path.is_file():
            problems.append(f"{name}: {path} is missing")
        elif compute_hash(path) != entry['file_sha256'] or path.stat().st_size != entry['file_size']:
            problems.append(f"{name}: {path} changed after manifest.json was written — "
                            f"run tools/update_manifest.py")
    return problems


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--check-firmware', action='store_true',
                        help='change nothing; fail unless manifest.json describes firmware.bin')
    parser.add_argument('--check-shipped', action='store_true',
                        help='change nothing; fail unless every file to upload matches its '
                             'file_sha256 and file_size in manifest.json and www archives match their sources')
    args = parser.parse_args()
    project_dir = Path(__file__).parent.parent
    manifest_path = project_dir / 'manifest.json'

    if args.check_firmware:
        if problem := firmware_problem(project_dir, manifest_path):
            raise SystemExit(f"ERROR: {problem}")
        print("  firmware.bin is the build manifest.json records")
        return
    if args.check_shipped:
        if problems := shipped_problems(project_dir, manifest_path):
            raise SystemExit("ERROR:\n  " + "\n  ".join(problems))
        print("  every file to upload matches manifest.json")
        return

    manifest = update_manifest(project_dir, manifest_path)

    print(f"manifest.json updated ({len(manifest['files'])} files):")
    for name, info in manifest['files'].items():
        flag = ' [firmware]' if info.get('firmware') else ''
        print(f"  {name}: v{info['version']}{flag}")


if __name__ == '__main__':
    main()

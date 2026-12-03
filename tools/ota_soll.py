#!/usr/bin/env python3
"""Record the SHA-256 of every file a deploy published, for an outside monitor.

A monitor fetches the files from the public OTA URL and compares them with this
record. Root on the web server can rewrite the files and anything stored next to
them, so the reference lives on the machine that publishes, not on the server.

Format (format 1): {"format", "veroeffentlicht", "commit", "basis_url",
"dateien": {<path below basis_url>: <sha256 hex>}}. Paths are as fetched:
manifest.json, settings.json, every manifest entry, each with its .sig.

Usage: ota_soll.py schreiben <target>   (run by deploy-ota.sh after the verify)
"""
import hashlib
import json
import os
import subprocess
import sys
from datetime import datetime
from pathlib import Path

BASE_URL = 'https://mundmaus.de/ota'
SHIPPED_WWW = Path('firmware/arduino/data/www')


def _local(project_dir: Path, name: str) -> Path:
    """Local source of a published path, as deploy-ota.sh uploads it."""
    if name.startswith('www/'):
        return project_dir / SHIPPED_WWW / Path(name).name
    return project_dir / name


def published_files(project_dir: Path, manifest_path: Path) -> dict:
    """Map each published path below the OTA URL to its local file."""
    names = list(json.loads(manifest_path.read_text())['files'])
    files = {}
    for name in names:
        files[name] = _local(project_dir, name)
        files[name + '.sig'] = _local(project_dir, name + '.sig')
    files['settings.json'] = project_dir / 'ota' / 'settings.json'
    files['settings.json.sig'] = project_dir / 'ota' / 'settings.json.sig'
    files['manifest.json'] = manifest_path
    files['manifest.json.sig'] = manifest_path.with_name(manifest_path.name + '.sig')
    return files


def record(project_dir: Path, manifest_path: Path, commit: str, published_at: str) -> dict:
    files = published_files(project_dir, manifest_path)
    missing = [name for name, path in files.items() if not path.is_file()]
    if missing:
        raise SystemExit('ota_soll: missing local file(s): ' + ', '.join(sorted(missing)))
    return {
        'format': 1,
        'veroeffentlicht': published_at,
        'commit': commit,
        'basis_url': BASE_URL,
        'dateien': {name: hashlib.sha256(path.read_bytes()).hexdigest()
                    for name, path in sorted(files.items())},
    }


def write(data: dict, target: Path) -> None:
    """Replace target in one step, so a reader never sees half a record."""
    tmp = target.with_name(target.name + '.tmp')
    tmp.write_text(json.dumps(data, indent=2) + '\n')
    tmp.chmod(0o644)
    os.replace(tmp, target)


def main(argv: list) -> None:
    if len(argv) != 3 or argv[1] != 'schreiben':
        raise SystemExit('usage: ota_soll.py schreiben <target>')
    project_dir = Path(__file__).resolve().parent.parent
    commit = subprocess.check_output(['git', '-C', str(project_dir), 'rev-parse', 'HEAD'], text=True).strip()
    now = datetime.now().astimezone().isoformat(timespec='seconds')
    data = record(project_dir, project_dir / 'manifest.json', commit, now)
    write(data, Path(argv[2]))
    print(f"  {len(data['dateien'])} Dateien in {argv[2]}")


if __name__ == '__main__':
    main(sys.argv)

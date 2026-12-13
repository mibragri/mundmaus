"""Tests for tools/update_manifest.py manifest generation.

These used to assert MicroPython behaviour — that main.py and config.py appear
in the manifest and are flagged as firmware. scan_files() deliberately stopped
including .py files when the project moved to the Arduino firmware, so six of
the nine tests had been failing continuously and the gate was dead. Read
literally, "fixing" them meant putting .py back into the OTA manifest, i.e. the
opposite of what the code must do. They are inverted here instead, and the paths
that had no coverage at all — the firmware version and the hash-driven bump —
are covered.
"""
import gzip
import json
import subprocess
from pathlib import Path

import pytest

from update_manifest import scan_files, compute_hash, firmware_problem, shipped_problems, update_manifest


def _shipped(project_dir, name, *, mtime=0):
    """The archive deploy-ota.sh uploads for games/<name>: firmware/arduino/data/www/<name>.gz."""
    www = project_dir / 'firmware' / 'arduino' / 'data' / 'www'
    www.mkdir(parents=True, exist_ok=True)
    data = (project_dir / 'games' / name).read_bytes()
    (www / f'{name}.gz').write_bytes(gzip.compress(data, mtime=mtime))
    return www / f'{name}.gz'


@pytest.fixture
def project_dir(tmp_path):
    """A mock project: two games, plus files that must never be shipped."""
    (tmp_path / 'games').mkdir()
    (tmp_path / 'games' / 'chess.html').write_text('<html>chess</html>')
    (tmp_path / 'games' / 'memo.html').write_text('<html>memo</html>')
    _shipped(tmp_path, 'chess.html')
    _shipped(tmp_path, 'memo.html')
    # None of these may reach the manifest.
    (tmp_path / 'main.py').write_text('# main')
    (tmp_path / 'boot.py').write_text('# boot')
    (tmp_path / 'wifi.json').write_text('{}')
    (tmp_path / 'deploy.sh').write_text('#!/bin/bash')
    return tmp_path


def _with_platformio(project_dir, fw_version=4214):
    ini = project_dir / 'firmware' / 'arduino'
    ini.mkdir(parents=True, exist_ok=True)
    (ini / 'platformio.ini').write_text(
        f'[env:esp32]\nbuild_flags =\n    -DMUNDMAUS_FW_VERSION={fw_version}\n')
    return ini / 'platformio.ini'


# ── scanning ──────────────────────────────────────────────────────────────

def test_scan_files_finds_only_games(project_dir):
    names = {f['name'] for f in scan_files(project_dir)}
    assert names == {'www/chess.html.gz', 'www/memo.html.gz'}


def test_scan_files_never_returns_python(project_dir):
    """The Arduino firmware does not run the .py files; shipping them over OTA
    would waste the patient's flash and could overwrite the recovery path."""
    names = {f['name'] for f in scan_files(project_dir)}
    assert not any(n.endswith('.py') for n in names)


def test_scan_files_names_use_gz_suffix(project_dir):
    """Manifest keys must match what the device stores on LittleFS."""
    for f in scan_files(project_dir):
        assert f['name'].startswith('www/')
        assert f['name'].endswith('.html.gz')


def test_scan_files_hashes_the_source_html(project_dir):
    """The key is the .gz name but the hash comes from the .html source."""
    by_name = {f['name']: f for f in scan_files(project_dir)}
    assert by_name['www/chess.html.gz']['path'].name == 'chess.html'
    assert by_name['www/chess.html.gz']['firmware'] is False


# ── hashing ───────────────────────────────────────────────────────────────

def test_compute_hash_deterministic(project_dir):
    p = project_dir / 'games' / 'chess.html'
    assert compute_hash(p) == compute_hash(p)


def test_compute_hash_changes_on_content(project_dir):
    p = project_dir / 'games' / 'chess.html'
    h1 = compute_hash(p)
    p.write_text('<html>changed</html>')
    assert compute_hash(p) != h1


# ── manifest generation ───────────────────────────────────────────────────

def test_creates_new_manifest(project_dir):
    manifest_path = project_dir / 'manifest.json'
    update_manifest(project_dir, manifest_path)

    m = json.loads(manifest_path.read_text())
    assert m['manifest_version'] == 1
    assert m['files']['www/chess.html.gz']['version'] == 1
    assert not any(n.endswith('.py') for n in m['files'])


def test_stores_hash_in_manifest(project_dir):
    """The hash must live in the manifest itself — see the regression below."""
    manifest_path = project_dir / 'manifest.json'
    update_manifest(project_dir, manifest_path)
    m = json.loads(manifest_path.read_text())
    assert m['files']['www/chess.html.gz']['sha256'] == compute_hash(
        project_dir / 'games' / 'chess.html')


def test_bumps_on_change(project_dir):
    manifest_path = project_dir / 'manifest.json'
    update_manifest(project_dir, manifest_path)
    (project_dir / 'games' / 'chess.html').write_text('<html>changed</html>')
    _shipped(project_dir, 'chess.html')
    update_manifest(project_dir, manifest_path)
    assert shipped_problems(project_dir) == []

    m = json.loads(manifest_path.read_text())
    assert m['files']['www/chess.html.gz']['version'] == 2
    assert m['files']['www/memo.html.gz']['version'] == 1  # untouched


def test_no_bump_if_unchanged(project_dir):
    manifest_path = project_dir / 'manifest.json'
    update_manifest(project_dir, manifest_path)
    update_manifest(project_dir, manifest_path)
    m = json.loads(manifest_path.read_text())
    assert m['files']['www/chess.html.gz']['version'] == 1


def test_no_bump_without_side_state_file(project_dir):
    """Regression: versions must not depend on untracked local state.

    The previous hash lived in .manifest-state.json, which is gitignored. A
    fresh clone or an agent worktree therefore saw no prior hashes and bumped
    EVERY game with byte-identical content, so each device re-downloaded its
    whole game set and two machines produced different manifests. Deleting any
    such side file between runs must change nothing.
    """
    manifest_path = project_dir / 'manifest.json'
    update_manifest(project_dir, manifest_path)
    first = json.loads(manifest_path.read_text())

    for stray in project_dir.glob('.manifest-state*'):
        stray.unlink()

    update_manifest(project_dir, manifest_path)
    assert json.loads(manifest_path.read_text()) == first


def test_removes_deleted_file(project_dir):
    manifest_path = project_dir / 'manifest.json'
    update_manifest(project_dir, manifest_path)
    assert 'www/chess.html.gz' in json.loads(manifest_path.read_text())['files']

    (project_dir / 'games' / 'chess.html').unlink()
    update_manifest(project_dir, manifest_path)
    assert 'www/chess.html.gz' not in json.loads(manifest_path.read_text())['files']


def test_no_temp_file_left_behind(project_dir):
    """The manifest is written atomically; nothing may linger."""
    manifest_path = project_dir / 'manifest.json'
    update_manifest(project_dir, manifest_path)
    assert list(project_dir.glob('manifest.json.tmp')) == []


# ── firmware entry (previously untested entirely) ─────────────────────────

def test_firmware_version_comes_from_platformio_ini(project_dir):
    _with_platformio(project_dir, 4214)
    (project_dir / 'firmware.bin').write_bytes(b'\x00' * 64)
    manifest_path = project_dir / 'manifest.json'
    update_manifest(project_dir, manifest_path)

    entry = json.loads(manifest_path.read_text())['files']['firmware.bin']
    assert entry['version'] == 4214
    assert entry['firmware'] is True


def test_firmware_entry_carries_hash_and_size(project_dir):
    """Without these a deploy cannot prove it ships the advertised binary."""
    _with_platformio(project_dir, 4214)
    (project_dir / 'firmware.bin').write_bytes(b'\x01' * 128)
    manifest_path = project_dir / 'manifest.json'
    update_manifest(project_dir, manifest_path)

    entry = json.loads(manifest_path.read_text())['files']['firmware.bin']
    assert entry['size'] == 128
    assert entry['sha256'] == compute_hash(project_dir / 'firmware.bin')


def test_firmware_version_bump_is_reflected(project_dir):
    _with_platformio(project_dir, 4214)
    (project_dir / 'firmware.bin').write_bytes(b'\x00' * 64)
    manifest_path = project_dir / 'manifest.json'
    update_manifest(project_dir, manifest_path)

    _with_platformio(project_dir, 4215)
    update_manifest(project_dir, manifest_path)
    assert json.loads(manifest_path.read_text())['files']['firmware.bin']['version'] == 4215


def test_unreadable_firmware_version_fails_loudly(project_dir):
    """It used to raise AttributeError on None, or silently keep the old number —
    which ships a new binary advertised at the previous version, so no device
    ever fetches it."""
    (project_dir / 'firmware.bin').write_bytes(b'\x00' * 64)   # no platformio.ini
    with pytest.raises(SystemExit):
        update_manifest(project_dir, project_dir / 'manifest.json')


# ── manifest and firmware.bin must agree (deploy gate) ────────────────────

def _released(project_dir, fw_version=4216, content=b'\x01' * 128):
    _with_platformio(project_dir, fw_version)
    (project_dir / 'firmware.bin').write_bytes(content)
    update_manifest(project_dir, project_dir / 'manifest.json')


def test_the_recorded_firmware_passes(project_dir):
    _released(project_dir)
    assert firmware_problem(project_dir) == ''


def test_a_rebuild_under_the_same_version_is_reported(project_dir):
    """Every build of a version carries the same version string; only the hash tells the build
    the manifest was written for from a later one."""
    _released(project_dir)
    (project_dir / 'firmware.bin').write_bytes(b'\x02' * 128)
    assert 'bump MUNDMAUS_FW_VERSION' in firmware_problem(project_dir)


def test_a_manifest_behind_platformio_ini_is_reported(project_dir):
    _released(project_dir, 4216)
    _with_platformio(project_dir, 4217)
    (project_dir / 'firmware.bin').write_bytes(b'\x03' * 128)
    problem = firmware_problem(project_dir)
    assert 'v4216' in problem and 'v4217' in problem, problem


def test_a_missing_firmware_file_is_reported(project_dir):
    _released(project_dir)
    (project_dir / 'firmware.bin').unlink()
    assert 'missing' in firmware_problem(project_dir)


def test_a_firmware_entry_without_hash_is_reported(project_dir):
    """update_manifest() writes such an entry when firmware.bin is absent, as in a fresh clone."""
    _released(project_dir)
    (project_dir / 'firmware.bin').unlink()
    update_manifest(project_dir, project_dir / 'manifest.json')
    (project_dir / 'firmware.bin').write_bytes(b'\x01' * 128)
    assert 'no sha256' in firmware_problem(project_dir)


def test_a_manifest_without_firmware_has_nothing_to_check(project_dir):
    update_manifest(project_dir, project_dir / 'manifest.json')
    assert firmware_problem(project_dir) == ''


def test_shared_scripts_come_before_the_pages_that_load_them(project_dir):
    """The device installs game files one by one, in manifest order, and keeps going past a failed
    download (updater.cpp installGameUpdates). A page that arrives before the script it loads has no
    connection to the device; listed first, the scripts are in place before any page needs them."""
    (project_dir / 'games' / 'device-link.js').write_text('// link')
    (project_dir / 'games' / 'conn-guard.js').write_text('// guard')
    _shipped(project_dir, 'device-link.js')
    _shipped(project_dir, 'conn-guard.js')
    manifest_path = project_dir / 'manifest.json'
    update_manifest(project_dir, manifest_path)

    names = list(json.loads(manifest_path.read_text())['files'])
    scripts = [i for i, n in enumerate(names) if n.endswith('.js.gz')]
    pages = [i for i, n in enumerate(names) if n.endswith('.html.gz')]
    assert scripts and pages
    assert max(scripts) < min(pages), names


# ── delivered bytes: file_sha256 / file_size (firmware 4.2.18 installs nothing else) ──────────

def test_game_entries_carry_hash_and_size_of_the_shipped_archive(project_dir):
    """The device compares each download with these two fields of the signed manifest. They describe
    the .gz that deploy-ota.sh uploads, not the .html source that 'sha256' tracks for the bump."""
    update_manifest(project_dir, project_dir / 'manifest.json')
    entry = json.loads((project_dir / 'manifest.json').read_text())['files']['www/chess.html.gz']
    shipped = project_dir / 'firmware' / 'arduino' / 'data' / 'www' / 'chess.html.gz'
    assert entry['file_sha256'] == compute_hash(shipped)
    assert entry['file_size'] == shipped.stat().st_size


def test_firmware_entry_carries_hash_and_size_of_the_binary(project_dir):
    _released(project_dir)
    entry = json.loads((project_dir / 'manifest.json').read_text())['files']['firmware.bin']
    assert entry['file_sha256'] == compute_hash(project_dir / 'firmware.bin')
    assert entry['file_size'] == 128


def test_a_game_without_shipped_archive_fails_loudly(project_dir):
    """Without the archive the entry would carry no hash, and the device would skip the file."""
    (project_dir / 'firmware' / 'arduino' / 'data' / 'www' / 'memo.html.gz').unlink()
    with pytest.raises(SystemExit):
        update_manifest(project_dir, project_dir / 'manifest.json')


def test_a_rebuilt_archive_does_not_bump_the_version(project_dir):
    """gzip output can differ between runs for the same source. The device installs by version, so
    only the source decides the bump; the new archive just gets its hash recorded."""
    manifest_path = project_dir / 'manifest.json'
    update_manifest(project_dir, manifest_path)
    shipped = _shipped(project_dir, 'chess.html', mtime=1)
    update_manifest(project_dir, manifest_path)
    entry = json.loads(manifest_path.read_text())['files']['www/chess.html.gz']
    assert entry['version'] == 1
    assert entry['file_sha256'] == compute_hash(shipped)


def test_shipped_files_matching_the_manifest_pass(project_dir):
    update_manifest(project_dir, project_dir / 'manifest.json')
    assert shipped_problems(project_dir) == []


def test_an_archive_rebuilt_after_the_manifest_is_reported(project_dir):
    """Deployed as is, every device would reject the file: its bytes no longer match the manifest."""
    update_manifest(project_dir, project_dir / 'manifest.json')
    _shipped(project_dir, 'memo.html', mtime=1)
    problems = shipped_problems(project_dir)
    assert len(problems) == 1 and 'www/memo.html.gz' in problems[0], problems


def test_an_entry_without_file_hash_is_reported(project_dir):
    update_manifest(project_dir, project_dir / 'manifest.json')
    m = json.loads((project_dir / 'manifest.json').read_text())
    del m['files']['www/chess.html.gz']['file_sha256']
    (project_dir / 'manifest.json').write_text(json.dumps(m))
    assert any('www/chess.html.gz' in p for p in shipped_problems(project_dir))


@pytest.mark.parametrize('name', ['settings.html', 'conn-guard.js'])
def test_a_source_newer_than_its_archive_fails_check_shipped(project_dir, name):
    source = project_dir / 'games' / name
    source.write_bytes(b'old')
    _shipped(project_dir, name)
    update_manifest(project_dir)
    assert shipped_problems(project_dir) == []

    source.write_bytes(b'new')
    problems = shipped_problems(project_dir)
    assert len(problems) == 1
    assert f'gzip -9 -n -c games/{name} > firmware/arduino/data/www/{name}.gz' in problems[0]


def test_update_refuses_when_archive_differs_from_source(project_dir):
    (project_dir / 'games' / 'chess.html').write_bytes(b'changed')
    with pytest.raises(SystemExit, match='chess.html.gz'):
        update_manifest(project_dir)
    assert not (project_dir / 'manifest.json').exists()


def test_missing_source_fails_check_shipped(project_dir):
    update_manifest(project_dir)
    (project_dir / 'games' / 'memo.html').unlink()
    assert any('games/memo.html' in p and 'missing' in p for p in shipped_problems(project_dir))


def test_check_games_reports_each_stale_non_game_archive(tmp_path):
    script = tmp_path / 'tools' / 'check-games.sh'
    script.parent.mkdir()
    script.write_bytes((Path(__file__).resolve().parents[1] / 'tools' / script.name).read_bytes())
    (tmp_path / 'games').mkdir()
    for name in ('settings.html', 'conn-guard.js'):
        source = tmp_path / 'games' / name
        source.write_bytes(b'old')
        _shipped(tmp_path, name)
        source.write_bytes(b'new')

    result = subprocess.run(['bash', str(script)], capture_output=True, text=True)
    assert result.returncode == 1
    assert result.stdout.count('STALE') == 2
    assert 'settings.html.gz' in result.stdout and 'conn-guard.js.gz' in result.stdout

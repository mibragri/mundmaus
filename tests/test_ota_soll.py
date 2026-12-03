"""Tests for tools/ota_soll.py: the record of what the last deploy published.

A monitor on another machine fetches the OTA files from the public URL and compares them
with this record. Anyone with root on the web server can rewrite the files and anything
kept there, so the reference has to come from the machine that publishes."""
import hashlib
import json

import pytest

import ota_soll


def _sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _project(tmp_path):
    www = tmp_path / 'firmware' / 'arduino' / 'data' / 'www'
    www.mkdir(parents=True)
    (tmp_path / 'ota').mkdir()
    files = {
        www / 'chess.html.gz': b'chess-gz',
        www / 'chess.html.gz.sig': b'chess-sig',
        tmp_path / 'firmware.bin': b'fw',
        tmp_path / 'firmware.bin.sig': b'fw-sig',
        tmp_path / 'ota' / 'settings.json': b'{}',
        tmp_path / 'ota' / 'settings.json.sig': b'settings-sig',
        tmp_path / 'manifest.json.sig': b'manifest-sig',
    }
    for path, data in files.items():
        path.write_bytes(data)
    manifest = {'files': {'www/chess.html.gz': {'version': 3}, 'firmware.bin': {'version': 4218}}}
    (tmp_path / 'manifest.json').write_text(json.dumps(manifest))
    return tmp_path


def test_every_published_file_is_recorded_under_its_url_path(tmp_path):
    project = _project(tmp_path)
    record = ota_soll.record(project, project / 'manifest.json', 'abc123', '2026-12-03T14:00:00+01:00')
    files = record['dateien']
    assert set(files) == {
        'manifest.json', 'manifest.json.sig', 'settings.json', 'settings.json.sig',
        'firmware.bin', 'firmware.bin.sig', 'www/chess.html.gz', 'www/chess.html.gz.sig',
    }
    # www files are recorded from the shipped archive, the bytes the deploy uploads.
    assert files['www/chess.html.gz'] == _sha(b'chess-gz')
    assert files['settings.json.sig'] == _sha(b'settings-sig')
    assert files['manifest.json'] == _sha((project / 'manifest.json').read_bytes())
    assert record['basis_url'] == 'https://mundmaus.de/ota'
    assert record['commit'] == 'abc123'
    assert record['veroeffentlicht'] == '2026-12-03T14:00:00+01:00'
    assert record['format'] == 1


def test_a_missing_file_fails_instead_of_being_left_out(tmp_path):
    project = _project(tmp_path)
    (project / 'firmware.bin.sig').unlink()
    with pytest.raises(SystemExit, match='firmware.bin.sig'):
        ota_soll.record(project, project / 'manifest.json', 'abc', 'now')


def test_write_replaces_the_record_whole_and_readable(tmp_path):
    target = tmp_path / 'ota-soll.json'
    target.write_text('old')
    ota_soll.write({'format': 1, 'dateien': {}}, target)
    assert json.loads(target.read_text()) == {'format': 1, 'dateien': {}}
    assert target.stat().st_mode & 0o777 == 0o644
    assert [p.name for p in tmp_path.iterdir()] == ['ota-soll.json']

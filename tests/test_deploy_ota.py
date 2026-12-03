"""Tests for tools/deploy-ota.sh.

What reaches the OTA server must be readable by its web server, whatever mode the local copy has.
On 01.11.2026 a firmware.bin at mode 600 went up as 600 (rsync -a keeps the mode), and Caddy
answered 403 while the new manifest was already live.

Firmware from 4.2.18 on accepts settings.json only with a valid signature, so the deploy must sign
it and upload the .sig with it."""
import re
from pathlib import Path

DEPLOY = Path(__file__).resolve().parent.parent / 'tools' / 'deploy-ota.sh'


def _rsync_lines():
    return [line.strip() for line in DEPLOY.read_text().splitlines() if re.match(r'\s*rsync\b', line)]


def _upload_calls():
    return [line.strip() for line in DEPLOY.read_text().splitlines() if re.match(r'\s*_upload\s', line)]


def test_the_uploads_are_found():
    # Without this, moving the uploads to another tool would let the checks below pass on nothing.
    assert len(_rsync_lines()) >= 1
    assert len(_upload_calls()) >= 6


def test_every_upload_sets_a_world_readable_mode():
    for line in _rsync_lines():
        assert re.search(r'--chmod=(\S*,)?F644\b', line), line


def test_every_upload_targets_a_directory():
    # The publishing server's rsync resolves a destination that names a file through
    # /proc/self/fd/N and then may not replace it ("could not make way for new regular file").
    # A directory destination keeps the local name, so local and published names must match.
    text = DEPLOY.read_text()
    start = text.index('_upload() {')
    body = text[start:text.index('\n}\n', start)]
    rsync = next(line for line in body.splitlines() if line.strip().startswith('rsync'))
    assert rsync.rstrip().endswith('/"'), rsync
    assert 'basename' in body


def test_settings_are_signed_and_uploaded_with_their_signature():
    text = DEPLOY.read_text()
    assert re.search(r'sign_ota\.py"?\s+"\$REMOTE_SETTINGS"', text), 'settings.json is not signed'
    assert any('"$REMOTE_SETTINGS.sig" settings.json.sig' in line for line in _upload_calls())


def test_the_reference_record_is_written_only_after_the_verify_passed():
    # A monitor compares the public files with this record. Written before the verify, a failed
    # deploy would leave a record of files that never went live.
    text = DEPLOY.read_text()
    write = text.index('ota_soll.py" schreiben')
    assert write > text.index('--- Verifying ---')
    assert write > text.rindex('exit 1')


def test_the_running_marker_spans_the_uploads():
    # While it exists the monitor knows the public files are changing; it is removed only after
    # the new record is written, so a failed deploy leaves it behind and the monitor reports that.
    text = DEPLOY.read_text()
    begin = text.index('> "$OTA_SOLL_MARKER"')
    first_upload = text.index('_deploy_to\ndone')
    end = text.index('rm -f "$OTA_SOLL_MARKER"')
    assert begin < first_upload < text.index('ota_soll.py" schreiben') < end


def test_settings_and_signature_go_up_before_the_manifest():
    calls = _upload_calls()
    names = [c.split()[-1] for c in calls]
    assert names.index('settings.json') < names.index('manifest.json')
    assert names.index('settings.json.sig') < names.index('manifest.json')

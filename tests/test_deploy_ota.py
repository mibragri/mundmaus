"""Tests for tools/deploy-ota.sh.

What reaches the OTA server must be readable by its web server, whatever mode the local copy has.
On 01.11.2026 a firmware.bin at mode 600 went up as 600 (rsync -a keeps the mode), and Caddy
answered 403 while the new manifest was already live.

Firmware from 4.2.18 on accepts settings.json only with a valid signature, so the deploy must sign
it and upload the .sig with it.

The publishing server stages uploads and publishes the whole tree in one step after FERTIG
(tools/vorraum.sh), so the OTA tree goes up in one run and nothing is checked live before that."""
import re
from pathlib import Path

DEPLOY = Path(__file__).resolve().parent.parent / 'tools' / 'deploy-ota.sh'


def _rsync_lines():
    return [line.strip() for line in DEPLOY.read_text().splitlines() if re.match(r'\s*rsync\b', line)]


def _stage_calls():
    return [line.strip() for line in DEPLOY.read_text().splitlines() if re.match(r'\s*_stage\s', line)]


def test_the_uploads_are_found():
    # Without this, moving the uploads to another tool would let the checks below pass on nothing.
    assert len(_rsync_lines()) >= 1
    assert len(_stage_calls()) >= 6


def test_every_upload_sets_a_world_readable_mode():
    for line in _rsync_lines():
        assert re.search(r'--chmod=(\S*,)?F644\b', line), line


def test_the_ota_tree_goes_up_in_one_run():
    # Single files went up one by one; the server publishes only complete trees now, and a
    # directory destination also avoids its rsync's refusal to replace a file it names
    # ("could not make way for new regular file").
    lines = _rsync_lines()
    assert len(lines) == 1, lines
    assert lines[0].rstrip().endswith('/ota/"'), lines[0]
    assert '"$STAGE/ota/"' in lines[0]


def test_settings_are_signed_and_uploaded_with_their_signature():
    text = DEPLOY.read_text()
    assert re.search(r'sign_ota\.py"?\s+"\$REMOTE_SETTINGS"', text), 'settings.json is not signed'
    assert any('"$REMOTE_SETTINGS.sig" settings.json.sig' in line for line in _stage_calls())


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
    upload = text.index(_rsync_lines()[0])
    end = text.index('rm -f "$OTA_SOLL_MARKER"')
    assert begin < upload < text.index('ota_soll.py" schreiben') < end


def test_the_server_publishes_before_the_check_from_outside():
    # Without FERTIG the upload stays in the staging area and the live site keeps the old files.
    text = DEPLOY.read_text()
    assert 'source "$SCRIPT_DIR/vorraum.sh"' in text
    fertig = text.index('vorraum_fertig "')
    assert text.index(_rsync_lines()[0]) < fertig < text.index('--- Verifying ---')
    assert re.search(r'vorraum_fertig "[^\n]*\|\| exit 1', text)

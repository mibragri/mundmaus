"""Tests for tools/vorraum.sh: ending a deploy on the publishing server.

The server stages every upload and publishes nothing until a file FERTIG appears in the root of the
staging area. It then checks the whole tree, publishes it or leaves the site as it was, and writes
ERGEBNIS, which repeats the content of FERTIG as kennung. The fake server below plays that part on a
local directory; rsync copies locally when no side names a host."""
import os
import re
import subprocess
import threading
import time
from pathlib import Path

HELPER = Path(__file__).resolve().parent.parent / 'tools' / 'vorraum.sh'


def _answer(root, status, findings, seen):
    fertig = root / 'FERTIG'
    deadline = time.monotonic() + 15
    while not fertig.exists():
        if time.monotonic() > deadline:
            return
        time.sleep(0.05)
    seen['kennung'] = kennung = fertig.read_text().strip()
    lines = [f'kennung={kennung}', 'zeit=2026-12-06T01:00:00+01:00', f'status={status}',
             f'befunde={len(findings)}', *findings]
    (root / 'ERGEBNIS.neu').write_text('\n'.join(lines) + '\n')
    (root / 'ERGEBNIS.neu').replace(root / 'ERGEBNIS')
    fertig.unlink()


def _finish(root, status=None, findings=(), wait=10):
    seen = {}
    server = None
    if status:
        server = threading.Thread(target=_answer, args=(root, status, list(findings), seen))
        server.start()
    run = subprocess.run(['bash', '-c', 'source "$0" && vorraum_fertig "$1" ssh probe', str(HELPER), str(root)],
                         capture_output=True, text=True, timeout=60,
                         env={**os.environ, 'VORRAUM_WARTEN': str(wait), 'VORRAUM_TAKT': '0.2'})
    if server:
        server.join()
    return run, seen


def test_a_published_deploy_ends_cleanly(tmp_path):
    run, seen = _finish(tmp_path, 'ok')
    assert run.returncode == 0, run.stdout + run.stderr
    # The server takes at most 64 characters from this set and replaces anything else.
    assert re.fullmatch(r'[A-Za-z0-9._:+-]{1,64}', seen['kennung']), seen


def test_a_rejected_deploy_fails_and_names_the_file(tmp_path):
    finding = 'Signatur fehlt oder ist ungültig: ota/www/chess.html.gz'
    run, _ = _finish(tmp_path, 'abgelehnt', [finding])
    assert run.returncode != 0
    assert finding in run.stdout + run.stderr


def test_a_failed_publication_fails(tmp_path):
    run, _ = _finish(tmp_path, 'fehler', ['Veröffentlichen gescheitert: Invalid cross-device link'])
    assert run.returncode != 0


def test_an_older_result_is_not_taken_for_this_one(tmp_path):
    # ERGEBNIS of an earlier deploy stays in place until the server writes the next one.
    (tmp_path / 'ERGEBNIS').write_text('kennung=frueher\nzeit=2026-12-05T10:00:00+01:00\nstatus=ok\nbefunde=0\n')
    run, _ = _finish(tmp_path, wait=2)
    assert run.returncode != 0

"""Tests for tools/deploy-website.sh.

The publishing server stages uploads and publishes nothing until the deploy places FERTIG
(tools/vorraum.sh)."""
import re
from pathlib import Path

DEPLOY = Path(__file__).resolve().parent.parent / 'tools' / 'deploy-website.sh'


def test_the_server_publishes_after_the_upload():
    text = DEPLOY.read_text()
    assert 'source "$SCRIPT_DIR/vorraum.sh"' in text
    upload = text.index('rsync "${RSYNC_ARGS[@]}" -e "${target#*|}" "$WEBSITE_DIR/"')
    fertig = text.index('vorraum_fertig "')
    assert upload < fertig
    assert re.search(r'vorraum_fertig "[^\n]*\|\| exit 1', text)

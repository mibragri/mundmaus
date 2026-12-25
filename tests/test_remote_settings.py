"""Tests for tools/check_remote_settings.py, the check deploy-ota.sh runs on ota/settings.json."""
import json
import subprocess
import sys
from pathlib import Path

import pytest

PROJECT = Path(__file__).resolve().parent.parent
TOOL = PROJECT / 'tools' / 'check_remote_settings.py'


def check(tmp_path, text):
    path = tmp_path / 'settings.json'
    path.write_text(text)
    return subprocess.run([sys.executable, str(TOOL), str(path)], capture_output=True, text=True)


def test_published_file_passes():
    assert subprocess.run([sys.executable, str(TOOL)]).returncode == 0


def test_empty_object_passes(tmp_path):
    """{} withdraws all remote values."""
    assert check(tmp_path, '{}').returncode == 0


@pytest.mark.parametrize('key,value', [
    ('PUFF_RAW_THRESHOLD', '60.000'), ('PUFF_RAW_THRESHOLD', '60000.0'), ('PUFF_RAW_THRESHOLD', '9999'),
    ('PUFF_RAW_THRESHOLD', '200001'), ('NAV_THRESHOLD', 'null'), ('NAV_THRESHOLD', '""'),
    ('NAV_THRESHOLD', '"400"'), ('DEADZONE', 'true'), ('DEADZOME', '150'),
])
def test_bad_value_is_refused_by_name(tmp_path, key, value):
    result = check(tmp_path, f'{{"{key}": {value}}}')
    assert result.returncode != 0
    assert key in result.stderr


@pytest.mark.parametrize('text', ['[]', '{"DEADZONE": 150', ''])
def test_broken_file_is_refused(tmp_path, text):
    assert check(tmp_path, text).returncode != 0


def test_limits_themselves_pass(tmp_path):
    assert check(tmp_path, json.dumps({'PUFF_RAW_THRESHOLD': 10000, 'DEADZONE': 1000})).returncode == 0


def test_deploy_runs_the_check_before_signing():
    deploy = (PROJECT / 'tools' / 'deploy-ota.sh').read_text()
    call = deploy.index('"$SCRIPT_DIR/check_remote_settings.py" "$REMOTE_SETTINGS"')
    assert call < deploy.index('sign_ota.py" "$REMOTE_SETTINGS"')

#!/usr/bin/env bash
# deploy-ota.sh — Deploy OTA files to mundmaus.de after ESP32 test
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_DIR="$(dirname "$SCRIPT_DIR")"
# Servers to publish to, kept outside the repo; see deploy_targets.sh.
source "$SCRIPT_DIR/deploy_targets.sh"
# Remote device settings, fetched by the firmware from $OTA_URL/settings.json.
REMOTE_SETTINGS="$PROJECT_DIR/ota/settings.json"
# Must stay in step with Config::OTA_BASE_URL in firmware/arduino/include/config.h
# — this is the URL the patient's device actually fetches.
OTA_URL="https://mundmaus.de/ota"
MANIFEST="$PROJECT_DIR/manifest.json"

RED='\033[0;31m'; GREEN='\033[0;32m'; YELLOW='\033[1;33m'; NC='\033[0m'

echo -e "${YELLOW}=== MundMaus OTA Deploy ===${NC}"

# --- Pre-flight: game completeness check ---
echo -e "\n${YELLOW}--- Game completeness check ---${NC}"
if ! bash "$SCRIPT_DIR/check-games.sh"; then
    echo -e "${RED}Game check failed. Fix missing items before deploying.${NC}"
    exit 1
fi

# --- Pre-flight: every suppression names its rule and a reason ---
echo -e "\n${YELLOW}--- Suppressions ---${NC}"
if ! python3 "$SCRIPT_DIR/check_suppressions.py"; then
    echo -e "${RED}Suppression check failed. Name the rule and the reason, or remove the suppression.${NC}"
    exit 1
fi

if [[ ! -f "$MANIFEST" ]]; then
    echo -e "${RED}ERROR: manifest.json not found. Run tools/update_manifest.py first.${NC}"
    exit 1
fi
if ! python3 -m json.tool "$REMOTE_SETTINGS" > /dev/null; then
    echo -e "${RED}ERROR: $REMOTE_SETTINGS is missing or not valid JSON.${NC}"
    exit 1
fi

MANIFEST="$MANIFEST" python3 -c "
import json, os, sys
m = json.load(open(os.environ['MANIFEST']))
assert 'files' in m, 'No files in manifest'
assert len(m['files']) > 0, 'Empty manifest'
print(f\"  Manifest OK: {len(m['files'])} files\")
for name, info in m['files'].items():
    print(f\"    {name}: v{info['version']}\")
"

MANIFEST="$MANIFEST" PROJECT_DIR="$PROJECT_DIR" python3 -c "
import json, os, sys
from pathlib import Path
m = json.load(open(os.environ['MANIFEST']))
project = Path(os.environ['PROJECT_DIR'])
missing = []
for name in m['files']:
    # www/<name>.gz ships from firmware/arduino/data/www/, but its repo SOURCE is
    # games/<name> — strip only the trailing .gz: games/solitaire.html for the
    # games, games/conn-guard.js for shared JS assets. The old
    # replace('www/','games/') looked for games/<name>.gz and so demanded a
    # gzipped intermediate that shared .js assets never produce.
    src = ('games/' + name[len('www/'):].removesuffix('.gz')) if name.startswith('www/') else name
    if not (project / src).exists():
        missing.append(f'{name} (source: {src})')
if missing:
    print('Missing files:')
    for f in missing:
        print(f'  {f}')
    sys.exit(1)
print('  All source files present')
"

# --- Firmware provenance ---
# The check above proves firmware.bin EXISTS; it never proved it is the build the
# manifest advertises. manifest.json labels it with MUNDMAUS_FW_VERSION from
# platformio.ini, but nothing in the repo copies the built binary to the root, so
# the root sat on a 2026-05-01 v4.2.12 build while the manifest said 4214. A
# deploy would have published the patient's own current firmware under a new
# version number — and his device records that number after a successful update,
# so it would never fetch the real release again. Existence is not provenance.
if grep -q '"firmware.bin"' "$MANIFEST"; then
    echo -e "\n${YELLOW}--- Firmware provenance ---${NC}"
    FW_BIN="$PROJECT_DIR/firmware.bin"
    FW_BUILT="$PROJECT_DIR/firmware/arduino/.pio/build/esp32/firmware.bin"
    FW_EXPECT="$(sed -n 's/.*-DMUNDMAUS_VERSION=\\"\([0-9.]*\)\\".*/\1/p' \
                 "$PROJECT_DIR/firmware/arduino/platformio.ini")"

    if [[ -z "$FW_EXPECT" ]]; then
        echo -e "${RED}ERROR: cannot read MUNDMAUS_VERSION from platformio.ini${NC}"
        exit 1
    fi
    if [[ ! -f "$FW_BIN" ]]; then
        echo -e "${RED}ERROR: $FW_BIN is missing.${NC}"
        echo    "       Build it and copy it here:"
        echo    "         cd firmware/arduino && pio run -e esp32"
        echo    "         cp '$FW_BUILT' '$FW_BIN'"
        exit 1
    fi
    # NB: no `grep -q` here. With `set -o pipefail`, grep -q closes the pipe on
    # its first match, `strings` (still writing a 1.3 MB binary) takes SIGPIPE
    # (exit 141), and pipefail then reports the whole pipeline as failed even
    # though the version WAS found — a false NOMATCH that blocks every deploy.
    # Letting grep read to EOF keeps strings from being killed mid-write.
    if ! strings "$FW_BIN" | grep -Fx "$FW_EXPECT" >/dev/null; then
        FOUND="$(strings "$FW_BIN" | grep -oE '^[0-9]+\.[0-9]+\.[0-9]+$' | sort -u | tr '\n' ' ')"
        echo -e "${RED}ERROR: firmware.bin does not contain version $FW_EXPECT (found: ${FOUND:-none}).${NC}"
        echo    "       It would still be published as v$FW_EXPECT, and the patient's"
        echo    "       device would record that version and never fetch the real one."
        echo    "         cd firmware/arduino && pio run -e esp32"
        echo    "         cp '$FW_BUILT' '$FW_BIN'"
        exit 1
    fi
    echo -e "  ${GREEN}firmware.bin contains v$FW_EXPECT${NC}"

    # Every build of a version contains that string; only the hash in manifest.json
    # names the one build that was released.
    if ! python3 "$SCRIPT_DIR/update_manifest.py" --check-firmware; then
        echo -e "${RED}firmware.bin and manifest.json disagree. Aborting deploy.${NC}"
        exit 1
    fi
fi

# --- Shipped bytes ---
# Firmware from 4.2.18 on installs a file only if it has exactly the file_sha256
# and file_size the signed manifest lists. A .gz rebuilt after the manifest would
# be rejected by every such device.
echo -e "\n${YELLOW}--- Files match manifest ---${NC}"
if ! python3 "$SCRIPT_DIR/update_manifest.py" --check-shipped; then
    echo -e "${RED}Files to upload and manifest.json disagree. Aborting deploy.${NC}"
    exit 1
fi

# --- Game quality gates (skip with --skip-test) ---
if [[ "${1:-}" != "--skip-test" ]]; then
    echo -e "\n${YELLOW}--- Static game checks ---${NC}"
    python3 "$SCRIPT_DIR/test-game.py" --all || {
        echo -e "${RED}Static checks failed. Aborting deploy.${NC}"
        exit 1
    }

    # test-game.py reads source text; it opens no browser. CLAUDE.md defines the
    # gate as behavioural (start → play → win → new game → no state leak, undo to
    # empty does not crash), and that suite lives in tests/e2e. Running only the
    # static half meant a game that throws on first click, leaks state across
    # newGame() or strands the cursor deployed cleanly to the patient.
    E2E_DIR="$PROJECT_DIR/tests/e2e"
    if [[ -d "$E2E_DIR/node_modules" ]]; then
        echo -e "\n${YELLOW}--- Behavioural game tests (Playwright) ---${NC}"
        # test:local, not the whole suite: six specs (api, ota-files, portal,
        # resilience, updates, websocket) need a live ESP32 and would make every
        # deploy fail here. Run those separately with ESP32_URL set.
        (cd "$E2E_DIR" && npm run --silent test:local) || {
            echo -e "${RED}Behavioural tests failed. Aborting deploy.${NC}"
            exit 1
        }
    else
        # Fail loudly rather than skipping the behavioural gate in silence.
        echo -e "${RED}ERROR: $E2E_DIR/node_modules missing — the behavioural"
        echo -e "       game tests cannot run. Install them (cd tests/e2e && npm ci)"
        echo -e "       or deploy with --skip-test if you accept static checks only.${NC}"
        exit 1
    fi
fi

# --- Sign ---
# Detached signatures. From 4.2.18 on the firmware requires them for
# manifest.json and settings.json on every fetch, and checks all other files
# against the hashes in the signed manifest. 4.2.17 still needs the per-file
# .sig whenever its certificate check fails. Without them devices accept nothing.
echo -e "\n${YELLOW}--- Signing OTA payloads ---${NC}"
python3 "$SCRIPT_DIR/sign_ota.py" "$MANIFEST" || exit 1
python3 "$SCRIPT_DIR/sign_ota.py" "$REMOTE_SETTINGS" || exit 1
while read -r fname; do
    if [[ "$fname" == www/* ]]; then
        src="$PROJECT_DIR/firmware/arduino/data/www/$(basename "$fname")"
    else
        src="$PROJECT_DIR/$fname"
    fi
    python3 "$SCRIPT_DIR/sign_ota.py" "$src" || exit 1
done < <(MANIFEST="$MANIFEST" python3 -c "
import json, os
m = json.load(open(os.environ['MANIFEST']))
for name in m['files']:
    print(name)
")

# --- Deploy ---
# Every upload sets the server mode itself (--chmod=F644). rsync -a copies the
# local mode, so a firmware.bin kept at 600 went up as 600 and Caddy answered
# 403 while the new manifest was already live (2026-11-01).
#
# --mkpath creates missing directories on the server. The new server allows
# rsync only, no ssh command, so `ssh host mkdir -p` is not available there.
#
# The destination is always a directory: the new server's rsync resolves a
# destination that names a file through /proc/self/fd/N and then may not
# replace it ("could not make way for new regular file"). A directory keeps the
# local name, so every published name must equal its source's file name.
_upload() {  # <source file> <path below the OTA directory>
    if [[ "$(basename "$1")" != "$(basename "$2")" ]]; then
        echo -e "${RED}ERROR: $1 would be published as $2; the names must match.${NC}"
        exit 1
    fi
    local dest="$REMOTE_OTA"
    [[ "$2" == */* ]] && dest="$REMOTE_OTA/${2%/*}"
    rsync -avz --mkpath --chmod=D755,F644 -e "$RSYNC_SSH" "$1" "$dest/"
}

# Files first, manifest last. The manifest used to go up before the files it
# points at, leaving a window as long as a 1.3 MB firmware upload in which a
# device polling for updates saw the new version numbers but downloaded the
# PREVIOUS deploy's content — HTTP 200 with stale bytes, not a 404. updater.cpp
# only withholds the version bump on a failed transfer, so a successful download
# of stale content is recorded as the new version and that content is then
# pinned forever. Publishing the manifest last makes the window harmless: the
# device simply sees the old manifest and tries again later.
_deploy_to() {
    echo -e "\n${YELLOW}--- Deploying to $REMOTE_OTA ---${NC}"
    local fname src
    while read -r fname; do
        if [[ "$fname" == www/* ]]; then
            # Ship the TRACKED, freshness-checked archive (firmware/arduino/data/www/),
            # not the gitignored games/*.gz build intermediate. check-games.sh verifies
            # exactly this copy against the source, so what is gated is what is shipped;
            # uploadfs bundles the same file. Previously deploy uploaded games/*.gz,
            # which nothing gated — a stale one would be pinned onto the device forever.
            src="$PROJECT_DIR/firmware/arduino/data/www/$(basename "$fname")"
        else
            src="$PROJECT_DIR/$fname"
        fi
        if [[ ! -f "$src" ]]; then
            echo -e "${RED}ERROR: $src missing — run tools/check-games.sh${NC}"
            exit 1
        fi
        _upload "$src" "$fname"
        _upload "$src.sig" "$fname.sig"
    done < <(MANIFEST="$MANIFEST" python3 -c "
import json, os
m = json.load(open(os.environ['MANIFEST']))
for name in m['files']:
    print(name)
")

    # Not in the manifest: devices fetch it by its fixed name.
    _upload "$REMOTE_SETTINGS.sig" settings.json.sig
    _upload "$REMOTE_SETTINGS" settings.json

    # Manifest last — it is what makes the new versions visible to devices.
    _upload "$MANIFEST" manifest.json
    _upload "$MANIFEST.sig" manifest.json.sig
}

# Reference for the outside monitor (tools/ota_soll.py). The marker says the
# public files are changing; it goes only once the new reference is written, so
# a deploy that fails half way leaves it behind and the monitor reports that.
OTA_SOLL_FILE="${OTA_SOLL_FILE:-$HOME/data/mundmaus/ota-soll.json}"
OTA_SOLL_MARKER="${OTA_SOLL_FILE%.json}.laeuft"
date -Iseconds > "$OTA_SOLL_MARKER"

for target in "${DEPLOY_TARGETS[@]}"; do
    REMOTE_OTA="${target%%|*}/ota"
    RSYNC_SSH="${target#*|}"
    _deploy_to
done

# --- Verify ---
#
# The old check fetched the remote manifest, printed how many files it lists and
# declared "Verify OK". It never compared that against the local manifest, never
# looked at a version, and — the case that actually matters — never requested a
# single one of the files the manifest points at. The failure mode of a partial
# upload is precisely a reachable manifest with missing or stale payloads, which
# it was blind to; on failure it printed a yellow warning and still exited 0.
echo -e "\n${YELLOW}--- Verifying ---${NC}"

REMOTE_MANIFEST="$(mktemp)"
trap 'rm -f "$REMOTE_MANIFEST"' EXIT

if ! curl -sf "$OTA_URL/manifest.json" -o "$REMOTE_MANIFEST"; then
    echo -e "${RED}ERROR: cannot fetch $OTA_URL/manifest.json after deploying.${NC}"
    exit 1
fi

# The published manifest must be byte-identical to the one we just uploaded.
if ! cmp -s "$MANIFEST" "$REMOTE_MANIFEST"; then
    echo -e "${RED}ERROR: the published manifest differs from the local one.${NC}"
    echo    "       A stale copy is being served, or the upload was partial."
    diff <(python3 -m json.tool "$MANIFEST") \
         <(python3 -m json.tool "$REMOTE_MANIFEST") | head -20 || true
    exit 1
fi
echo -e "  ${GREEN}manifest matches local${NC}"
if ! curl -sfI "$OTA_URL/manifest.json.sig" > /dev/null; then
    echo -e "${RED}ERROR: manifest.json.sig is not retrievable.${NC}"
    exit 1
fi
echo -e "  ${GREEN}manifest.json.sig present${NC}"
if ! curl -sfI "$OTA_URL/settings.json.sig" > /dev/null; then
    echo -e "${RED}ERROR: settings.json.sig is not retrievable.${NC}"
    exit 1
fi
echo -e "  ${GREEN}settings.json.sig present${NC}"

# Every file the manifest points at must actually be retrievable.
MISSING=0
while read -r fname; do
    if curl -sfI "$OTA_URL/$fname" > /dev/null && curl -sfI "$OTA_URL/$fname.sig" > /dev/null; then
        echo -e "  ${GREEN}ok${NC}   $fname"
    else
        echo -e "  ${RED}FEHLT${NC} $fname"
        MISSING=$((MISSING + 1))
    fi
done < <(MANIFEST="$MANIFEST" python3 -c "
import json, os
m = json.load(open(os.environ['MANIFEST']))
for name in m['files']:
    print(name)
")

if [[ "$MISSING" -gt 0 ]]; then
    echo -e "${RED}ERROR: $MISSING file(s) in the manifest are not retrievable.${NC}"
    echo    "       Devices would record the new version against a failed download."
    exit 1
fi

echo -e "\n${YELLOW}--- Reference for the monitor ---${NC}"
python3 "$SCRIPT_DIR/ota_soll.py" schreiben "$OTA_SOLL_FILE"
rm -f "$OTA_SOLL_MARKER"

echo -e "\n${GREEN}=== OTA Deploy complete ===${NC}"
echo "  URL: $OTA_URL/manifest.json"

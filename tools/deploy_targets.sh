# Sourced by deploy-ota.sh and deploy-website.sh: fills DEPLOY_TARGETS with the
# servers that serve mundmaus.de. They live outside the repo, one per line:
#   <rsync destination of the web root>|<ssh command for rsync -e>
# e.g.  example-host:/srv/mundmaus|ssh
# Lines starting with # are ignored. The OTA files go to <web root>/ota. While
# the site moves between servers, list both, so every deploy reaches each.
# Each server must publish through a staging area that answers FERTIG with
# ERGEBNIS (vorraum.sh); a plain web root would serve FERTIG and never answer.
DEPLOY_TARGETS_FILE="${DEPLOY_TARGETS_FILE:-$HOME/data/mundmaus/deploy-ziele.txt}"
DEPLOY_TARGETS=()
if [[ -f "$DEPLOY_TARGETS_FILE" ]]; then
    while IFS= read -r line; do
        [[ -z "$line" || "$line" == \#* ]] && continue
        if [[ "$line" != *"|"* ]]; then
            echo "ERROR: $DEPLOY_TARGETS_FILE: line without '|': $line" >&2
            exit 1
        fi
        DEPLOY_TARGETS+=("$line")
    done < "$DEPLOY_TARGETS_FILE"
fi
if [[ ${#DEPLOY_TARGETS[@]} -eq 0 ]]; then
    echo "ERROR: no deploy target in $DEPLOY_TARGETS_FILE" >&2
    exit 1
fi

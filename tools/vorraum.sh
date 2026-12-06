# Sourced by deploy-ota.sh and deploy-website.sh.
#
# The publishing server receives every upload in a staging area and publishes
# nothing until a file FERTIG appears in its root. It then checks the whole tree
# (for ota/: a valid .sig for every file, size and sha256 for every manifest
# entry), publishes it in one step or leaves the site as it was, and writes
# ERGEBNIS:
#   kennung=<content of FERTIG>
#   zeit=<ISO time>
#   status=ok|abgelehnt|fehler
#   befunde=<n>, then one line per finding
# The staging area keeps its last state, so a rejected ota/ also holds back
# every later website deploy until a good OTA deploy replaces it.

VORRAUM_WARTEN="${VORRAUM_WARTEN:-600}"  # seconds to wait for ERGEBNIS
VORRAUM_TAKT="${VORRAUM_TAKT:-2}"        # seconds between two looks

# vorraum_fertig <rsync destination of the root> <ssh command> <what>
# Places FERTIG and waits for the ERGEBNIS that names it. Exit 0 only when the
# server reports the tree as published.
vorraum_fertig() (
    root="$1" ssh="$2"
    # The kennung tells this deploy's ERGEBNIS from an earlier one, which stays
    # in place until the next. The server keeps 64 characters of A-Za-z0-9._:+-
    kennung="mundmaus-$3-$(date -u +%Y%m%dT%H%M%SZ)-$(od -An -N4 -tx1 /dev/urandom | tr -d ' \n')"
    dir="$(mktemp -d)"
    trap 'rm -rf "$dir"' EXIT
    mkdir "$dir/aus" "$dir/ein"
    echo "$kennung" > "$dir/aus/FERTIG"

    echo "--- Publishing on ${root%%:*} ($kennung) ---"
    # A directory as destination: the server's rsync may not replace a file it names.
    if ! rsync -t --chmod=F644 -e "$ssh" "$dir/aus/FERTIG" "$root/"; then
        echo "ERROR: could not place FERTIG; the site is unchanged."
        exit 1
    fi

    start=$SECONDS
    while (( SECONDS - start < VORRAUM_WARTEN )); do
        sleep "$VORRAUM_TAKT"
        rm -f "$dir/ein/ERGEBNIS"
        # Missing until the server has answered once; any error here only means "not yet".
        rsync -q -e "$ssh" "$root/ERGEBNIS" "$dir/ein/" 2>/dev/null || continue
        [[ "$(sed -n 's/^kennung=//p' "$dir/ein/ERGEBNIS")" == "$kennung" ]] || continue
        if [[ "$(sed -n 's/^status=//p' "$dir/ein/ERGEBNIS")" == ok ]]; then
            echo "  published"
            exit 0
        fi
        echo "ERROR: the server did not publish; the site keeps its previous state."
        sed 's/^/  /' "$dir/ein/ERGEBNIS"
        exit 1
    done
    echo "ERROR: no ERGEBNIS for $kennung after ${VORRAUM_WARTEN}s."
    echo "       The site is unchanged until the server publishes; FERTIG may still be pending."
    exit 1
)

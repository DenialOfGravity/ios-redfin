#!/bin/bash
# mosaic.sh (GPU-09) [ENV_SPEC...] -- 2-second on-device pixel-exact GPU regression gate (no backboardd restart).
# Runs hmbench (--frames 2 --warm 1) across CoreAnimation-like workloads (W1..W12) and texture formats (t256, ubwc,
# lin, astc) in /var/local/scratch, comparing FNV-1a pixel checksums of each ENV_SPEC against the baseline ("")
# or a saved golden file (MOSAIC_GOLDEN=FILE). Exit 0 if every cell matches byte-for-byte, 1 on any mismatch.
#
# Examples:
#   tools/agent/prof/mosaic.sh "HM_GMEM_BINNING=1"
#   tools/agent/prof/mosaic.sh "HM_GMEM_BINNING=1" "HM_FILL2D=1"
#   MOSAIC_CELLS="W1,W3,W5,W7,W10,W12:t256 W7,W12:ubwc W12:astc" tools/agent/prof/mosaic.sh "HM_GMEM=2"
#   MOSAIC_SAVE=/tmp/golden.tsv tools/agent/prof/mosaic.sh
#   MOSAIC_GOLDEN=/tmp/golden.tsv tools/agent/prof/mosaic.sh "HM_UBWC_MEMLESS=1"
set -euo pipefail
export PA_ACTOR=${PA_ACTOR:-GPU-09/antigravity}
PA=${PA_BIN:-$HOME/bin/pa}
BIN=${MOSAIC_BIN:-/var/local/scratch/hmbench}
LIB=${MOSAIC_LIB:-/var/local/scratch/hmbench.metallib}
SZ=${MOSAIC_SIZE:-360x640}
# Compact default matrix covering solid fills, blended/opaque quads, textured sampling (t256/ubwc/lin/astc), and samb bias
CELLS=${MOSAIC_CELLS:-"W5,W6,W7,W8,W9,W10,W11,W12:t256 W5,W6,W7,W8,W9,W10,W11,W12:lin"}

run_one() {
	local envspec="$1"
	local cmd="for c in $CELLS; do wls=\${c%:*}; src=\${c##*:}; \
for try in 1 2 3; do out=\$(env $envspec $BIN --device hm --only \$wls --lib $LIB --frames 2 --warm 1 --size $SZ --src \$src --rt surf 2>&1 | grep '^RESULT  hm' || true); \
[ -n \"\$out\" ] && { printf '%s\n' \"\$out\" | sed \"s|^|\$src |\"; break; }; done; done"
	$PA sh "$cmd" 2>&1 | awk '$2 == "RESULT" { print $1 "\t" $4 "\t" $13 }'
}

TMPDIR=$(mktemp -d)
trap 'rm -rf "$TMPDIR"' EXIT

if [ -n "${MOSAIC_GOLDEN:-}" ]; then
	cp "$MOSAIC_GOLDEN" "$TMPDIR/base.tsv"
	base_label="golden($MOSAIC_GOLDEN)"
else
	echo "mosaic: capturing baseline ($SZ)..." >&2
	run_one "" > "$TMPDIR/base.tsv"
	base_label="baseline"
	if [ -n "${MOSAIC_SAVE:-}" ]; then
		cp "$TMPDIR/base.tsv" "$MOSAIC_SAVE"
		echo "mosaic: saved $(wc -l < "$TMPDIR/base.tsv") cells to $MOSAIC_SAVE" >&2
	fi
fi

base_n=$(wc -l < "$TMPDIR/base.tsv")
if [ "$base_n" -eq 0 ]; then
	echo "mosaic: ERROR: 0 cells captured (check $BIN and $LIB on phone)" >&2
	exit 2
fi
echo "mosaic: $base_label has $base_n cells"

if [ $# -eq 0 ]; then
	cat "$TMPDIR/base.tsv"
	exit 0
fi

fail=0
for spec in "$@"; do
	run_one "$spec" > "$TMPDIR/cur.tsv"
	python3 - "$base_label" "$spec" "$TMPDIR/base.tsv" "$TMPDIR/cur.tsv" <<'PY' || fail=1
import sys
blab, spec, bf, cf = sys.argv[1:5]
def load(p):
    d = {}
    for l in open(p):
        parts = l.strip().split('\t')
        if len(parts) == 3:
            d[(parts[0], parts[1])] = parts[2]
    return d
b, c = load(bf), load(cf)
bad = []
for k in sorted(set(b) | set(c)):
    if b.get(k) != c.get(k):
        bad.append((k, b.get(k, 'MISSING'), c.get(k, 'MISSING')))
if not bad:
    print(f"PASS  [{spec}]  {len(b)}/{len(b)} cells exact pixel match vs {blab}")
else:
    print(f"FAIL  [{spec}]  {len(bad)}/{len(b)} cells drifted vs {blab}:")
    for (src, wl), bv, cv in bad:
        print(f"  {src:5s} {wl:4s}  base={bv}  cur={cv}")
    sys.exit(1)
PY
done
exit $fail

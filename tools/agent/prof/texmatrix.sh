#!/bin/bash
# texmatrix.sh (GPU-05) [WL,..] [ENV..] -- hmbench5 (hmbench with --src/--rt/--size) over the source-texture kinds and
# render targets CoreAnimation uses, at its display pass size (1125x2436); one RESULT line per cell -> stdout:
#   cell  wl  gpu_ms/frame(mean)  ms/layer  checksum-head
# Needs hmbench5 + hmbench.metallib in /var/local/scratch (pa files put). ENV: extra assignments for every run (HM_GMEM=2).
# e.g. texmatrix.sh W12,W11            texmatrix.sh W12 HM_GMEM=2
export PA_ACTOR=${PA_ACTOR:-GPU-05/claude}
WL=${1:-W12}; shift
EXTRA="$*"
SZ=${SZ:-1125x2436}
CELLS=${CELLS:-"t256:surf ubwc:surf lin:surf buf:surf astc:surf lin:1326x1160:surf ubwc:1326x1160:surf ubwc:priv0 ubwc:priv1 astc:priv1 lin:priv1"}
cmd="cd /var/local/scratch; for c in $CELLS; do rt=\${c##*:}; s=\${c%:*}; e=''; r=surf; case \$rt in priv0) r=priv; e='HM_UBWC_RT=0';; priv1) r=priv; e='HM_UBWC_RT=1';; esac; \
env \$e $EXTRA ./hmbench5 --device hm --only $WL --lib /var/local/scratch/hmbench.metallib --frames ${FRAMES:-60} --warm 10 --size $SZ --src \$s --rt \$r 2>&1 | \
grep -E '^RESULT  hm|^hmbench: (no |--)' | sed \"s|^|\$c |\"; done"
~/bin/pa sh "$cmd" 2>&1 | awk '$2 == "RESULT" { split($10, g, "/"); printf "%-22s %-4s gpu %6.2f ms  %5.2f ms/layer  %s\n", $1, $4, g[1], g[1] / ($5 > 0 ? $5 : 1), $13; next } { print }'

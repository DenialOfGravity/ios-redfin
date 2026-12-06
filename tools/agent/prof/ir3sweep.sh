#!/bin/bash
# ir3sweep.sh (GPU-09) [IR3SWEEP_ARGS...] -- build (if needed) and run ir3sweep on WSL against the local hmesa
# host build, targeting Adreno 620 (0x06020000) by default with zero phone interaction.
#
# Examples:
#   tools/agent/prof/ir3sweep.sh /mnt/d/ClaudeProjects/iOS_Pixel5/research/ca-metallib/default.metallib
#   tools/agent/prof/ir3sweep.sh --tsv default.metallib > /tmp/base.tsv
#   tools/agent/prof/ir3sweep.sh -f fixed_frag default.metallib
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../../.." && pwd)
UP="$REPO/phone/hmetal/upstream"
M=${HMESA_DIR:-$HOME/redfin-build/work/hmesa/mesa}
MESA_SRC=${MESA_SRC:-$M/src-host/mesa-25.0.7}
MESA_BUILD=${MESA_BUILD:-$M/build-host}
BIN=${IR3SWEEP_BIN:-/tmp/ir3sweep-a620}

[ -f "$MESA_BUILD/src/compiler/air/libair.a" ] || {
	echo "ir3sweep.sh: missing host hmesa build at $MESA_BUILD (run: pa build hmesa <branch>)" >&2
	exit 1
}

need_build=0
[ -x "$BIN" ] || need_build=1
if [ "$need_build" -eq 0 ]; then
	for dep in "$HERE/ir3sweep.cpp" "$UP/src/compiler.cpp" "$UP/src/metallib.cpp" "$MESA_BUILD/src/compiler/air/libair.a"; do
		[ "$dep" -nt "$BIN" ] && need_build=1
	done
fi

if [ "$need_build" -eq 1 ]; then
	echo "ir3sweep.sh: building $BIN against $MESA_BUILD ..." >&2
	DEFS=$(grep -m1 -A4 '^build src/freedreno/ir3/libfreedreno_ir3.a.p/ir3.c.o:' "$MESA_BUILD/build.ninja" \
		| grep -m1 ' ARGS = ' | tr ' ' '\n' | grep '^-D' | tr '\n' ' ')
	INCS="-isystem $MESA_SRC/include -isystem $MESA_SRC/src -isystem $MESA_SRC/src/compiler \
		-isystem $MESA_SRC/src/compiler/nir -isystem $MESA_SRC/src/compiler/air \
		-isystem $MESA_SRC/src/freedreno -isystem $MESA_SRC/src/freedreno/ir3 \
		-isystem $MESA_SRC/src/freedreno/common -isystem $MESA_SRC/src/freedreno/isa \
		-isystem $MESA_BUILD/src -isystem $MESA_SRC/src/gallium/include -isystem $MESA_BUILD/src/compiler -isystem $MESA_BUILD/src/compiler/nir -isystem $MESA_BUILD/src/freedreno \
		-isystem $MESA_BUILD/src/freedreno/ir3 -isystem $MESA_BUILD/src/freedreno/isa \
		-isystem $MESA_BUILD/src/freedreno/registers -isystem $MESA_BUILD/src/freedreno/common"
	ARCHIVES="$MESA_BUILD/src/compiler/air/libair.a \
		$MESA_BUILD/src/freedreno/ir3/libfreedreno_ir3.a \
		$MESA_BUILD/src/freedreno/common/libfreedreno_common.a \
		$MESA_BUILD/src/freedreno/fdl/libfreedreno_layout.a \
		$MESA_BUILD/src/freedreno/isa/libir3encode.a \
		$MESA_BUILD/src/freedreno/isa/libir3decode.a \
		$MESA_BUILD/src/compiler/nir/libnir.a \
		$MESA_BUILD/src/compiler/libcompiler.a \
		$MESA_BUILD/src/compiler/isaspec/libisaspec.a \
		$MESA_BUILD/src/util/libmesa_util.a \
		$MESA_BUILD/src/util/blake3/libblake3.a \
		$MESA_BUILD/src/util/libmesa_util_sse41.a \
		$MESA_BUILD/src/c11/impl/libmesa_util_c11.a"
	CORE="$UP/src/pm4.cpp $UP/src/gpu.cpp $UP/src/command.cpp $UP/src/compute.cpp \
		$UP/src/texture.cpp $UP/src/render.cpp $UP/src/link.cpp $UP/src/compiler.cpp \
		$UP/src/metallib.cpp $UP/src/c_api.cpp $UP/src/fake_gpu.cpp"
	g++ -std=c++17 -O2 -DHAKIOS_METAL_MESA -I"$UP/include" $DEFS $INCS \
		-o "$BIN" "$HERE/ir3sweep.cpp" $CORE \
		-Wl,--start-group $ARCHIVES -Wl,--end-group -lz -lm -lpthread
fi

exec "$BIN" "$@"

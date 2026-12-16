#!/bin/sh
# Host check of the RELEASE / test-build split of the hot-path wrappers (source/gl_mt.c,
# gl_mt_gen.c, perfthr.c, perfgame.c, perfgame2.c): compiles the five files for both
# configurations with the Vita cross compiler and checks with nm that the measurement-only
# [glt]/[gpu]/[gth] code is compiled out of RELEASE while the test build keeps it and the
# functional draw/upload/simulation paths stay in both.
#
# Needs VITASDK (softfp, see BUILDING.md) and the patched vitaGL headers in
# ${VITAGL_DIR:-lib/vitagl}; no engine .so, game files or device. Nothing is deleted: the output
# folder stays under $TMPDIR. Usage: extras/scripts/release_hotpath_check.sh
set -u
REPO=$(cd "$(dirname "$0")/../.." && pwd)
VGL=${VITAGL_DIR:-$REPO/lib/vitagl}
VITASDK=${VITASDK:?set VITASDK to a softfp VitaSDK}
PATH=$VITASDK/bin:$PATH
export PATH
CC=${CC:-arm-vita-eabi-gcc}
NM=${NM:-arm-vita-eabi-nm}
for tool in "$CC" "$NM"; do
    command -v "$tool" >/dev/null 2>&1 || { echo "missing $tool (set VITASDK or PATH)"; exit 2; }
done
[ -f "$VGL/source/vitaGL.h" ] || { echo "missing $VGL/source/vitaGL.h (VITAGL_DIR: patched vitaGL tree)"; exit 2; }

DIR=$(mktemp -d "${TMPDIR:-/tmp}/release_hotpath_check.XXXXXX") || exit 2
fails=0
ok() { echo "PASS $*"; }
bad() { echo "FAIL $*"; fails=$((fails + 1)); }

# Same flags as CMakeLists.txt for the tested configuration:
#   CMAKE_BUILD_TYPE=Debug + PERF_BUILD=ON (optimised port code) + RELEASE (WARBAND_RELEASE) or not.
COMMON="-c -O2 -std=gnu11 -mfloat-abi=softfp -Wno-deprecated -fno-strict-aliasing -ffp-contract=off
    -fno-fast-math -Werror=implicit-function-declaration -D_GNU_SOURCE -D__POSIX_VISIBLE=999999
    -DNDK_PORT -DUSE_GLSL_SHADERS -DPERF_BUILD -DWARBAND_FILE_LOG -DWARBAND_IO_GATE
    -DDATA_PATH=\"ux0:data/warband/\" -DSO_PATH=\"ux0:data/warband/libMBExpMobile.so\"
    -DFMOD_SO_PATH=\"ux0:data/warband/libfmodex.so\"
    -I$REPO/source -I$REPO/lib -I$VGL/source -I$VITASDK/arm-vita-eabi/include -I$VITASDK/include"
REL="$COMMON -DWARBAND_RELEASE -DWARBAND_BUILD_TAG=\"release\" -DWARBAND_VERSION=\"01.00\""
TST="$COMMON -DWARBAND_BUILD_TAG=\"fast\""

echo "== compile (release and test build)"
for f in gl_mt gl_mt_gen perfthr perfgame perfgame2; do
    $CC $REL "$REPO/source/$f.c" -o "$DIR/${f}_rel.o" || { echo "compile failed: $f release"; exit 2; }
    $CC $TST "$REPO/source/$f.c" -o "$DIR/${f}_tst.o" || { echo "compile failed: $f test"; exit 2; }
    ok "compiled $f.c (release, test)"
done

syms() { $NM "$1" | awk '{print $NF}' | sort -u; }
has() { syms "$1" | grep -qx "$2"; }
hasnt() { ! syms "$1" | grep -qx "$2"; }

echo "== 1. gl_mt.c: [gpu]/[glt] statistics are test-build only"
for s in glt gl_mt_take_tri_stats gl_mt_note_shader_source gl_mt_note_program gl_mt_note_attach; do
    has "$DIR/gl_mt_tst.o" "$s" && ok "test build has $s" || bad "test build lost $s"
    hasnt "$DIR/gl_mt_rel.o" "$s" && ok "release omits $s" || bad "release still has $s"
done
for s in gl_mt_skip_empty_swap gl_mt_frame_end gl_mt_take_draws gl_mt_note_upload glUniform1f_mt glDrawElements_mt; do
    has "$DIR/gl_mt_rel.o" "$s" && has "$DIR/gl_mt_tst.o" "$s" && ok "both keep $s" || bad "missing $s"
done

echo "== 2. gl_mt_gen.c: no shader flag scan calls in release"
for s in gl_mt_note_shader_source gl_mt_note_program gl_mt_note_attach; do
    has "$DIR/gl_mt_gen_tst.o" "$s" && ok "test build calls $s" || bad "test build lost call $s"
    hasnt "$DIR/gl_mt_gen_rel.o" "$s" && ok "release omits call $s" || bad "release still calls $s"
done

echo "== 3. perfthr.c: release never takes draw counts"
has "$DIR/perfthr_tst.o" gl_mt_take_draws && ok "test build takes draw counts" || bad "test build lost gl_mt_take_draws"
hasnt "$DIR/perfthr_rel.o" gl_mt_take_draws && ok "release omits draw count call" || bad "release still calls gl_mt_take_draws"
hasnt "$DIR/perfthr_rel.o" gl_mt_perf_line && ok "release omits [glt] line call" || bad "release still calls gl_mt_perf_line"

echo "== 4. perfgame.c: measurement-only render hook and [gth] timers"
has "$DIR/perfgame_tst.o" mmr_hook && ok "perfgame test has mmr_hook" || bad "perfgame test lost mmr_hook"
hasnt "$DIR/perfgame_rel.o" mmr_hook && ok "release omits the Meta_mesh::render probe hook" || bad "release still has mmr_hook"
for s in r3d_hook timer_hook mtick_hook atick_hook ai_hook stick_hook disp_hook; do
    has "$DIR/perfgame_rel.o" "$s" && has "$DIR/perfgame_tst.o" "$s" && ok "perfgame both keep $s" || bad "perfgame missing $s"
done

echo "== 5. perfgame2.c: count-only hooks are test-build only, functional hooks stay"
for s in h_P_TRIG h_P_TICK2 h_P_ADDMESH h_P_SKRENDER; do
    has "$DIR/perfgame2_tst.o" "$s" && ok "perfgame2 test has $s" || bad "perfgame2 test lost $s"
    hasnt "$DIR/perfgame2_rel.o" "$s" && ok "release omits $s" || bad "release still has $s"
done
for s in h_P_STRIG h_P_RUNAUX h_P_SRENDER h_P_M2M sfd_h tac_h def_h skt_h psys_h perfgame2_patch; do
    has "$DIR/perfgame2_rel.o" "$s" && has "$DIR/perfgame2_tst.o" "$s" && ok "perfgame2 both keep $s" || bad "perfgame2 missing $s"
done

echo "objects: $DIR"
[ "$fails" = 0 ] && echo "ALL PASS" || echo "$fails FAILED"
[ "$fails" = 0 ]

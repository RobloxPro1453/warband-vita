#!/bin/bash
# Host test suite of the installer step "glslpack" (source/install/glslpack.c + obbman.c).
# usage: inst_glslpack_test.sh META_DIR MAIN_OBB PATCH_OBB REF_PACK GLSL_DIR OUT_DIR SCRATCH_DIR
#   META_DIR: folder with obbman.txt (make_obbman.py), trailing '/'
#   REF_PACK: today's glslpack.bin (md5 7e521b4e...)
#   GLSL_DIR: patch/GLShadersOptimized of the extracted patch OBB (only for the make_glslpack.py run)
#   OUT_DIR:  test output root (created; every run makes a new folder, nothing is deleted)
# Reads the inputs only. Heavy: run it alone.
set -u
META=$1 MAIN=$2 PATCH=$3 REF=$4 GLSL=$5 OUT=$6 SCR=$7
REPO=$(cd "$(dirname "$0")/../.." && pwd)
BIN=$SCR/inst_glslpack_test
REF_MD5=7e521b4e18f5071e1ae9c8e6e820c6e9
fails=0
ok() { echo "PASS $*"; }
bad() { echo "FAIL $*"; fails=$((fails + 1)); }
run() { "$BIN" run "$1" "$META" "$MAIN" "$PATCH" "${@:2}"; }

OUT=$OUT/run-$(date +%Y%m%d-%H%M%S)
mkdir -p "$OUT" "$SCR" || exit 2
gcc -O2 -Wall -Wextra -Werror -I"$REPO/source/install" "$REPO/source/install/glslpack.c" "$REPO/source/install/obbman.c" \
    "$REPO/extras/scripts/inst_glslpack_test.c" -lz -o "$BIN" || exit 2

echo "== 0. reference: $(md5sum < "$REF" | cut -d' ' -f1), $(stat -c %s "$REF") B"
[ "$(md5sum < "$REF" | cut -d' ' -f1)" = $REF_MD5 ] && ok "reference md5" || bad "reference md5"

echo "== 1. fresh folder"
D=$OUT/fresh/; mkdir -p "$D"
/usr/bin/time -f "  time: %e s wall, %U s user, %S s sys, %M KB max RSS" "$BIN" run "$D" "$META" "$MAIN" "$PATCH" 2>&1 | sed 's/^/  /' | tee "$SCR/g1.txt"
grep -q '^  rc=0 .*files=520 ' "$SCR/g1.txt" && ok "rc=0, 520 files" || bad "rc/files"
grep -q 'monotone 1' "$SCR/g1.txt" && grep -q 'last \([0-9]*\)/\1 ' "$SCR/g1.txt" && ok "progress monotone, ends at total" || bad "progress"
md5sum "$D/glslpack.bin" | sed 's/^/  /'
cmp "$D/glslpack.bin" "$REF" && ok "glslpack.bin cmp-equal to the reference ($(stat -c %s "$D/glslpack.bin") B)" || bad "differs from the reference"
ls "$D" | grep -q '\.tmp$' && bad ".tmp left" || ok "no .tmp left"
[ "$("$BIN" quick "$D")" = quick=1 ] && ok "quick check: 1" || bad "quick check"

echo "== 2. make_glslpack.py on the extracted folder, and the Vita3K copy"
python3 -I "$REPO/extras/scripts/make_glslpack.py" "$GLSL" "$OUT/py_glslpack.bin" | sed 's/^/  py: /'
cmp "$OUT/py_glslpack.bin" "$D/glslpack.bin" && ok "Python re-run equals the C output" || bad "Python re-run differs"
V3K=${VITA3K_DATA:-$HOME/.local/share/Vita3K/Vita3K/ux0/data/warband}/glslpack.bin
if [ -f "$V3K" ]; then cmp "$V3K" "$D/glslpack.bin" && ok "Vita3K data dir copy equals the C output" || bad "Vita3K copy differs"; fi

echo "== 3. second run: present -> skipped (full CRC32); the reference file itself (an existing install)"
run "$D" | sed 's/^/  /' | tee "$SCR/g3.txt"
grep -q '^  rc=1 ' "$SCR/g3.txt" && ok "rerun skipped" || bad "rerun not skipped"
M=$OUT/existing/; mkdir -p "$M"; cp "$REF" "$M/glslpack.bin"
t1=$(stat -c %Y.%i "$M/glslpack.bin")
run "$M" | sed 's/^/  /' | tee "$SCR/g3b.txt"
grep -q '^  rc=1 ' "$SCR/g3b.txt" && [ "$(stat -c %Y.%i "$M/glslpack.bin")" = "$t1" ] && ok "existing install accepted untouched" || bad "existing install"
"$BIN" run "$M" "$OUT/no-meta/" "$SCR/no-such.obb" "$SCR/no-such.obb" | grep -q '^rc=1 ' && ok "skip needs neither manifest nor OBBs" || bad "skip without OBBs"

echo "== 4. damaged pack (1 byte), truncated pack, stale .tmp, force: rebuilt"
printf 'X' | dd of="$M/glslpack.bin" bs=1 seek=700000 conv=notrunc status=none
[ "$("$BIN" quick "$M")" = quick=1 ] && ok "quick check: 1 (does not read the data, by design)" || bad "quick on damaged"
head -c 777 /dev/urandom > "$M/glslpack.bin.tmp"
run "$M" | sed 's/^/  /' | tee "$SCR/g4.txt"
grep -q '^  rc=0 ' "$SCR/g4.txt" && cmp -s "$M/glslpack.bin" "$REF" && ok "damaged byte: rebuilt, equal" || bad "damaged byte"
ls "$M" | grep -q '\.tmp$' && bad "stale .tmp left" || ok "stale .tmp replaced and gone"
head -c 100000 "$REF" > "$M/glslpack.bin"
[ "$("$BIN" quick "$M")" = quick=0 ] && ok "quick check: 0 on a truncated pack" || bad "quick truncated"
run "$M" | sed 's/^/  /' | tee "$SCR/g4b.txt"
grep -q '^  rc=0 ' "$SCR/g4b.txt" && cmp -s "$M/glslpack.bin" "$REF" && ok "truncated: rebuilt, equal" || bad "truncated"
run "$M" force | sed 's/^/  /' | tee "$SCR/g4c.txt"
grep -q '^  rc=0 ' "$SCR/g4c.txt" && cmp -s "$M/glslpack.bin" "$REF" && ok "force: rebuilt, equal" || bad "force"

echo "== 5. damaged input (manifest CRC of one .glsl changed = OBB byte differs): BADINPUT, old pack kept"
B=$OUT/badcrc/; mkdir -p "$B" "$OUT/meta_bad"
awk '!done && / patch\/GLShadersOptimized\/fs_bumpmap\.glsl$/ { $5 = ($5 == "00000000" ? "00000001" : "00000000"); done = 1 } { print }' \
    "$META/obbman.txt" > "$OUT/meta_bad/obbman.txt"
[ "$(cmp -l "$META/obbman.txt" "$OUT/meta_bad/obbman.txt" | wc -l)" -ge 1 ] || bad "meta_bad not changed"
cp "$REF" "$B/glslpack.bin"; printf 'Y' | dd of="$B/glslpack.bin" bs=1 seek=5000 conv=notrunc status=none; cp "$B/glslpack.bin" "$OUT/badcrc_before.bin"
"$BIN" run "$B" "$OUT/meta_bad/" "$MAIN" "$PATCH" | sed 's/^/  /' | tee "$SCR/g5.txt"
grep -q "^  rc=-4 .*fs_bumpmap.glsl is damaged" "$SCR/g5.txt" && ok "damaged input: INST_E_BADINPUT" || bad "damaged input not caught"
cmp -s "$B/glslpack.bin" "$OUT/badcrc_before.bin" && ok "failed run left the old file in place" || bad "old file changed"
ls "$B" | grep -q '\.tmp$' && bad "failed run left .tmp" || ok "failed run left no .tmp"

echo "== 6. cancel, missing OBB, wrong OBB size, missing manifest, data dir missing"
C=$OUT/cancel/; mkdir -p "$C"
run "$C" cancel | sed 's/^/  /' | tee "$SCR/g6.txt"
grep -q '^  rc=-8 ' "$SCR/g6.txt" && ok "cancel returns INST_E_CANCEL" || bad "cancel"
[ -z "$(ls "$C")" ] && ok "cancel left nothing" || bad "cancel left files"
"$BIN" run "$C" "$META" "$SCR/no-such.obb" "$PATCH" | sed 's/^/  /' | grep -q '^  rc=-3 ' && ok "missing OBB" || bad "missing OBB"
"$BIN" run "$C" "$META" "$PATCH" "$PATCH" | sed 's/^/  /' | grep -q '^  rc=-5 ' && ok "wrong OBB size" || bad "wrong OBB size"
"$BIN" run "$C" "$OUT/no-meta/" "$MAIN" "$PATCH" | sed 's/^/  /' | grep -q '^  rc=-3 ' && ok "missing obbman.txt" || bad "missing obbman.txt"
"$BIN" run "$OUT/no-such-dir/" "$META" "$MAIN" "$PATCH" | sed 's/^/  /' | grep -q '^  rc=-1 .*cannot create' && ok "no data dir: INST_E_IO" || bad "no data dir"
[ -z "$(ls "$C")" ] && ok "error runs left nothing" || bad "error runs left files"

echo "== 7. timing: 10 runs with force (page cache warm), make_glslpack.py once"
for i in 1 2 3 4 5 6 7 8 9 10; do run "$D" force | grep -o '| [0-9.]* s$'; done | tr '\n' ' ' | sed 's/^/  C: /'; echo
for i in 1 2 3; do run "$D" | grep -o '| [0-9.]* s$'; done | tr '\n' ' ' | sed 's/^/  C skip check: /'; echo
/usr/bin/time -f "  Python make_glslpack.py: %e s wall, %M KB max RSS" python3 -I "$REPO/extras/scripts/make_glslpack.py" \
    "$GLSL" "$OUT/py2.bin" > /dev/null

echo "fails=$fails"
exit $((fails != 0))

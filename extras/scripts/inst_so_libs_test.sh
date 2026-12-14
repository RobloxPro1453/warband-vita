#!/bin/bash
# Host test suite of the installer step "so_libs" (source/install/so_libs.c + apkzip.c).
# usage: inst_so_libs_test.sh APK APKVISION_APK OBB_ZIP MAIN_OBB REF_DIR OUT_DIR SCRATCH_DIR
#   REF_DIR:     a folder with today's libMBExpMobile.so and libfmodex.so (reference outputs)
#   OUT_DIR:     test output root (created; the .so files are written into it)
#   SCRATCH_DIR: damaged APK copies and the test binary go here
# Reads the inputs only. Writes under OUT_DIR and SCRATCH_DIR only. Heavy: run it alone.
set -u
APK=$1 VISION=$2 OBBZIP=$3 MAINOBB=$4 REF=$5 OUT=$6 SCR=$7
REPO=$(cd "$(dirname "$0")/../.." && pwd)
BIN=$SCR/inst_so_libs_test
MD5_ENG=f336937dbe85ab4690464c8af8fa54e6
MD5_FMOD=52dfeadb076cbf45300ff7c24e98e8a1
fails=0
ok() { echo "PASS $*"; }
bad() { echo "FAIL $*"; fails=$((fails + 1)); }
# expect <rc> <label> <args...>
expect() {
    local want=$1 label=$2; shift 2
    local line; line=$("$BIN" "$@")
    echo "  $label: $line"
    case "$line" in "rc=$want "*) ok "$label" ;; *) bad "$label (want rc=$want)" ;; esac
}
noleft() { # no .tmp and none of the given files in dir $1
    local d=$1; shift
    local f
    for f in "$d"/*.tmp "$@"; do [ -e "$f" ] && { bad "left behind: $f"; return; }; done
    ok "nothing left in $(basename "$d")"
}
md5of() { md5sum "$1" | cut -d' ' -f1; }

mkdir -p "$OUT" "$SCR" || exit 2
gcc -O2 -Wall -Wextra -Wformat=2 -I"$REPO/source/install" -I"$REPO/lib" \
    "$REPO/source/install/so_libs.c" "$REPO/source/install/apkzip.c" "$REPO/lib/sha1/sha1.c" \
    "$REPO/extras/scripts/inst_so_libs_test.c" -lz -o "$BIN" || exit 2

echo "== 1. original APK, empty output folder"
D=$OUT/fresh; mkdir -p "$D"
expect 0 probe probe "$APK"
/usr/bin/time -f "  time: %e s wall, %M KB max RSS" "$BIN" run "$APK" "$D" && ok run || bad run
[ "$(md5of "$D/libMBExpMobile.so")" = $MD5_ENG ] && ok "engine md5 $MD5_ENG" || bad "engine md5"
[ "$(md5of "$D/libfmodex.so")" = $MD5_FMOD ] && ok "fmod md5 $MD5_FMOD" || bad "fmod md5"
cmp "$D/libMBExpMobile.so" "$REF/libMBExpMobile.so" && ok "engine cmp == reference" || bad "engine cmp"
cmp "$D/libfmodex.so" "$REF/libfmodex.so" && ok "fmod cmp == reference" || bad "fmod cmp"
stat -c '  %n %s B' "$D"/*.so
noleft "$D"

echo "== 2. second run: both present -> skipped, nothing rewritten"
m1=$(stat -c %Y.%i "$D/libMBExpMobile.so" "$D/libfmodex.so" | tr '\n' ' ')
expect 1 rerun run "$APK" "$D"
m2=$(stat -c %Y.%i "$D/libMBExpMobile.so" "$D/libfmodex.so" | tr '\n' ' ')
[ "$m1" = "$m2" ] && ok "files untouched" || bad "files rewritten"
expect 1 "rerun without APK path present (skip needs no APK)" run "$SCR/no-such.apk" "$D"
expect 0 done done "$D"

echo "== 3. reference folder (today's working set) is accepted as is"
expect 0 "done(reference)" done "$REF"

echo "== 4. damaged output (same size, one byte changed) + stale .tmp -> only that file rebuilt"
D=$OUT/repair; mkdir -p "$D"
cp "$OUT/fresh/libMBExpMobile.so" "$OUT/fresh/libfmodex.so" "$D/"
printf 'X' | dd of="$D/libfmodex.so" bs=1 seek=500000 conv=notrunc status=none
head -c 12345 /dev/urandom > "$D/libMBExpMobile.so.tmp"
eng1=$(stat -c %Y.%i "$D/libMBExpMobile.so")
"$BIN" done "$D" | grep -q "rc=-3" && ok "damaged file detected" || bad "damaged file not detected"
expect 0 repair run "$APK" "$D"
[ "$(md5of "$D/libfmodex.so")" = $MD5_FMOD ] && ok "fmod repaired" || bad "fmod not repaired"
[ "$(stat -c %Y.%i "$D/libMBExpMobile.so")" = "$eng1" ] && ok "engine not rewritten" || bad "engine rewritten"
[ -e "$D/libMBExpMobile.so.tmp" ] && echo "  (stale engine .tmp from another run stays: only names this run writes are cleaned)"
expect 0 "force rebuild" run "$APK" "$D" force
[ "$(md5of "$D/libMBExpMobile.so")" = $MD5_ENG ] && ok "engine md5 after force" || bad "engine md5 after force"
noleft "$D"

echo "== 5. wrong inputs are rejected and leave nothing"
D=$OUT/reject; mkdir -p "$D"
expect -6 "APKVISION probe" probe "$VISION"
/usr/bin/time -f "  time: %e s wall, %M KB max RSS" "$BIN" run "$VISION" "$D"
noleft "$D" "$D/libMBExpMobile.so" "$D/libfmodex.so"
expect -4 "zipped OBB (not an APK)" run "$OBBZIP" "$D"
expect -4 "raw OBB (not a zip)" run "$MAINOBB" "$D"
expect -3 "missing file" run "$SCR/no-such.apk" "$D"
head -c 5000000 "$APK" > "$SCR/trunc.apk"
expect -4 "truncated APK (no EOCD)" run "$SCR/trunc.apk" "$D"
# one byte flipped inside the deflate data of libfmodex.so (local header at 2479815)
cp "$APK" "$SCR/flip.apk"
printf '\xff' | dd of="$SCR/flip.apk" bs=1 seek=2700000 conv=notrunc status=none
expect -4 "corrupted deflate data" run "$SCR/flip.apk" "$D"
[ "$(md5of "$D/libMBExpMobile.so" 2>/dev/null)" = $MD5_ENG ] && ok "engine (intact in flip.apk) written" || bad "engine missing after flip"
noleft "$D" "$D/libfmodex.so"
python3 -I - "$SCR/fake.apk" <<'EOF'
import sys, zipfile
with zipfile.ZipFile(sys.argv[1], "w", zipfile.ZIP_DEFLATED) as z:
    z.writestr("AndroidManifest.xml", b"\0" * 64)
    z.writestr("lib/armeabi-v7a/libMBExpMobile.so", b"\x7fELF" + b"\0" * 4000)
    z.writestr("lib/armeabi-v7a/libfmodex.so", b"\x7fELF" + b"\0" * 1000)
EOF
D=$OUT/reject2; mkdir -p "$D"
expect -5 "other version (same entry names, other sizes)" run "$SCR/fake.apk" "$D"
noleft "$D" "$D/libMBExpMobile.so" "$D/libfmodex.so"

echo "== 6. cancel from the progress callback"
D=$OUT/cancel; mkdir -p "$D"
expect -8 cancel cancel "$APK" "$D"
noleft "$D" "$D/libMBExpMobile.so" "$D/libfmodex.so"

echo "== 7. timing (5 fresh runs, page cache warm)"
D=$OUT/timing; mkdir -p "$D"
for i in 1 2 3 4 5; do "$BIN" run "$APK" "$D" force | sed 's/^/  /'; done

echo "fails=$fails"
exit $((fails != 0))

#!/bin/bash
# Host test suite of the installer step "sndpack" (source/install/sndpack.c + obbman.c).
# usage: inst_sndpack_test.sh META_DIR MAIN_OBB PATCH_OBB REF_PACK REF_VSND DEV_VSND OUT_DIR SCRATCH_DIR
#   META_DIR: folder with obbman.txt (make_obbman.py), trailing '/'; sndpack.txt is written into it
#   REF_PACK: today's vsnd.pak (md5 ca3400aa...), REF_VSND: today's ffmpeg-made vsnd/ it was made from
#   DEV_VSND: a vsnd/ made by the installer's own vsnd step (same sizes, some bytes differ)
#   OUT_DIR:  test output root (every run makes a new folder, nothing is deleted)
#   SCRATCH_DIR: test binary, main/Sounds + sounds.txt extracted from the OBB for make_sndpack.py
# Reads the inputs only. Heavy: run it alone.
set -u
META=$1 MAIN=$2 PATCH=$3 REF=$4 RV=$5 DV=$6 OUT=$7 SCR=$8
REPO=$(cd "$(dirname "$0")/../.." && pwd)
BIN=$SCR/inst_sndpack_test
fails=0
ok() { echo "PASS $*"; }
bad() { echo "FAIL $*"; fails=$((fails + 1)); }
run() { "$BIN" run "$1" "$META" "$MAIN" "$PATCH" "${@:2}"; }
REFMD5=ca3400aa47dec962e7c51f3f385b8704

OUT=$OUT/run-$(date +%Y%m%d-%H%M%S)
mkdir -p "$OUT" "$SCR" || exit 2
gcc -O2 -Wall -Wextra -Werror -I"$REPO/source/install" "$REPO/source/install/sndpack.c" "$REPO/source/install/obbman.c" \
    "$REPO/extras/scripts/inst_sndpack_test.c" -lz -o "$BIN" || exit 2
X=$SCR/x/
[ -f "$X/sounds.txt" ] || "$BIN" extract "$META" "$MAIN" "$PATCH" "$X" | sed 's/^/  /'

# What io.c sndpak_load would log for this pack with this vsnd/ and the OBB's main/Sounds, plus
# The port's rule: every entry's bytes equal the file the game would read without the pack.
check() {
    python3 -I - "$1" "$2" "$X/Sounds" <<'EOF'
import os, struct, sys
p = open(sys.argv[1], 'rb').read(); V = sys.argv[2]; S = sys.argv[3]
mag, ver, cnt, es, io, do, tot, _ = struct.unpack_from('<4s7I', p, 0)
assert mag == b'WBSP' and ver == 1 and es == 64 and io == 32 and tot == len(p)
vl = {f.lower(): f for f in os.listdir(V) if os.path.isfile(os.path.join(V, f))}
sl = {f.lower(): f for f in os.listdir(S) if os.path.isfile(os.path.join(S, f))}
used = stale = unlisted = bad = 0
for i in range(cnt):
    name, src, size, off, z = struct.unpack_from('<48s4I', p, io + i * es)
    name = name.rstrip(b'\0').decode('latin1'); k = name.lower()
    inv, ins = k in vl, k in sl
    if (src == 0 and not inv) or (src == 1 and (inv or not ins)):
        unlisted += 1; continue
    path = os.path.join(V, vl[k]) if src == 0 else os.path.join(S, sl[k])
    if os.path.getsize(path) != size:
        stale += 1; continue
    if src > 1 or not size or off + size > len(p) or off % 512 or open(path, 'rb').read() != p[off:off + size]:
        bad += 1; continue
    used += 1
print('  [pack] vsnd.pak: ok, %d entries, %d used, %d stale (size differs), %d not listed, %d bad' % (cnt, used, stale, unlisted, bad))
EOF
}
# make_sndpack.py's pack for a vsnd folder (the reference implementation)
pyref() { python3 -I "$REPO/extras/scripts/make_sndpack.py" "$1" "$X/Sounds" "$X/sounds.txt" "$2" | sed 's/^/  py: /'; }

echo "== 1. manifest (metadata only) from the reference pack"
python3 -I "$REPO/extras/scripts/make_sndpack_meta.py" "$REF" "$META/sndpack.txt" | sed 's/^/  /' || bad "make_sndpack_meta"
grep -c '^ent ' "$META/sndpack.txt" | grep -qx 391 && ok "391 rows" || bad "row count"
echo "  sndpack.txt: $(wc -c < "$META/sndpack.txt") B"

echo "== 2. make_sndpack.py on the OBB's main/Sounds + sounds.txt and today's vsnd/ (reference reproducible)"
pyref "$RV" "$OUT/py_ref.pak"
[ "$(md5sum < "$OUT/py_ref.pak" | cut -d' ' -f1)" = $REFMD5 ] && ok "make_sndpack.py re-run: md5 $REFMD5" || bad "python re-run differs"

echo "== 3. fresh folder with today's vsnd/"
D=$OUT/fresh/; mkdir -p "$D/vsnd"; cp "$RV"/* "$D/vsnd/"
/usr/bin/time -f "  time: %e s wall, %U s user, %S s sys, %M KB max RSS" "$BIN" run "$D" "$META" "$MAIN" "$PATCH" | sed 's/^/  /' | tee "$SCR/r3.txt"
grep -q '^  rc=0 ' "$SCR/r3.txt" && ok "rc=0" || bad "rc"
grep -q 'entries=391 vsnd=379 obb=12 txt=357/366 not_packed=9 ' "$SCR/r3.txt" && ok "391 entries: 379 vsnd + 12 main/Sounds, 357 in sounds.txt order, 9 not packed" || bad "counts"
grep -q 'expect_known 1 ' "$SCR/r3.txt" && ok "every row matched, pack CRC32 checked against the manifest" || bad "expect_known"
md5sum "$D/vsnd.pak" "$REF" | sed 's/^/  /'
cmp "$D/vsnd.pak" "$REF" && ok "vsnd.pak cmp-equal to the reference ($(stat -c %s "$D/vsnd.pak") B)" || bad "differs from the reference"
check "$D/vsnd.pak" "$D/vsnd" | tee "$SCR/c3.txt"
grep -q '391 entries, 391 used, 0 stale (size differs), 0 not listed, 0 bad' "$SCR/c3.txt" && ok "device check: 391 used, 0 stale" || bad "device check"
ls "$D" | grep -q '\.tmp$' && bad ".tmp left" || ok "no .tmp left"

echo "== 4. second run keeps it (identical), quick check"
t1=$(stat -c %Y.%i "$D/vsnd.pak")
/usr/bin/time -f "  time: %e s wall, %M KB max RSS" "$BIN" run "$D" "$META" "$MAIN" "$PATCH" | sed 's/^/  /' | tee "$SCR/r4.txt"
grep -q '^  rc=1 ' "$SCR/r4.txt" && ok "INST_SKIPPED" || bad "not skipped"
[ "$(stat -c %Y.%i "$D/vsnd.pak")" = "$t1" ] && ok "pack untouched" || bad "pack rewritten"
"$BIN" quick "$D" "$META" | grep -q 'quick=1' && ok "quick=1" || bad "quick"

echo "== 5. force"
run "$D" force | sed 's/^/  /' | tee "$SCR/r5.txt"
grep -q '^  rc=0 ' "$SCR/r5.txt" && cmp -s "$D/vsnd.pak" "$REF" && ok "force rewrites the same bytes" || bad "force"

echo "== 6. vsnd/ made by the installer's vsnd step (device case: same sizes, $(for f in "$RV"/*; do cmp -s "$f" "$DV/$(basename "$f")" || echo x; done | wc -l) files differ)"
E=$OUT/devvsnd/; mkdir -p "$E/vsnd"; cp "$DV"/* "$E/vsnd/"
pyref "$E/vsnd" "$OUT/py_dev.pak"
run "$E" | sed 's/^/  /' | tee "$SCR/r6.txt"
grep -q '^  rc=0 ' "$SCR/r6.txt" && ok "rc=0" || bad "rc"
grep -q 'matched 391 .*expect_known 0 ' "$SCR/r6.txt" && ok "index equals the manifest rows, data differs (expect_known 0)" || bad "matched/expect"
cmp "$E/vsnd.pak" "$OUT/py_dev.pak" && ok "cmp-equal to make_sndpack.py on the same vsnd/" || bad "differs from python"
check "$E/vsnd.pak" "$E/vsnd" | tee "$SCR/c6.txt"
grep -q '391 used, 0 stale (size differs), 0 not listed, 0 bad' "$SCR/c6.txt" && ok "device check: 391 used" || bad "device check"
"$BIN" quick "$E" "$META" | grep -q 'quick=1' && ok "quick=1 (same index)" || bad "quick"
echo "  -- the reference pack over this vsnd/ (an old pack after the vsnd step re-ran) is not kept"
cp "$REF" "$E/vsnd.pak"
run "$E" | sed 's/^/  /' | tee "$SCR/r6b.txt"
grep -q '^  rc=0 ' "$SCR/r6b.txt" && cmp -s "$E/vsnd.pak" "$OUT/py_dev.pak" && ok "rebuilt to match vsnd/" || bad "old pack kept"

echo "== 7. odd vsnd/: one empty file, one missing, one extra name, a leftover .tmp"
G=$OUT/odd/; mkdir -p "$G/vsnd" "$OUT/odd_py/vsnd"; cp "$RV"/* "$G/vsnd/"
mv "$G/vsnd/punch_1.ogg" "$G/punch_1.ogg.aside"
: > "$G/vsnd/s_hide.ogg"
head -c 1000 "$RV/drum_3.ogg" > "$G/vsnd/zz_extra.ogg"
cp "$G/vsnd/"* "$OUT/odd_py/vsnd/"
head -c 777 "$RV/drum_3.ogg" > "$G/vsnd/arena_loop2.ogg.tmp"
pyref "$OUT/odd_py/vsnd" "$OUT/py_odd.pak"
run "$G" | sed 's/^/  /' | tee "$SCR/r7.txt"
grep -q 'empty=1 tmp=1 ' "$SCR/r7.txt" && ok "1 empty, 1 .tmp skipped" || bad "odd counts"
cmp "$G/vsnd.pak" "$OUT/py_odd.pak" && ok "cmp-equal to make_sndpack.py (without the .tmp)" || bad "differs from python"
check "$G/vsnd.pak" "$G/vsnd" | sed 's/^/  /'

echo "== 8. damaged existing pack"
H=$OUT/damage/; mkdir -p "$H/vsnd"; cp "$RV"/* "$H/vsnd/"
cp "$REF" "$H/vsnd.pak"
printf 'X' | dd of="$H/vsnd.pak" bs=1 seek=3000000 conv=notrunc status=none
"$BIN" quick "$H" "$META" | grep -q 'quick=1' && ok "quick=1 (does not read data)" || bad "quick"
run "$H" | sed 's/^/  /' | tee "$SCR/r8.txt"
grep -q '^  rc=0 ' "$SCR/r8.txt" && cmp -s "$H/vsnd.pak" "$REF" && ok "1 flipped data byte: rebuilt" || bad "flipped byte"
head -c 5000000 "$REF" > "$H/vsnd.pak"
"$BIN" quick "$H" "$META" | grep -q 'quick=0' && ok "truncated: quick=0" || bad "quick truncated"
run "$H" | sed 's/^/  /' | tee "$SCR/r8b.txt"
grep -q '^  rc=0 ' "$SCR/r8b.txt" && cmp -s "$H/vsnd.pak" "$REF" && ok "truncated: rebuilt" || bad "truncated"
printf 'Y' | dd of="$H/vsnd.pak" bs=1 seek=100 conv=notrunc status=none
"$BIN" quick "$H" "$META" | grep -q 'quick=0' && ok "index byte changed: quick=0" || bad "quick index"

echo "== 9. cancel, missing OBB, wrong OBB size, missing manifest"
C=$OUT/cancel/; mkdir -p "$C/vsnd"; cp "$RV"/* "$C/vsnd/"
run "$C" cancel | sed 's/^/  /' | tee "$SCR/r9.txt"
grep -q 'rc=-8' "$SCR/r9.txt" && ok "cancel returns INST_E_CANCEL" || bad "cancel"
ls "$C" | grep -q 'vsnd.pak' && bad "cancel left a pack or .tmp" || ok "cancel left nothing"
"$BIN" run "$C" "$META" "$SCR/no-such.obb" "$PATCH" | sed 's/^/  /' | tee "$SCR/r9b.txt"
grep -q 'rc=-3' "$SCR/r9b.txt" && ok "missing OBB" || bad "missing OBB"
"$BIN" run "$C" "$META" "$PATCH" "$PATCH" | sed 's/^/  /' | tee "$SCR/r9c.txt"
grep -q 'rc=-5' "$SCR/r9c.txt" && ok "wrong OBB size" || bad "wrong OBB size"
mkdir -p "$OUT/nometa"; cp "$META/obbman.txt" "$OUT/nometa/"
"$BIN" run "$C" "$OUT/nometa/" "$MAIN" "$PATCH" | sed 's/^/  /' | tee "$SCR/r9d.txt"
grep -q 'rc=-3' "$SCR/r9d.txt" && ok "missing sndpack.txt" || bad "missing manifest"
N=$OUT/novsnd/; mkdir -p "$N"
run "$N" | sed 's/^/  /' | tee "$SCR/r9e.txt"
grep -q 'rc=-3' "$SCR/r9e.txt" && ! ls "$N" | grep -q vsnd.pak && ok "no vsnd/: INST_E_MISSING, no pack" || bad "no vsnd/"

echo "== 10. timing (5 runs each, warm cache)"
for i in 1 2 3 4 5; do run "$D" force; done | grep -o '| [0-9.]* s$' | tr '\n' ' ' | sed 's/^/  write: /'; echo
for i in 1 2 3 4 5; do run "$D"; done | grep -o '| [0-9.]* s$' | tr '\n' ' ' | sed 's/^/  skip check: /'; echo

echo "fails=$fails"
exit $((fails != 0))

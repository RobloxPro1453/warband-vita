#!/bin/bash
# Host test suite of the installer step "hgpack" (source/install/hgpack.c + obbman.c + dxtscale.c).
# usage: inst_hgpack_test.sh META_DIR MAIN_OBB PATCH_OBB REF_PACK VTEX_DIR TEX_DIR OUT_DIR SCRATCH_DIR
#   META_DIR: folder with obbman.txt (make_obbman.py), trailing '/'; hgpack.txt is written into it
#   REF_PACK: today's hgpack.bin (md5 74e7863c...), VTEX_DIR: today's vtex/ (make_vtex.py output)
#   TEX_DIR:  main/Textures of the extracted main OBB (only for the make_hgpack.py reference runs and
#             the device-style check)
#   OUT_DIR:  test output root (created; every run makes a new folder, nothing is deleted)
# Reads the inputs only. Heavy: run it alone.
set -u
META=$1 MAIN=$2 PATCH=$3 REF=$4 VTEX=$5 TEX=$6 OUT=$7 SCR=$8
REPO=$(cd "$(dirname "$0")/../.." && pwd)
BIN=$SCR/inst_hgpack_test
fails=0
ok() { echo "PASS $*"; }
bad() { echo "FAIL $*"; fails=$((fails + 1)); }
run() { "$BIN" run "$1" "$META" "$MAIN" "$PATCH" "${@:2}"; }

OUT=$OUT/run-$(date +%Y%m%d-%H%M%S)
mkdir -p "$OUT" "$SCR" || exit 2
gcc -O2 -Wall -Wextra -Werror -I"$REPO/source/install" "$REPO/source/install/hgpack.c" "$REPO/source/install/obbman.c" \
    "$REPO/source/dxtscale.c" "$REPO/extras/scripts/inst_hgpack_test.c" -lz -o "$BIN" || exit 2

# Reads a pack the way the device does (reimpl/io.c hgpack_load with the main/Textures and vtex/
# listings, source/texpack.c hgpack_serve with hp_tail and the downscaled-entry check) and checks
# that every entry the device would use hands the engine the same bytes as the card path without the pack:
# hires_partial's [header | tail] of the source tex_redirect picks, the whole file for an entry
# hires_partial rejects, and for a downscaled entry what tex_upload's mipless branch made of it.
check() {
    python3 -I - "$REPO/extras/scripts" "$1" "$TEX" "$2" <<'PY'
import os, sys, struct
sys.path.insert(0, sys.argv[1])
import make_hgpack as mh, make_texpack as mt
p = open(sys.argv[2], 'rb').read(); TEX = sys.argv[3]; VT = sys.argv[4]
tl = {f.lower(): f for f in os.listdir(TEX)}
vl = {f.lower(): f for f in os.listdir(VT)} if os.path.isdir(VT) else {}
mag, ver, cnt, es, io, do, tot, _ = struct.unpack_from('<4s7I', p, 0)
assert mag == b'WBHG' and ver == 1 and es == 64 and io == 32 and tot == len(p), (mag, es, tot, len(p))
used = bad = 0
for i in range(cnt):
    name, cap, fl, osz, ssz, toff, poff, slen = struct.unpack_from('<36s7I', p, io + i * es)
    name = name.rstrip(b'\0').decode('latin1')
    o = tl.get(name.lower()); v = vl.get(name.lower())
    vt = fl & 1
    if not o or (vt and not v):
        bad += 1; print('NOT LISTED', name); continue
    ob = open(os.path.join(TEX, o), 'rb').read()
    src = open(os.path.join(VT, v), 'rb').read() if vt else ob
    if len(ob) != osz or len(src) != ssz:
        bad += 1; print('STALE', name); continue
    whole, scaled = fl & 2, fl & 4
    if ssz < 128 or toff < 128 or toff > ssz or cap < 256 or cap > 4096 or \
            (not slen >= 136 or slen >= ssz or not whole if scaled else slen != (ssz if whole else 128 + ssz - toff)) or \
            (whole and toff != 128) or poff + slen > len(p):
        bad += 1; print('BAD entry', name); continue
    # tex_redirect: skybox_* (cap above 256) stays on main/Textures; else vtex when the vtex check accepts it
    if not name.lower().startswith('skybox') and v:
        vb = open(os.path.join(VT, v), 'rb').read()
        ok = mt.vtex_ok_listed(vb, len(ob))
        want_vt = int(ok == 1 or (ok < 0 and mt.vtex_ok(vb, ob)))
    else:
        want_vt = 0
    if want_vt != vt:
        bad += 1; print('SOURCE differs from tex_redirect', name); continue
    st = p[poff:poff + slen]
    fsize = slen if scaled else ssz
    buf = bytearray(b'\xAA' * (fsize + 1))
    if whole:
        buf[0:slen] = st
    else:
        buf[toff - 128:toff - 128 + slen] = st
        buf[0:128] = buf[toff - 128:toff]
    t = mh.hires_tail(bytes(buf[:fsize]), cap) or 0
    if (t != 0 if whole else t != toff):
        bad += 1; print('HDR rule', name); continue
    if scaled:
        want = mh.prescale(o, src, cap)
        if want is None or bytes(buf[:fsize]) != want:
            bad += 1; print('SCALED bytes', name); continue
    elif whole:
        if bytes(buf[:fsize]) != src:
            bad += 1; print('WHOLE bytes', name); continue
    elif bytes(buf[:128]) != src[:128] or bytes(buf[toff:ssz]) != src[toff:]:
        bad += 1; print('BAD bytes', name); continue
    used += 1
print('  check: [pack] hgpack.bin: ok, %d entries, %d used, %d bad' % (cnt, used, bad))
print('CHECK_BAD %d USED %d' % (bad, used))
PY
}

echo "== 1. manifest (metadata only) from the reference pack"
python3 -I "$REPO/extras/scripts/make_hgpack_meta.py" "$REF" "$META/hgpack.txt" | sed 's/^/  /' || bad "make_hgpack_meta"
grep -c '^ent ' "$META/hgpack.txt" | grep -qx 12 && ok "12 rows" || bad "row count"
echo "  hgpack.txt: $(wc -c < "$META/hgpack.txt") B"
sed 's/^/  | /' "$META/hgpack.txt"

echo "== 2. fresh folder with today's vtex/"
D=$OUT/fresh/; mkdir -p "$D/vtex"; cp "$VTEX"/* "$D/vtex/"
/usr/bin/time -f "  time: %e s wall, %U s user, %S s sys, %M KB max RSS" "$BIN" run "$D" "$META" "$MAIN" "$PATCH" | sed 's/^/  /' | tee "$SCR/h2.txt"
grep -q '^  rc=0 ' "$SCR/h2.txt" && ok "rc=0" || bad "rc"
grep -q 'entries=12 vtex=2 whole=1 scaled=1 missing=0 | meta 12 matched 12 checked 12 expect_known 1' "$SCR/h2.txt" &&
    ok "12 entries, 2 from vtex, 1 whole+downscaled, 12 matched, 12 CRC-checked" || bad "counters"
md5sum "$D/hgpack.bin" "$REF" | sed 's/^/  /'
cmp "$D/hgpack.bin" "$REF" && ok "hgpack.bin cmp-equal to the reference ($(stat -c %s "$D/hgpack.bin") B)" || bad "differs from the reference"
ls "$D" | grep -q '\.tmp$' && bad ".tmp left" || ok "no .tmp left"
check "$D/hgpack.bin" "$D/vtex" | tee "$SCR/hc2.txt"
grep -q '^CHECK_BAD 0 USED 12' "$SCR/hc2.txt" && ok "device-style check: 12 used" || bad "device-style check"

echo "== 3. second run: present -> skipped (full CRC32), and the reference file itself (an existing install)"
run "$D" | sed 's/^/  /' | tee "$SCR/h3.txt"
grep -q '^  rc=1 ' "$SCR/h3.txt" && ok "rerun skipped" || bad "rerun not skipped"
M=$OUT/existing/; mkdir -p "$M/vtex"; cp "$VTEX"/* "$M/vtex/"; cp "$REF" "$M/hgpack.bin"
t1=$(stat -c %Y.%i "$M/hgpack.bin")
run "$M" | sed 's/^/  /' | tee "$SCR/h3b.txt"
grep -q '^  rc=1 ' "$SCR/h3b.txt" && [ "$(stat -c %Y.%i "$M/hgpack.bin")" = "$t1" ] && ok "existing install accepted untouched" || bad "existing install"
[ "$("$BIN" quick "$M" "$META")" = quick=1 ] && ok "quick check: 1 on the existing install" || bad "quick check"

echo "== 4. damaged pack (1 byte in the data), truncated pack, stale .tmp: rebuilt; force"
printf 'X' | dd of="$M/hgpack.bin" bs=1 seek=900000 conv=notrunc status=none
[ "$("$BIN" quick "$M" "$META")" = quick=1 ] && ok "quick check still 1 (it reads the index only, by design)" || bad "quick on damaged data"
head -c 777 /dev/urandom > "$M/hgpack.bin.tmp"
run "$M" | sed 's/^/  /' | tee "$SCR/h4.txt"
grep -q '^  rc=0 ' "$SCR/h4.txt" && cmp -s "$M/hgpack.bin" "$REF" && ok "damaged byte: rebuilt, equal" || bad "damaged byte"
ls "$M" | grep -q '\.tmp$' && bad "stale .tmp left" || ok "stale .tmp replaced and gone"
head -c 100000 "$REF" > "$M/hgpack.bin"
[ "$("$BIN" quick "$M" "$META")" = quick=0 ] && ok "quick check: 0 on a truncated pack" || bad "quick check truncated"
run "$M" | sed 's/^/  /' | tee "$SCR/h4b.txt"
grep -q '^  rc=0 ' "$SCR/h4b.txt" && cmp -s "$M/hgpack.bin" "$REF" && ok "truncated: rebuilt, equal" || bad "truncated"
run "$M" force | sed 's/^/  /' | tee "$SCR/h4c.txt"
grep -q '^  rc=0 ' "$SCR/h4c.txt" && cmp -s "$M/hgpack.bin" "$REF" && ok "force: rebuilt, equal" || bad "force"

echo "== 5. no vtex/ folder: originals packed; cmp with make_hgpack.py on an empty vtex folder"
N=$OUT/novtex/; mkdir -p "$N" "$OUT/py_novtex/empty_vtex"
run "$N" | sed 's/^/  /' | tee "$SCR/h5.txt"
python3 -I "$REPO/extras/scripts/make_hgpack.py" "$TEX" "$OUT/py_novtex/empty_vtex" "$OUT/py_novtex/hgpack.bin" | sed 's/^/  py: /'
cmp "$N/hgpack.bin" "$OUT/py_novtex/hgpack.bin" && ok "no vtex: cmp-equal to make_hgpack.py ($(stat -c %s "$N/hgpack.bin") B)" || bad "no vtex differs from Python"
grep -q '^  rc=0 .*vtex=0 .*expect_known 0' "$SCR/h5.txt" && ok "no vtex: rc=0, 0 from vtex, pack CRC unknown (layout + OBB CRCs)" || bad "no vtex rc"
[ "$("$BIN" quick "$N" "$META")" = quick=0 ] && ok "quick check: 0 on a pack without vtex sources" || bad "quick check novtex"
check "$N/hgpack.bin" "$OUT/py_novtex/empty_vtex" | tee "$SCR/hc5.txt"
grep -q '^CHECK_BAD 0 USED 12' "$SCR/hc5.txt" && ok "no vtex: device-style check, 12 used" || bad "no vtex: device-style check"
check "$N/hgpack.bin" "$VTEX" | tee "$SCR/hc5b.txt"
grep -q '^CHECK_BAD 2 USED 10' "$SCR/hc5b.txt" && ok "no-vtex pack with vtex/ present: device drops bushes, grass (C31 path)" || bad "mixed check"

echo "== 6. grass vtex truncated (rejected -> original packed), bushes vtex damaged (CRC)"
V=$OUT/vbad/; mkdir -p "$V/vtex" "$OUT/py_vbad"; cp "$VTEX"/* "$V/vtex/"
head -c 5000 "$VTEX/grass.dds" > "$V/vtex/grass.dds"
run "$V" | sed 's/^/  /' | tee "$SCR/h6.txt"
grep -q '^  rc=0 .*vtex=1 .*expect_known 0' "$SCR/h6.txt" && ok "truncated grass: original packed instead" || bad "truncated vtex"
python3 -I "$REPO/extras/scripts/make_hgpack.py" "$TEX" "$V/vtex" "$OUT/py_vbad/hgpack.bin" | sed 's/^/  py: /'
cmp "$V/hgpack.bin" "$OUT/py_vbad/hgpack.bin" && ok "truncated vtex: cmp-equal to make_hgpack.py" || bad "truncated vtex differs from Python"
check "$V/hgpack.bin" "$V/vtex" | tee "$SCR/hc6.txt"
grep -q '^CHECK_BAD 0 USED 12' "$SCR/hc6.txt" && ok "truncated vtex: device-style check, 12 used" || bad "truncated vtex check"
cp "$V/hgpack.bin" "$OUT/vbad_before.bin"
cp "$VTEX/grass.dds" "$V/vtex/grass.dds"
sz=$(stat -c %s "$V/vtex/bushes.dds")
printf 'Z' | dd of="$V/vtex/bushes.dds" bs=1 seek=$((sz - 3)) conv=notrunc status=none
run "$V" | sed 's/^/  /' | tee "$SCR/h6b.txt"
grep -q "^  rc=-4 .*vtex/bushes.dds is damaged" "$SCR/h6b.txt" && ok "damaged bushes: INST_E_BADINPUT" || bad "damaged vtex not caught"
cmp -s "$V/hgpack.bin" "$OUT/vbad_before.bin" && ok "failed run left the old pack in place" || bad "old pack changed"
ls "$V" | grep -q '\.tmp$' && bad "failed run left .tmp" || ok "failed run left no .tmp"

echo "== 7. damaged OBB (simulated through the manifests): a range-read entry, skybox_clearday (whole)"
B=$OUT/badobb/; mkdir -p "$B/vtex" "$OUT/meta_night" "$OUT/meta_clear"; cp "$VTEX"/* "$B/vtex/"
cp "$META/obbman.txt" "$OUT/meta_night/"
awk '$1=="ent" && $NF=="skybox_night_2.dds" {$9="00000000"} {print}' "$META/hgpack.txt" > "$OUT/meta_night/hgpack.txt"
"$BIN" run "$B" "$OUT/meta_night/" "$MAIN" "$PATCH" | sed 's/^/  /' | tee "$SCR/h7.txt"
grep -q "^  rc=-4 .*CRC32 mismatch in main/Textures/skybox_night_2.dds" "$SCR/h7.txt" && ok "tail CRC mismatch: INST_E_BADINPUT" || bad "range CRC"
cp "$META/hgpack.txt" "$OUT/meta_clear/"
awk '$1=="file" && $NF=="main/Textures/skybox_clearday.dds" {$5="00000000"} {print}' "$META/obbman.txt" > "$OUT/meta_clear/obbman.txt"
"$BIN" run "$B" "$OUT/meta_clear/" "$MAIN" "$PATCH" | sed 's/^/  /' | tee "$SCR/h7b.txt"
grep -q "^  rc=-4 .*CRC32 mismatch in main/Textures/skybox_clearday.dds" "$SCR/h7b.txt" && ok "whole-file CRC mismatch (obbman): INST_E_BADINPUT" || bad "whole CRC"
[ -z "$(ls "$B" | grep -v '^vtex$')" ] && ok "failed runs left nothing" || bad "failed runs left files"

echo "== 8. cancel, missing OBB, wrong OBB size, missing manifest"
C=$OUT/cancel/; mkdir -p "$C/vtex"; cp "$VTEX"/* "$C/vtex/"
run "$C" cancel | sed 's/^/  /' | tee "$SCR/h8.txt"
grep -q '^  rc=-8 ' "$SCR/h8.txt" && ok "cancel returns INST_E_CANCEL" || bad "cancel"
[ -z "$(ls "$C" | grep -v '^vtex$')" ] && ok "cancel left nothing" || bad "cancel left files"
"$BIN" run "$C" "$META" "$SCR/no-such.obb" "$PATCH" | sed 's/^/  /' | grep -q '^  rc=-3 ' && ok "missing OBB" || bad "missing OBB"
"$BIN" run "$C" "$META" "$PATCH" "$PATCH" | sed 's/^/  /' | grep -q '^  rc=-5 ' && ok "wrong OBB size" || bad "wrong OBB size"
mkdir -p "$OUT/nometa"; cp "$META/obbman.txt" "$OUT/nometa/"
"$BIN" run "$C" "$OUT/nometa/" "$MAIN" "$PATCH" | sed 's/^/  /' | grep -q '^  rc=-3 ' && ok "missing hgpack.txt" || bad "missing hgpack.txt"
[ "$("$BIN" quick "$C" "$OUT/nometa/")" = quick=-3 ] && ok "quick check: -3 without hgpack.txt" || bad "quick no meta"

echo "== 9. timing: 10 runs with force (page cache warm), 10 skip runs, and make_hgpack.py once"
for i in 1 2 3 4 5 6 7 8 9 10; do run "$D" force | grep -o '| [0-9.]* s$'; done | tr '\n' ' ' | sed 's/^/  C write: /'; echo
for i in 1 2 3 4 5 6 7 8 9 10; do run "$D" | grep -o '| [0-9.]* s$'; done | tr '\n' ' ' | sed 's/^/  C skip:  /'; echo
cmp -s "$D/hgpack.bin" "$REF" && ok "after the timing runs still equal" || bad "timing runs changed the pack"
/usr/bin/time -f "  Python make_hgpack.py: %e s wall, %M KB max RSS" python3 -I "$REPO/extras/scripts/make_hgpack.py" \
    "$TEX" "$VTEX" "$OUT/py_ref.bin" > /dev/null
cmp -s "$OUT/py_ref.bin" "$REF" && ok "Python re-run equals the reference too" || bad "Python re-run"

echo "fails=$fails"
exit $((fails != 0))

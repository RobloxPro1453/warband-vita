#!/bin/bash
# Host test suite of the installer step "texpack" (source/install/texpack.c + obbman.c).
# usage: inst_texpack_test.sh META_DIR MAIN_OBB PATCH_OBB REF_PACK VTEX_DIR TEX_DIR BOOT_SEQ OUT_DIR SCRATCH_DIR
#   META_DIR: folder with obbman.txt (make_obbman.py), trailing '/'; texpack.txt is written into it
#   REF_PACK: today's texpack.bin (md5 de7cd915...), VTEX_DIR: today's vtex/ (make_vtex.py output)
#   TEX_DIR:  main/Textures of the extracted main OBB, BOOT_SEQ: boot order file of make_texpack.py (both only for the
#             make_texpack.py reference runs and the device-style check)
#   OUT_DIR:  test output root (created; every run makes a new folder, nothing is deleted)
# Reads the inputs only. Heavy: run it alone.
set -u
META=$1 MAIN=$2 PATCH=$3 REF=$4 VTEX=$5 TEX=$6 SEQ=$7 OUT=$8 SCR=$9
REPO=$(cd "$(dirname "$0")/../.." && pwd)
BIN=$SCR/inst_texpack_test
fails=0
ok() { echo "PASS $*"; }
bad() { echo "FAIL $*"; fails=$((fails + 1)); }
run() { "$BIN" run "$1" "$META" "$MAIN" "$PATCH" "${@:2}"; }

OUT=$OUT/run-$(date +%Y%m%d-%H%M%S)
mkdir -p "$OUT" "$SCR" || exit 2
gcc -O2 -Wall -Wextra -Werror -I"$REPO/source/install" "$REPO/source/install/texpack.c" "$REPO/source/install/obbman.c" \
    "$REPO/extras/scripts/inst_texpack_test.c" -lz -o "$BIN" || exit 2

# Validates a pack the way the device reads it (same checks as the port's reader):
# every entry's [header | tail] equals the source bytes, and every level the engine can upload
# (p = 0..3, TEX_MAX rule) lies inside the stored tail.
check() {
    python3 -I - "$REPO/extras/scripts" "$1" "$TEX" "$2" <<'EOF'
import sys, struct
sys.path.insert(0, sys.argv[1])
import make_vtex as mv, make_texpack as mt
p = open(sys.argv[2], 'rb').read(); TEX = sys.argv[3] + '/'; VT = sys.argv[4] + '/'
mag, ver, cnt, es, io, do, tot, _ = struct.unpack_from('<4s7I', p, 0)
assert mag == b'WBTP' and es == 80 and tot == len(p), (mag, es, tot, len(p))
bad = 0; lv = 0
for i in range(cnt):
    name, osz, ssz, toff, poff, slen, fl = struct.unpack_from('<56sIIIIII', p, io + i * es)
    name = name.rstrip(b'\0').decode('latin1')
    ob = open(TEX + name, 'rb').read(); assert len(ob) == osz
    src = open(VT + name, 'rb').read() if fl & 1 else ob
    assert len(src) == ssz and slen == 128 + ssz - toff and poff + slen <= len(p) and toff >= 128
    buf = bytearray(b'\xAA' * (ssz + 1))
    buf[toff - 128:toff - 128 + slen] = p[poff:poff + slen]
    buf[0:128] = buf[toff - 128:toff - 128 + 128]
    if bytes(buf[:128]) != src[:128] or bytes(buf[toff:ssz]) != src[toff:]:
        bad += 1; print('BAD bytes', name); continue
    h = mt.dds_hdr(src)
    if h is None or toff == 128:
        continue
    bpb = mt.bpb_of(h); Wd, Hd, mc = h[4], h[3], h[7]
    levels = mc if (h[2] & 0x20000) and mc > 1 else 1
    sizes = mv.chain(Wd, Hd, levels, bpb)
    offs = [128 + sum(sizes[:k]) for k in range(levels)]
    for pp in range(0, 4):
        if pp >= levels:
            break
        s = mv.shrink_steps(max(1, Wd >> pp), max(1, Hd >> pp), mv.TEX_MAX)
        for L in range(pp + s, levels):
            lv += 1
            if offs[L] < toff:
                bad += 1; print('LEVEL below tail', name, pp, L)
print('  check: %d entries, %d from vtex, %d bad, %d uploaded levels checked' % (cnt, sum(
    struct.unpack_from('<I', p, io + i * es + 76)[0] & 1 for i in range(cnt)), bad, lv))
print('CHECK_BAD %d' % bad)
EOF
}

echo "== 1. manifest (metadata only) from the reference pack"
python3 -I "$REPO/extras/scripts/make_texpack_meta.py" "$REF" "$META/texpack.txt" | sed 's/^/  /' || bad "make_texpack_meta"
grep -c '^ent ' "$META/texpack.txt" | grep -qx 697 && ok "697 rows" || bad "row count"
echo "  texpack.txt: $(wc -c < "$META/texpack.txt") B"

echo "== 2. fresh folder with today's vtex/"
D=$OUT/fresh/; mkdir -p "$D/vtex"; cp "$VTEX"/* "$D/vtex/"
/usr/bin/time -f "  time: %e s wall, %U s user, %S s sys, %M KB max RSS" "$BIN" run "$D" "$META" "$MAIN" "$PATCH" | sed 's/^/  /' | tee "$SCR/r2.txt"
grep -q '^  rc=0 ' "$SCR/r2.txt" && ok "rc=0" || bad "rc"
grep -q 'rules tail 503 small 129 nomip 59 ui 4 odd 2' "$SCR/r2.txt" && ok "rules tail 503, small 129, nomip 59, ui 4, odd 2" || bad "rules"
grep -q 'vtex=80 ' "$SCR/r2.txt" && ok "80 from vtex" || bad "vtex count"
md5sum "$D/texpack.bin" "$REF" | sed 's/^/  /'
cmp "$D/texpack.bin" "$REF" && ok "texpack.bin cmp-equal to the reference ($(stat -c %s "$D/texpack.bin") B)" || bad "differs from the reference"
ls "$D" | grep -q '\.tmp$' && bad ".tmp left" || ok "no .tmp left"
check "$D/texpack.bin" "$D/vtex" | tee "$SCR/c2.txt"
grep -q '^CHECK_BAD 0' "$SCR/c2.txt" && ok "device-style check" || bad "device-style check"

echo "== 3. second run: present -> skipped (full CRC32), and the reference file itself (an existing install)"
run "$D" | sed 's/^/  /' | tee "$SCR/r3.txt"
grep -q '^  rc=1 ' "$SCR/r3.txt" && ok "rerun skipped" || bad "rerun not skipped"
M=$OUT/existing/; mkdir -p "$M/vtex"; cp "$VTEX"/* "$M/vtex/"; cp "$REF" "$M/texpack.bin"
t1=$(stat -c %Y.%i "$M/texpack.bin")
run "$M" | sed 's/^/  /' | tee "$SCR/r3b.txt"
grep -q '^  rc=1 ' "$SCR/r3b.txt" && [ "$(stat -c %Y.%i "$M/texpack.bin")" = "$t1" ] && ok "existing install accepted untouched" || bad "existing install"
[ "$("$BIN" quick "$M" "$META")" = quick=1 ] && ok "quick check: 1 on the existing install" || bad "quick check"

echo "== 4. damaged pack (1 byte in the data), truncated pack, stale .tmp: rebuilt"
printf 'X' | dd of="$M/texpack.bin" bs=1 seek=30000000 conv=notrunc status=none
head -c 777 /dev/urandom > "$M/texpack.bin.tmp"
run "$M" | sed 's/^/  /' | tee "$SCR/r4.txt"
grep -q '^  rc=0 ' "$SCR/r4.txt" && cmp -s "$M/texpack.bin" "$REF" && ok "damaged byte: rebuilt, equal" || bad "damaged byte"
ls "$M" | grep -q '\.tmp$' && bad "stale .tmp left" || ok "stale .tmp replaced and gone"
head -c 1000000 "$REF" > "$M/texpack.bin"
[ "$("$BIN" quick "$M" "$META")" = quick=0 ] && ok "quick check: 0 on a truncated pack" || bad "quick check truncated"
run "$M" | sed 's/^/  /' | tee "$SCR/r4b.txt"
grep -q '^  rc=0 ' "$SCR/r4b.txt" && cmp -s "$M/texpack.bin" "$REF" && ok "truncated: rebuilt, equal" || bad "truncated"
run "$M" force | sed 's/^/  /' | tee "$SCR/r4c.txt"
grep -q '^  rc=0 ' "$SCR/r4c.txt" && cmp -s "$M/texpack.bin" "$REF" && ok "force: rebuilt, equal" || bad "force"

echo "== 5. no vtex/ folder: originals packed; cmp with make_texpack.py on an empty vtex folder"
N=$OUT/novtex/; mkdir -p "$N" "$OUT/py_novtex/empty_vtex"
run "$N" | sed 's/^/  /' | tee "$SCR/r5.txt"
[ "$("$BIN" quick "$N" "$META")" = quick=0 ] && ok "quick check: 0 on a pack without vtex sources" || bad "quick check novtex"
[ "$("$BIN" quick "$OUT/nometa/" "$META")" = quick=0 ] && ok "quick check: 0 without a pack" || bad "quick check no pack"
python3 -I "$REPO/extras/scripts/make_texpack.py" "$TEX" "$OUT/py_novtex/empty_vtex" "$SEQ" "$OUT/py_novtex/texpack.bin" | sed 's/^/  py: /'
cmp "$N/texpack.bin" "$OUT/py_novtex/texpack.bin" && ok "no vtex: cmp-equal to make_texpack.py ($(stat -c %s "$N/texpack.bin") B)" || bad "no vtex differs from Python"
grep -q '^  rc=0 .*expect_known 0' "$SCR/r5.txt" && ok "no vtex: rc=0, expected CRC unknown (layout-checked only)" || bad "no vtex rc"
check "$N/texpack.bin" "$OUT/py_novtex/empty_vtex" | tee "$SCR/c5.txt"
grep -q '^CHECK_BAD 0' "$SCR/c5.txt" && ok "no vtex: device-style check" || bad "no vtex: device-style check"
run "$N" | sed 's/^/  /' | grep -q '^  rc=0 ' && ok "no vtex: rerun rebuilds (no expected CRC)" || bad "no vtex rerun"

echo "== 6. one vtex file truncated (rejected by the vtex check -> original packed), one damaged (CRC)"
V=$OUT/vbad/; mkdir -p "$V/vtex" "$OUT/py_vbad"; cp "$VTEX"/* "$V/vtex/"
tr=$(ls "$V/vtex" | head -1); dm=$(ls "$V/vtex" | sed -n 2p)
head -c 5000 "$VTEX/$tr" > "$V/vtex/$tr"
run "$V" | sed 's/^/  /' | tee "$SCR/r6.txt"
grep -q '^  rc=0 .*vtex=79 .*matched [0-9]* .*expect_known 0' "$SCR/r6.txt" && ok "truncated $tr: original packed instead" || bad "truncated vtex"
python3 -I "$REPO/extras/scripts/make_texpack.py" "$TEX" "$V/vtex" "$SEQ" "$OUT/py_vbad/texpack.bin" | sed 's/^/  py: /'
cmp "$V/texpack.bin" "$OUT/py_vbad/texpack.bin" && ok "truncated vtex: cmp-equal to make_texpack.py" || bad "truncated vtex differs from Python"
cp "$V/texpack.bin" "$OUT/vbad_before.bin"
cp "$VTEX/$tr" "$V/vtex/$tr"
sz=$(stat -c %s "$V/vtex/$dm")
printf 'Z' | dd of="$V/vtex/$dm" bs=1 seek=$((sz - 3)) conv=notrunc status=none
run "$V" | sed 's/^/  /' | tee "$SCR/r6b.txt"
grep -q "^  rc=-4 .*vtex/$dm is damaged" "$SCR/r6b.txt" && ok "damaged $dm: INST_E_BADINPUT" || bad "damaged vtex not caught"
cmp -s "$V/texpack.bin" "$OUT/vbad_before.bin" && ok "failed run left the old pack in place" || bad "old pack changed"
ls "$V" | grep -q '\.tmp$' && bad "failed run left .tmp" || ok "failed run left no .tmp"

echo "== 7. cancel, missing OBB, wrong OBB size, missing manifest"
C=$OUT/cancel/; mkdir -p "$C/vtex"; cp "$VTEX"/* "$C/vtex/"
run "$C" cancel | sed 's/^/  /' | tee "$SCR/r7.txt"
grep -q '^  rc=-8 ' "$SCR/r7.txt" && ok "cancel returns INST_E_CANCEL" || bad "cancel"
[ -z "$(ls "$C" | grep -v '^vtex$')" ] && ok "cancel left nothing" || bad "cancel left files"
"$BIN" run "$C" "$META" "$SCR/no-such.obb" "$PATCH" | sed 's/^/  /' | grep -q '^  rc=-3 ' && ok "missing OBB" || bad "missing OBB"
"$BIN" run "$C" "$META" "$PATCH" "$PATCH" | sed 's/^/  /' | grep -q '^  rc=-5 ' && ok "wrong OBB size" || bad "wrong OBB size"
mkdir -p "$OUT/nometa"; cp "$META/obbman.txt" "$OUT/nometa/"
"$BIN" run "$C" "$OUT/nometa/" "$MAIN" "$PATCH" | sed 's/^/  /' | grep -q '^  rc=-3 ' && ok "missing texpack.txt" || bad "missing texpack.txt"

echo "== 8. timing: 5 runs with force (page cache warm) and make_texpack.py once"
for i in 1 2 3 4 5; do run "$D" force | grep -o '| [0-9.]* s$'; done | tr '\n' ' ' | sed 's/^/  C: /'; echo
/usr/bin/time -f "  Python make_texpack.py: %e s wall, %M KB max RSS" python3 -I "$REPO/extras/scripts/make_texpack.py" \
    "$TEX" "$VTEX" "$SEQ" "$OUT/py_ref.bin" > /dev/null
cmp -s "$OUT/py_ref.bin" "$REF" && ok "Python re-run equals the reference too" || bad "Python re-run"

echo "fails=$fails"
exit $((fails != 0))

#!/bin/bash
# Host test suite of the installer step "vtex" (source/install/vtex.c + obbman.c + source/dxtscale.c).
# usage: inst_vtex_test.sh OBBMAN_TXT MAIN_OBB PATCH_OBB REF_VTEX_DIR OUT_DIR SCRATCH_DIR [V3K_DATA_DIR]
#   OBBMAN_TXT:   extras/scripts/make_obbman.py's output (copied to OUT/meta/)
#   REF_VTEX_DIR: today's make_vtex.py output (<your reference folder>/vtex_out, 80 files)
#   OUT_DIR:      test output root (each run makes a new run-<time>/ under it; nothing is deleted)
#   SCRATCH_DIR:  the test binary
#   V3K_DATA_DIR: optional data folder with a vtex/ (Vita3K's ux0/data/warband/), checked read-only
# Reads the inputs only. Heavy: run it alone.
set -u
MAN=$1 MAIN=$2 PATCH=$3 REF=$4 OUT=$5 SCR=$6 V3K=${7:-}
REPO=$(cd "$(dirname "$0")/../.." && pwd)
BIN=$SCR/inst_vtex_test
fails=0
ok() { echo "PASS $*"; }
bad() { echo "FAIL $*"; fails=$((fails + 1)); }
agg() { (cd "$1" && md5sum ./*.dds | sed 's|  \./|  |' | md5sum | cut -d' ' -f1); }

OUT=$OUT/run-$(date +%Y%m%d-%H%M%S)
META=$OUT/meta/
mkdir -p "$META" "$SCR" || exit 2
cp "$MAN" "$META/obbman.txt" || exit 2
gcc -O2 -Wall -Wextra -I"$REPO/source/install" "$REPO/source/install/vtex.c" "$REPO/source/install/obbman.c" \
    "$REPO/source/dxtscale.c" "$REPO/extras/scripts/inst_vtex_test.c" "$REPO/extras/scripts/vita_rename_shim.c" \
    -Wl,--wrap=rename -lz -lpthread -o "$BIN" || exit 2 # rename as on the Vita: no replace
RUN() { "$BIN" run "$@" | sed 's/^/  /'; }

echo "== 1. host generator: make_vtex.py plan() on the OBB -> vtex.txt, compared with $REF"
/usr/bin/time -f "  time: %e s" python3 -I "$REPO/extras/scripts/make_vtexman.py" "$META/obbman.txt" "$MAIN" \
    "$META/vtex.txt" --check "$REF" | sed 's/^/  /' | tee "$OUT/gen.log"
grep -q 'check against .*: 0 mismatches' "$OUT/gen.log" && ok "generator output == reference, file by file" || bad "generator vs reference"
grep -q '^end 80 4887984$' "$META/vtex.txt" && ok "vtex.txt: 80 rows, 4,887,984 B" || bad "vtex.txt totals"
grep -cE '^tex (drop|scale) ' "$META/vtex.txt" | sed 's/^/  rows: /'
awk '$1=="tex"{print $2, $3}' "$META/vtex.txt" | sort | uniq -c | sed 's/^/  /'
grep -q '^tex ' "$META/vtex.txt" && ! grep -qvE '^(WBVTEX 1|#.*|tex (drop|scale) [0-9]+ [0-9]+ [0-9a-f]{8} [0-9]+ [0-9a-f]{8} [^/]+|end [0-9]+ [0-9]+)$' "$META/vtex.txt" \
    && ok "vtex.txt holds metadata rows only" || bad "vtex.txt has unexpected lines"
"$BIN" table "$META" | diff -q - <(grep -v '^#' "$META/vtex.txt" | tail -n +2) > /dev/null && ok "C parser reads vtex.txt back unchanged" || bad "C table parser"

echo "== 2. C port of plan(): BRF flags from the OBB (vtex_table_scan) == the Python table"
"$BIN" plan "$META" "$MAIN" "$PATCH" > "$OUT/plan.txt" 2> "$OUT/plan.err"
sed 's/^/  /' "$OUT/plan.err"
diff <(awk '$1=="tex"{$7=""; print}' "$OUT/plan.txt") <(awk '$1=="tex"{$7=""; print}' "$META/vtex.txt") > "$OUT/plan.diff" \
    && ok "C decision table == make_vtex.py (mode, param, sizes, source CRC, name; 80 rows)" || { bad "C plan differs"; head "$OUT/plan.diff"; }

echo "== 3. the step, 3 threads, empty folder"
D=$OUT/fresh/; mkdir -p "$D"
/usr/bin/time -f "  time: %e s wall, %U s user, %M KB max RSS" "$BIN" run "$D" "$META" "$MAIN" "$PATCH" 3 | sed 's/^/  /' | tee "$OUT/r3.txt"
grep -q 'rc=0 ' "$OUT/r3.txt" && ok "rc=0" || bad "run failed"
n=$(ls "$D/vtex" | grep -c '\.dds$'); b=$(cat "$D"/vtex/*.dds | wc -c)
echo "  files: $n, bytes: $b"
[ "$n" = 80 ] && [ "$b" = 4887984 ] && ok "80 files, 4,887,984 B" || bad "count/size"
ls "$D/vtex" | grep -q '\.tmp$' && bad ".tmp left" || ok "no .tmp left"
same=0; diffn=0
for f in "$REF"/*.dds; do
    nm=$(basename "$f")
    if cmp -s "$f" "$D/vtex/$nm"; then same=$((same + 1)); else diffn=$((diffn + 1)); echo "  differs: $nm"; fi
done
echo "  cmp with $REF: $same identical, $diffn differ"
[ "$same" = 80 ] && [ "$diffn" = 0 ] && ok "all 80 files byte-identical to the reference" || bad "cmp"
a=$(agg "$D/vtex"); r=$(agg "$REF")
echo "  aggregate md5 (md5sum list): ours $a, reference $r"
[ "$a" = d608df828e38427ea169ed1171350226 ] && ok "aggregate md5 d608df82..." || bad "aggregate md5"

echo "== 4. second run: everything present -> skipped; reference folders accepted"
RUN "$D" "$META" "$MAIN" "$PATCH" 3 | tee "$OUT/r4.txt"
grep -q 'rc=1 ' "$OUT/r4.txt" && ok "rerun skipped" || bad "rerun not skipped"
if [ -n "$V3K" ] && [ -d "$V3K/vtex" ]; then
    RUN "${V3K%/}/" "$META" "$MAIN" "$PATCH" 3 check | tee "$OUT/r4b.txt"
    grep -q 'rc=1 .*present=80' "$OUT/r4b.txt" && ok "Vita3K data folder (make_vtex.py files) accepted without conversion" || bad "Vita3K folder rejected"
fi

echo "== 5. damaged + truncated + missing output and a stale .tmp: only those rebuilt"
R=$OUT/repair/; mkdir -p "$R/vtex"
cp "$D"/vtex/*.dds "$R/vtex/"
printf 'X' | dd of="$R/vtex/bushes.dds" bs=1 seek=5000 conv=notrunc status=none
head -c 3000 "$D/vtex/skybox_clearday.dds" > "$R/vtex/skybox_clearday.dds.x" && mv "$R/vtex/skybox_clearday.dds.x" "$R/vtex/skybox_clearday.dds"
mv "$R/vtex/pic_camp.dds" "$R/vtex/pic_camp.dds.moved"
head -c 777 /dev/urandom > "$R/vtex/grass.dds.tmp"
RUN "$R" "$META" "$MAIN" "$PATCH" 3 check | tee "$OUT/r5a.txt"
grep -q 'todo=3 ' "$OUT/r5a.txt" && ok "check finds the 3 bad files" || bad "check count"
t1=$(stat -c %Y.%i "$R/vtex/trees.dds")
RUN "$R" "$META" "$MAIN" "$PATCH" 3 | tee "$OUT/r5b.txt"
grep -q 'rc=0 .*converted=3 ' "$OUT/r5b.txt" && ok "3 files rebuilt" || bad "repair count"
for nm in bushes.dds skybox_clearday.dds pic_camp.dds; do cmp -s "$R/vtex/$nm" "$REF/$nm" || bad "repair $nm"; done
ok "repaired files identical to the reference (unless a FAIL above)"
[ "$(stat -c %Y.%i "$R/vtex/trees.dds")" = "$t1" ] && ok "good file untouched" || bad "good file rewritten"

echo "== 6. 1 thread (determinism + time), and the table-less path (vtex_table_scan, no output CRCs)"
T=$OUT/t1/; mkdir -p "$T"
/usr/bin/time -f "  time: %e s wall, %U s user, %M KB max RSS" "$BIN" run "$T" "$META" "$MAIN" "$PATCH" 1 | sed 's/^/  /'
diff -rq "$T/vtex" "$REF" > /dev/null && ok "1 thread == reference, byte for byte" || bad "1 thread differs"
SC=$OUT/scan/; mkdir -p "$SC"
RUN "$SC" "$META" "$MAIN" "$PATCH" 3 scan | tee "$OUT/r6.txt"
diff -rq "$SC/vtex" "$REF" > /dev/null && ok "scan path == reference, byte for byte" || bad "scan path differs"

echo "== 7. errors: cancel, missing OBB, wrong OBB size, wrong table CRC, row that does not fit"
C=$OUT/cancel/; mkdir -p "$C"
RUN "$C" "$META" "$MAIN" "$PATCH" 3 cancel | tee "$OUT/r7.txt"
grep -q 'rc=-8' "$OUT/r7.txt" && ok "cancel returns INST_E_CANCEL" || bad "cancel"
ls "$C/vtex" | grep -q '\.tmp$' && bad "cancel left .tmp" || ok "cancel left no .tmp"
RUN "$C" "$META" "$SCR/no-such.obb" "$PATCH" 3 force | tee "$OUT/r7b.txt"
grep -q 'rc=-3' "$OUT/r7b.txt" && ok "missing OBB" || bad "missing OBB"
RUN "$C" "$META" "$PATCH" "$PATCH" 3 force | tee "$OUT/r7c.txt"
grep -q 'rc=-5' "$OUT/r7c.txt" && ok "wrong OBB size" || bad "wrong OBB size"
M2=$OUT/meta_badcrc/; mkdir -p "$M2"; cp "$META/obbman.txt" "$M2/"
sed 's/^\(tex drop 1 2796344 8bc257d6 699192\) cbe5cadc bushes.dds$/\1 cbe5cadd bushes.dds/' "$META/vtex.txt" > "$M2/vtex.txt"
E=$OUT/badcrc/; mkdir -p "$E"
RUN "$E" "$M2" "$MAIN" "$PATCH" 3 only bushes.dds | tee "$OUT/r7d.txt"
grep -q "rc=-7 .*failed='bushes.dds'" "$OUT/r7d.txt" && ok "output CRC mismatch -> INST_E_VERIFY" || bad "verify"
[ -e "$E/vtex/bushes.dds" ] || [ -e "$E/vtex/bushes.dds.tmp" ] && bad "verify left a file" || ok "nothing left after INST_E_VERIFY"
M3=$OUT/meta_badrow/; mkdir -p "$M3"; cp "$META/obbman.txt" "$M3/"
sed 's/^tex drop 1 2796344 8bc257d6 699192 cbe5cadc bushes.dds$/tex drop 2 2796344 8bc257d6 699192 cbe5cadc bushes.dds/' "$META/vtex.txt" > "$M3/vtex.txt"
RUN "$E" "$M3" "$MAIN" "$PATCH" 3 only bushes.dds | tee "$OUT/r7e.txt"
grep -q 'rc=-4 .*does not fit' "$OUT/r7e.txt" && ok "row that does not fit the texture -> INST_E_BADINPUT" || bad "row check"
head -c 2000 "$META/vtex.txt" > "$M3/vtex.txt"
RUN "$E" "$M3" "$MAIN" "$PATCH" 3 | tee "$OUT/r7f.txt"
grep -q 'rc=-4 .*truncated\|rc=-4 .*bad row' "$OUT/r7f.txt" && ok "truncated vtex.txt rejected" || bad "truncated table"

echo "fails=$fails"
exit $((fails != 0))

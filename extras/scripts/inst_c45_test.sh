#!/bin/bash
# Host test of the fast phase 1: source/install/vsnd.c (side folder vsnd.part/, one write per
# file, listing instead of opens, longest first, 4 threads), the vsnd -> sndpack memory hand-off
# (sndpack.c), vmus.c (256 KB source reads, 512 KB writes) and the older paths behind ctx->legacy_io.
# usage: inst_c45_test.sh META_DIR MAIN_OBB PATCH_OBB VORBIS_SRC REF_VMUS_DIR C44_SRC OUT_DIR SCRATCH_DIR
#   META_DIR:     folder with obbman.txt and sndpack.txt (the VPK's install/ metadata), trailing '/'
#   VORBIS_SRC:   libvorbis-1.3.7 source tree (built static so --wrap reaches res0.o, as on the Vita)
#   REF_VMUS_DIR: a host vmus/ from the previous code (inst_vmus_fast_test.sh's fresh run) for the byte compare
#   C44_SRC:      a copy of the port's source before the fast phase 1: its vsnd step, built with the same
#                 libvorbis, gives the reference vsnd/ (the new outputs must be byte-identical to it)
#   OUT_DIR:      each run writes into a new run-<time>/ under it (nothing is deleted)
#   SCRATCH_DIR:  binary, objects, strace logs
# The vsnd aggregate md5 depends on the libvorbis build: with the host's libvorbis.so it is
# e907a968... (inst_vsnd_test.sh); here (libvorbis 1.3.7 built static) it is whatever the
# older code gives with the same library, computed in step 0.
# Reads the inputs only. Heavy: run it alone.
set -u
META=$1 MAIN=$2 PATCH=$3 VSRC=$4 REFM=$5 C44=$6 OUT=$7 SCR=$8
REPO=$(cd "$(dirname "$0")/../.." && pwd)
VITASDK=${VITASDK:?set VITASDK to a softfp VitaSDK}
BIN=$SCR/inst_c45_test
fails=0
ok() { echo "PASS $*"; }
bad() { echo "FAIL $*"; fails=$((fails + 1)); }
field() { sed -n "s/.* $1=\([^ ]*\).*/\1/p" | head -1; }
# aggregate md5 of the 379 sounds (no .tmp)
agg() { (cd "$1/vsnd" && md5sum $(ls | grep -v '\.tmp$') | sort -k2 | md5sum | cut -d' ' -f1); }
stamp() { (cd "$1" && stat -c '%n %i %Y %s' $(ls | grep -v '\.tmp$') | sort); }

OUT=$OUT/run-$(date +%Y%m%d-%H%M%S)
mkdir -p "$OUT" "$SCR/inc" "$SCR/vobj" || exit 2
cp -r "$VITASDK/arm-vita-eabi/include/ogg" "$SCR/inc/" || exit 2
grep -q 'libVorbis 1.3.7' "$VSRC/lib/info.c" || { echo "not libvorbis 1.3.7: $VSRC"; exit 2; }
if [ ! -f "$SCR/libvorbis137.a" ]; then
    for f in "$VSRC"/lib/*.c; do
        b=$(basename "$f" .c)
        case $b in barkmel | psytune | tone | vorbisfile | vorbisenc) continue ;; esac
        gcc -O2 -c -w -I"$VSRC/include" -I"$SCR/inc" -I"$VSRC/lib" "$f" -o "$SCR/vobj/$b.o" || exit 2
    done
    ar rcs "$SCR/libvorbis137.a" "$SCR"/vobj/*.o || exit 2
fi
S=$REPO/source/install
gcc -O2 -g -fno-strict-aliasing -Wall -Wextra -Werror -ffp-contract=off -fno-fast-math -I"$VSRC/include" -I"$SCR/inc" \
    -I"$S" "$S/audconv.c" "$S/vorbfast.c" "$S/vsnd.c" "$S/sndpack.c" "$S/vmus.c" "$S/obbman.c" \
    "$REPO/extras/scripts/inst_c45_test.c" "$REPO/extras/scripts/vita_rename_shim.c" -Wl,--wrap=rename \
    -Wl,--wrap=vorbis_book_decodevv_add "$SCR/libvorbis137.a" \
    /usr/lib/x86_64-linux-gnu/libogg.so.0 -lz -lm -lpthread -o "$BIN" || exit 2
A=("$META" "$MAIN" "$PATCH")
V() { "$BIN" vsnd "$1" "${A[@]}" "${@:2}"; }

echo "== 0. reference: the C44 vsnd step ($C44), same compiler flags and libvorbis"
S4=$C44/source/install
gcc -O2 -fno-strict-aliasing -w -ffp-contract=off -fno-fast-math -I"$VSRC/include" -I"$SCR/inc" -I"$S4" \
    "$S4/audconv.c" "$S4/vorbfast.c" "$S4/vsnd.c" "$S4/obbman.c" "$C44/extras/scripts/inst_vsnd_test.c" \
    -Wl,--wrap=vorbis_book_decodevv_add "$SCR/libvorbis137.a" /usr/lib/x86_64-linux-gnu/libogg.so.0 -lz -lm -lpthread \
    -o "$SCR/c44_vsnd" || exit 2
B=$OUT/c44ref/; mkdir -p "$B"
"$SCR/c44_vsnd" run "$B" "${A[@]}" 3 | sed 's/^/  /'
WANT=$(agg "$B")
echo "  C44 reference aggregate md5: $WANT ($(ls "$B/vsnd" | wc -l) files)"
[ "$(ls "$B/vsnd" | wc -l)" = 379 ] && ok "C44 reference built" || bad "C44 reference"

echo "== 1. fresh install, C45 path: 4 threads, side folder, memory hand-off to sndpack"
F=$OUT/fresh/; mkdir -p "$F"
V "$F" 4 pack | tee "$OUT/r1.txt" | sed 's/^/  /'
grep -q '^vsnd rc=0 ' "$OUT/r1.txt" && [ "$(field converted < "$OUT/r1.txt")" = 379 ] && ok "379 converted" || bad "vsnd fresh"
[ "$(field staged < "$OUT/r1.txt")" = 1 ] && [ "$(field fallback < "$OUT/r1.txt")" = 0 ] && ok ".tmp files went through vsnd.part/" || bad "side folder not used"
[ "$(agg "$F")" = $WANT ] && ok "aggregate md5 $WANT (the C44 step)" || bad "aggregate md5 $(agg "$F")"
grep -q '^mem entries=379 equal_to_file=379 ' "$OUT/r1.txt" && ok "379 memory copies, each equal to its file" || bad "memory copies"
grep -q '^pack rc=0 .* from_mem=379 ' "$OUT/r1.txt" && ok "sndpack took all 379 vsnd entries from memory" || bad "sndpack from memory"
ls "$F/vsnd" | grep -q '\.tmp$' && bad ".tmp left in vsnd/" || ok "no .tmp in vsnd/"
[ -e "$F/vsnd.part" ] && bad "vsnd.part/ left" || ok "vsnd.part/ removed at the end"
[ "$(ls "$F/vsnd" | wc -l)" = 379 ] && ok "379 files in vsnd/" || bad "file count $(ls "$F/vsnd" | wc -l)"

echo "== 2. the same with C44 file handling (legacy_io, 3 threads): same bytes, sndpack reads the card"
L=$OUT/legacy/; mkdir -p "$L"
V "$L" 3 legacy pack | tee "$OUT/r2.txt" | sed 's/^/  /'
[ "$(agg "$L")" = $WANT ] && ok "legacy: aggregate md5 $WANT" || bad "legacy md5 $(agg "$L")"
[ "$(field staged < "$OUT/r2.txt")" = 0 ] && grep -q '^pack rc=0 .* from_mem=0 ' "$OUT/r2.txt" && ok "legacy: no side folder, no memory" || bad "legacy path"
cmp -s "$F/vsnd.pak" "$L/vsnd.pak" && ok "vsnd.pak from memory == vsnd.pak from the card ($(md5sum < "$F/vsnd.pak" | cut -c1-8))" || bad "vsnd.pak differs"

echo "== 3. sndpack alone on a copy of vsnd/ (an earlier run's files: no memory copies)"
P=$OUT/packonly/; mkdir -p "$P/vsnd"; cp -p "$F"/vsnd/* "$P/vsnd/"
"$BIN" pack "$P" "${A[@]}" | tee "$OUT/r3.txt" | sed 's/^/  /'
grep -q 'from_mem=0 ' "$OUT/r3.txt" && cmp -s "$P/vsnd.pak" "$F/vsnd.pak" && ok "card path: same vsnd.pak" || bad "pack alone"

echo "== 4. second run: everything present -> skipped, nothing rewritten"
stamp "$F/vsnd" > "$OUT/s4a.txt"
V "$F" 4 pack | tee "$OUT/r4.txt" | sed 's/^/  /'
grep -q '^vsnd rc=1 ' "$OUT/r4.txt" && [ "$(field present < "$OUT/r4.txt")" = 379 ] && ok "rerun skipped (379 present)" || bad "rerun"
grep -q '^pack rc=1 ' "$OUT/r4.txt" && ok "vsnd.pak kept" || bad "pack rerun"
stamp "$F/vsnd" | cmp -s - "$OUT/s4a.txt" && ok "inode/mtime/size of all 379 unchanged" || bad "files rewritten"
[ -e "$F/vsnd.part" ] && bad "skip run made vsnd.part/" || ok "skip run made no side folder"

echo "== 5. cancel after 3 MB of input, then resume: finished files kept, result identical"
C=$OUT/cancel/; mkdir -p "$C"
V "$C" 4 cancel 3000000 | tee "$OUT/r5.txt" | sed 's/^/  /'
grep -q '^vsnd rc=-8 ' "$OUT/r5.txt" && ok "cancelled" || bad "cancel"
k=$(ls "$C/vsnd" | grep -vc '\.tmp$'); echo "  files after cancel: $k"
[ "$k" -gt 0 ] && [ "$k" -lt 379 ] && ok "partial set ($k)" || bad "partial set $k"
ls "$C/vsnd" | grep -q '\.tmp$' && bad "cancel left .tmp in vsnd/" || ok "cancel left no .tmp in vsnd/"
[ -e "$C/vsnd.part" ] && bad "cancel left vsnd.part/" || ok "cancel left no vsnd.part/"
stamp "$C/vsnd" > "$OUT/s5a.txt"
V "$C" 4 | tee "$OUT/r5b.txt" | sed 's/^/  /'
[ "$(field converted < "$OUT/r5b.txt")" = $((379 - k)) ] && [ "$(field present < "$OUT/r5b.txt")" = "$k" ] && ok "resume converted only the $((379 - k)) missing" || bad "resume counts"
[ "$(agg "$C")" = $WANT ] && ok "resumed set: aggregate md5 $WANT" || bad "resumed md5 $(agg "$C")"
stamp "$C/vsnd" | grep -F -f <(cut -d' ' -f1-3 "$OUT/s5a.txt") | wc -l | grep -qx "$k" && ok "the $k earlier files untouched" || bad "earlier files rewritten"

echo "== 6. leftovers of a power cut: vsnd.part/x.tmp and a stale vsnd/<name>.tmp; 5 files missing"
G=$OUT/stale/; mkdir -p "$G/vsnd" "$G/vsnd.part"
for f in "$F"/vsnd/*; do
    case ${f##*/} in arena_loop6.ogg | town_loop_3.ogg | punch_1.ogg | battle.ogg | Fire_Loop18.ogg) continue ;; esac
    cp -p "$f" "$G/vsnd/"
done
head -c 777 /dev/urandom > "$G/vsnd.part/battle.ogg.tmp"
head -c 555 /dev/urandom > "$G/vsnd/arena_loop2.ogg.tmp"
V "$G" 4 | tee "$OUT/r6.txt" | sed 's/^/  /'
[ "$(field converted < "$OUT/r6.txt")" = 5 ] && ok "5 converted" || bad "stale: converted $(field converted < "$OUT/r6.txt")"
[ "$(agg "$G")" = $WANT ] && ok "aggregate md5 $WANT" || bad "stale md5"
[ -e "$G/vsnd.part" ] && bad "vsnd.part/ with the leftover kept" || ok "leftover in vsnd.part/ removed with the folder"
[ "$(stat -c %s "$G/vsnd/arena_loop2.ogg.tmp")" = 555 ] && ok "stale vsnd/<name>.tmp of a valid file left alone (as in C44)" || bad "stale vsnd .tmp"

echo "== 7. damaged + truncated outputs (names present): removed and rebuilt, the rest untouched"
R=$OUT/repair/; mkdir -p "$R/vsnd"; cp -p "$F"/vsnd/* "$R/vsnd/"
printf 'X' | dd of="$R/vsnd/punch_1.ogg" bs=1 seek=20 conv=notrunc status=none
head -c 3000 "$F/vsnd/battle.ogg" > "$R/vsnd/battle.ogg"
t1=$(stat -c %Y.%i "$R/vsnd/arena_loop2.ogg")
V "$R" 4 | tee "$OUT/r7.txt" | sed 's/^/  /'
[ "$(field converted < "$OUT/r7.txt")" = 2 ] && [ "$(agg "$R")" = $WANT ] && ok "2 rebuilt, md5 $WANT" || bad "repair"
[ "$(stat -c %Y.%i "$R/vsnd/arena_loop2.ogg")" = "$t1" ] && ok "good file untouched" || bad "good file rewritten"

echo "== 8. force over a complete set (every name exists: remove + rename)"
V "$R" 4 force | tee "$OUT/r8.txt" | sed 's/^/  /'
[ "$(field converted < "$OUT/r8.txt")" = 379 ] && [ "$(agg "$R")" = $WANT ] && ok "force: 379, md5 $WANT" || bad "force"
ls "$R/vsnd" | grep -q '\.tmp$' && bad "force left .tmp" || ok "force left no .tmp"

echo "== 9. no side folder possible (a file is named vsnd.part): C44 same-folder .tmp, same bytes"
N=$OUT/nostage/; mkdir -p "$N"; echo keep > "$N/vsnd.part"
V "$N" 4 | tee "$OUT/r9.txt" | sed 's/^/  /'
[ "$(field staged < "$OUT/r9.txt")" = 0 ] && [ "$(agg "$N")" = $WANT ] && ok "staged=0, md5 $WANT" || bad "no side folder"
[ "$(cat "$N/vsnd.part")" = keep ] && ok "the file vsnd.part untouched" || bad "vsnd.part file changed"
ls "$N/vsnd" | grep -q '\.tmp$' && bad ".tmp left" || ok "no .tmp left"

echo "== 10. side folder refuses files (read-only): falls back during the run, same bytes"
W=$OUT/rofold/; mkdir -p "$W/vsnd.part"; chmod 555 "$W/vsnd.part"
V "$W" 4 | tee "$OUT/r10.txt" | sed 's/^/  /'
chmod 755 "$W/vsnd.part" 2>/dev/null
[ "$(field fallback < "$OUT/r10.txt")" = 1 ] && [ "$(agg "$W")" = $WANT ] && ok "fallback=1 ($(field why < "$OUT/r10.txt")...), md5 $WANT" || bad "fallback"
ls "$W/vsnd" | grep -q '\.tmp$' && bad ".tmp left" || ok "no .tmp left"

echo "== 11. card operations per file (strace, 1 thread, fresh folder)"
for mode in c45 legacy; do
    D=$OUT/strace_$mode/; mkdir -p "$D"
    x=nocheck; [ $mode = legacy ] && x=legacy
    strace -f -qq -e trace=openat,write,lseek,rename,unlink,getdents64,close,mkdir,rmdir,pread64 -o "$SCR/strace_$mode.txt" \
        "$BIN" vsnd "$D" "${A[@]}" 1 $x > /dev/null
    python3 -I - "$SCR/strace_$mode.txt" "$D" $mode <<'EOF'
import sys, re, collections
lines = open(sys.argv[1]).read().splitlines()
d = sys.argv[2]
c = collections.Counter()
for l in lines:
    m = re.match(r'\d+\s+(\w+)\((.*)', l)
    if not m: continue
    call, args = m.groups()
    if call == 'openat' and d in args:
        c['create' if 'O_CREAT' in args else 'open_out'] += 1
    elif call in ('rename', 'unlink', 'mkdir', 'rmdir') and d in args:
        c[call] += 1
    elif call == 'getdents64':
        c['getdents'] += 1
    elif call in ('write', 'lseek', 'pread64'):
        c[call] += 1
print('  %-6s per 379 files: create %d, open(check) %d, write %d, lseek %d, unlink %d, rename %d, mkdir %d, rmdir %d, '
      'getdents %d, pread %d' % (sys.argv[3], c['create'], c['open_out'], c['write'], c['lseek'], c['unlink'], c['rename'],
      c['mkdir'], c['rmdir'], c['getdents'], c['pread64']))
EOF
    [ "$(agg "$D")" = $WANT ] && ok "$mode under strace: md5 $WANT" || bad "$mode strace md5"
done

echo "== 12. vmus: C45 (4 threads, 256 KB reads, 512 KB writes) and C44 handling (3 threads), vs the C43/C44 host output"
M1=$OUT/vmus45/; mkdir -p "$M1"
"$BIN" vmus "$M1" "${A[@]}" 4 | tee "$OUT/r12a.txt" | sed 's/^/  /'
M2=$OUT/vmus44/; mkdir -p "$M2"
"$BIN" vmus "$M2" "${A[@]}" 3 legacy | tee "$OUT/r12b.txt" | sed 's/^/  /'
ref=$(cd "$REFM" && md5sum * | sort -k2 | md5sum | cut -c1-32)
a=$(cd "$M1/vmus" && md5sum * | sort -k2 | md5sum | cut -c1-32)
b=$(cd "$M2/vmus" && md5sum * | sort -k2 | md5sum | cut -c1-32)
echo "  aggregate md5: reference $ref, C45 $a, C44 handling $b"
[ "$a" = "$ref" ] && [ "$b" = "$ref" ] && ok "vmus: 75 files byte-identical to the C43/C44 host output (both paths)" || bad "vmus differs"
[ "$(field threads < "$OUT/r12a.txt")" = 4 ] && [ "$(field converted < "$OUT/r12a.txt")" = 75 ] && ok "4 threads, 75 converted" || bad "vmus counters"
ls "$M1/vmus" | grep -q '\.tmp$' && bad "vmus .tmp left" || ok "no vmus .tmp left"

echo "== 13. vmus: cancel after 40 MB written, resume: identical, finished tracks untouched"
M3=$OUT/vmuscancel/; mkdir -p "$M3"
"$BIN" vmus "$M3" "${A[@]}" 4 cancel 40000000 | tee "$OUT/r13.txt" | sed 's/^/  /'
grep -q '^vmus rc=-8 ' "$OUT/r13.txt" && ok "cancelled" || bad "vmus cancel"
ls "$M3/vmus" | grep -q '\.tmp$' && bad "cancel left .tmp" || ok "cancel left no .tmp"
k=$(ls "$M3/vmus" | wc -l); stamp "$M3/vmus" > "$OUT/s13.txt"
"$BIN" vmus "$M3" "${A[@]}" 4 | tee "$OUT/r13b.txt" | sed 's/^/  /'
c=$(cd "$M3/vmus" && md5sum * | sort -k2 | md5sum | cut -c1-32)
[ "$c" = "$ref" ] && [ "$(field present < "$OUT/r13b.txt")" = "$k" ] && ok "resume: $k kept, rest converted, md5 = reference" || bad "vmus resume"
stamp "$M3/vmus" | grep -F -f <(cut -d' ' -f1-3 "$OUT/s13.txt") | wc -l | grep -qx "$k" && ok "the $k finished tracks untouched" || bad "finished tracks rewritten"

echo "fails=$fails"
exit $((fails != 0))

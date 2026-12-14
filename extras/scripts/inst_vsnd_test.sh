#!/bin/bash
# Host test suite of the installer step "vsnd" (source/install/vsnd.c + audconv.c + obbman.c).
# usage: inst_vsnd_test.sh META_DIR MAIN_OBB PATCH_OBB REF_DATA_DIR OUT_DIR SCRATCH_DIR
#   META_DIR:     folder with obbman.txt (extras/scripts/make_obbman.py), trailing '/'
#   REF_DATA_DIR: a data folder with today's vsnd/ (ffmpeg-made reference outputs), trailing '/'
#   OUT_DIR:      test output root (created), SCRATCH_DIR: ffmpeg PCM, logs and the test binary
# Needs host ffmpeg (8.0.1 made the references), gcc, libvorbis 1.3.7 runtime (.so) and the Vorbis/Ogg
# headers of the VitaSDK. Reads the inputs only. Heavy: run it alone.
set -u
META=$1 MAIN=$2 PATCH=$3 REF=$4 OUT=$5 SCR=$6
REPO=$(cd "$(dirname "$0")/../.." && pwd)
VITASDK=${VITASDK:?set VITASDK to a softfp VitaSDK}
LIBDIR=${LIBDIR:-/usr/lib/x86_64-linux-gnu}
BIN=$SCR/inst_vsnd_test
fails=0
ok() { echo "PASS $*"; }
bad() { echo "FAIL $*"; fails=$((fails + 1)); }

# every run writes into a new folder under OUT (nothing is deleted)
OUT=$OUT/run-$(date +%Y%m%d-%H%M%S)
mkdir -p "$OUT" "$SCR/inc" "$SCR/ogg" "$SCR/ff" "$SCR/my" "$SCR/enc" || exit 2
# only the Vorbis/Ogg headers of the SDK (its libc headers must not shadow glibc's)
cp -r "$VITASDK/arm-vita-eabi/include/vorbis" "$VITASDK/arm-vita-eabi/include/ogg" "$SCR/inc/" || exit 2
gcc -O2 -Wall -Wextra -ffp-contract=off -fno-fast-math -I"$REPO/source/install" -I"$SCR/inc" \
    "$REPO/source/install/audconv.c" "$REPO/source/install/vsnd.c" "$REPO/source/install/obbman.c" \
    "$REPO/source/install/vorbfast.c" "$REPO/extras/scripts/inst_vsnd_test.c" -Wl,--wrap=vorbis_book_decodevv_add \
    "$LIBDIR/libvorbis.so.0" "$LIBDIR/libogg.so.0" -lz -lm -lpthread -o "$BIN" || exit 2
"$BIN" bank

"$BIN" list "$META" > "$SCR/list.txt" || exit 2
n=$(wc -l < "$SCR/list.txt")
[ "$n" = 379 ] && ok "manifest lists 379 main/Sounds/<name>.ogg" || bad "manifest lists $n sounds"

echo "== 1. encoder alone: ffmpeg's s16 PCM -> our IMA writer, cmp with the reference file"
: > "$SCR/enc.txt"
while read -r name size; do
    "$BIN" extract "$META" "$MAIN" "$PATCH" "$name" "$SCR/ogg/$name" || { bad "extract $name"; continue; }
    ffmpeg -nostdin -loglevel error -y -i "$SCR/ogg/$name" -ac 1 -ar 22050 -f s16le "$SCR/ff/$name.s16" || bad "ffmpeg $name"
    "$BIN" enc "$SCR/ff/$name.s16" 1 "$SCR/enc/$name"
    if cmp -s "$SCR/enc/$name" "$REF/vsnd/$name"; then echo "$name exact"; else
        echo "$name differ $(cmp "$SCR/enc/$name" "$REF/vsnd/$name" 2>&1 | head -1)"; fi >> "$SCR/enc.txt"
done < "$SCR/list.txt"
ex=$(grep -c ' exact$' "$SCR/enc.txt")
echo "  byte-exact: $ex / $n"
grep ' differ' "$SCR/enc.txt" | sed 's/^/  /'
# a difference may only be the 'fact' count (bytes 49-52) of ffmpeg's muxer
nd=$(grep ' differ' "$SCR/enc.txt" | grep -vc 'byte 49,')
[ "$nd" = 0 ] && ok "encoder: every file byte-exact or differing only in 'fact'" || bad "encoder: $nd files differ elsewhere"
for name in $(grep ' differ' "$SCR/enc.txt" | cut -d' ' -f1); do
    python3 -I - "$SCR/enc/$name" "$REF/vsnd/$name" <<'EOF'
import sys
a = open(sys.argv[1], 'rb').read(); b = open(sys.argv[2], 'rb').read()
d = [i for i in range(min(len(a), len(b))) if a[i] != b[i]]
print('  %s: size %d/%d, differing bytes at %s, fact %d vs %d' % (sys.argv[1].split('/')[-1], len(a), len(b),
      d[:8], int.from_bytes(a[48:52], 'little'), int.from_bytes(b[48:52], 'little')))
EOF
done

echo "== 2. front end (libvorbis + swr model) vs ffmpeg's s16 PCM"
: > "$SCR/pcm.txt"
while read -r name size; do
    info=$("$BIN" pcm "$META" "$MAIN" "$PATCH" "$name" "$SCR/my/$name.s16")
    c=$("$BIN" pcmcmp "$SCR/ff/$name.s16" "$SCR/my/$name.s16")
    echo "$info | $c" >> "$SCR/pcm.txt"
done < "$SCR/list.txt"
python3 -I - "$SCR/pcm.txt" <<'EOF'
import sys, re, collections
g = collections.defaultdict(list)
for l in open(sys.argv[1]):
    m = re.search(r'in=(\d)/(\d+) .*?([\d.]+) ms \| frames (\d+) (\d+) d=(-?\d+) maxdiff (\d+) ndiff (\d+) snr ([\d.]+)', l)
    ch, rate, ms, na, nb, d, md, nd, snr = m.groups()
    g['%s ch %s Hz' % (ch, rate)].append((int(d), int(md), int(nd), float(snr), int(na), float(ms)))
tot = [0, 0, 0.0]
for k, v in sorted(g.items()):
    print('  %-14s files %3d  frame-count diff %s  max|diff| %d  differing samples %d / %d  min SNR %.1f dB  decode %.0f ms'
          % (k, len(v), sorted(set(x[0] for x in v)), max(x[1] for x in v), sum(x[2] for x in v),
             sum(x[4] for x in v), min(x[3] for x in v), sum(x[5] for x in v)))
    tot[0] += sum(x[4] for x in v); tot[1] += sum(x[2] for x in v); tot[2] += sum(x[5] for x in v)
print('  all: %d samples, %d differ (%.3f %%), single-thread host decode+resample %.2f s' % (tot[0], tot[1], 100.0 * tot[1] / tot[0], tot[2] / 1000))
EOF
bad_len=$(grep -c 'd=[1-9-]' "$SCR/pcm.txt")
[ "$bad_len" = 0 ] && ok "front end: every sample count equal to ffmpeg's" || bad "front end: $bad_len files with another count"
big=$(grep -Ec 'maxdiff ([2-9]|[1-9][0-9])' "$SCR/pcm.txt")
[ "$big" = 0 ] && ok "front end: max |diff| <= 1 LSB everywhere" || bad "front end: $big files with |diff| > 1"

echo "== 3. the step, 3 threads, empty folder"
D=$OUT/fresh/; mkdir -p "$D"
/usr/bin/time -f "  time: %e s wall, %U s user, %M KB max RSS" "$BIN" run "$D" "$META" "$MAIN" "$PATCH" 3
ls "$D/vsnd" | grep -c . | sed 's/^/  files: /'
du -b -s "$D/vsnd" | sed 's/^/  bytes: /'
ls "$D/vsnd" | grep -q '\.tmp$' && bad ".tmp left" || ok "no .tmp left"
: > "$SCR/out.txt"
while read -r name size; do
    echo "$name $("$BIN" wavcmp "$D/vsnd/$name" "$REF/vsnd/$name" "$SCR/ff/$name.s16")" >> "$SCR/out.txt"
done < "$SCR/list.txt"
python3 -I - "$SCR/out.txt" "$SCR/pcm.txt" > "$SCR/out.log" <<'EOF'
import sys, re
rate = {}
for l in open(sys.argv[2]):
    rate[l.split()[0]] = re.search(r'in=\d/(\d+)', l).group(1)
rows = []
for l in open(sys.argv[1]):
    name = l.split()[0]
    m = re.search(r'hdr_eq (\d) size (\d+) (\d+) same (\d) fact (\d+) (\d+) d=(-?\d+) bytes_eq (\d) snr_ours ([\d.]+) snr_ref ([\d.]+) dsnr (-?[\d.]+)', l)
    rows.append((name, rate[name]) + tuple(float(x) for x in m.groups()))
print('  header bytes equal (except lengths): %d / %d' % (sum(r[2] == 1 for r in rows), len(rows)))
print('  file size equal: %d / %d   byte-identical files: %d' % (sum(r[5] == 1 for r in rows), len(rows), sum(r[9] == 1 for r in rows)))
for rt in sorted(set(r[1] for r in rows)):
    v = [r for r in rows if r[1] == rt]
    print('  %s Hz: files %d, size equal %d, fact diffs %s, SNR(ours vs ffmpeg PCM) - SNR(ref vs ffmpeg PCM): min %.2f max %.2f dB'
          % (rt, len(v), sum(r[5] == 1 for r in v), sorted(set(int(r[8]) for r in v)), min(r[12] for r in v), max(r[12] for r in v)))
print('  total bytes ours %d ref %d' % (sum(r[3] for r in rows), sum(r[4] for r in rows)))
for r in rows:
    if r[5] != 1:
        print('  size differs: %s (%s Hz) %d vs %d, fact %d vs %d' % (r[0], r[1], r[3], r[4], r[6], r[7]))
bad = [r for r in rows if r[2] != 1 or abs(r[12]) > 1.0 or r[5] != 1 or (r[8] != 0 and r[8] != -128)]
print('RESULT_BAD %d' % len(bad))
for r in bad:
    print('  bad: %s' % (r,))
EOF
cat "$SCR/out.log"
grep -q . "$SCR/out.txt" || bad "no compare output"
grep -q '^RESULT_BAD 0' "$SCR/out.log" && ok "outputs: headers, sizes, fact (except ffmpeg's +128 on 3 files), SNR within 1 dB" || bad "outputs differ from the reference beyond the tolerance"

echo "== 4. second run: everything present -> skipped"
"$BIN" run "$D" "$META" "$MAIN" "$PATCH" 3 | sed 's/^/  /' | tee "$SCR/r4.txt"
grep -q '^  rc=1 ' "$SCR/r4.txt" && ok "rerun skipped" || bad "rerun not skipped"
"$BIN" missing "$D" "$META" | grep -q 'missing=0' && ok "missing=0 on our output" || bad "missing on our output"
"$BIN" missing "$REF" "$META" | sed 's/^/  reference folder: /'
"$BIN" missing "$REF" "$META" | grep -q 'missing=0' && ok "reference (ffmpeg-made) folder accepted without reconversion" || bad "reference folder rejected"

echo "== 5. damaged + truncated output and a stale .tmp: only those rebuilt"
R=$OUT/repair/; mkdir -p "$R/vsnd"
cp "$D"/vsnd/* "$R/vsnd/"
printf 'X' | dd of="$R/vsnd/punch_1.ogg" bs=1 seek=20 conv=notrunc status=none
head -c 3000 "$D/vsnd/battle.ogg" > "$R/vsnd/battle.ogg"
head -c 777 /dev/urandom > "$R/vsnd/arena_loop2.ogg.tmp"
"$BIN" missing "$R" "$META" | sed 's/^/  /'
"$BIN" missing "$R" "$META" | grep -q 'missing=2' && ok "2 bad files found" || bad "bad files not found"
t1=$(stat -c %Y.%i "$R/vsnd/arena_loop2.ogg")
"$BIN" run "$R" "$META" "$MAIN" "$PATCH" 3 | sed 's/^/  /'
cmp -s "$R/vsnd/punch_1.ogg" "$D/vsnd/punch_1.ogg" && cmp -s "$R/vsnd/battle.ogg" "$D/vsnd/battle.ogg" && ok "repaired files identical to the fresh run" || bad "repair differs"
[ "$(stat -c %Y.%i "$R/vsnd/arena_loop2.ogg")" = "$t1" ] && ok "good file untouched" || bad "good file rewritten"

echo "== 6. threads 1 (determinism + time)"
T=$OUT/t1/; mkdir -p "$T"
/usr/bin/time -f "  time: %e s wall, %U s user, %M KB max RSS" "$BIN" run "$T" "$META" "$MAIN" "$PATCH" 1
diff -rq "$T/vsnd" "$D/vsnd" > /dev/null && ok "1 thread == 3 threads, byte for byte" || bad "thread count changes output"
md5sum "$D"/vsnd/* | sed "s|$D/vsnd/||" | sort -k2 | md5sum | sed 's/^/  aggregate md5 (sorted md5sum list) of our vsnd: /'

echo "== 7. cancel, missing OBB, wrong OBB size"
C=$OUT/cancel/; mkdir -p "$C"
"$BIN" run "$C" "$META" "$MAIN" "$PATCH" 3 cancel | sed 's/^/  /' | tee "$SCR/r7.txt"
grep -q 'rc=-8' "$SCR/r7.txt" && ok "cancel returns INST_E_CANCEL" || bad "cancel"
ls "$C/vsnd" | grep -q '\.tmp$' && bad "cancel left .tmp" || ok "cancel left no .tmp"
"$BIN" run "$C" "$META" "$SCR/no-such.obb" "$PATCH" 3 force | sed 's/^/  /' | tee "$SCR/r7b.txt"
grep -q 'rc=-3' "$SCR/r7b.txt" && ok "missing OBB" || bad "missing OBB"
"$BIN" run "$C" "$META" "$PATCH" "$PATCH" 3 force | sed 's/^/  /' | tee "$SCR/r7c.txt"
grep -q 'rc=-5' "$SCR/r7c.txt" && ok "wrong OBB size" || bad "wrong OBB size"

echo "fails=$fails"
exit $((fails != 0))

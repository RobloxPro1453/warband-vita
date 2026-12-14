#!/bin/bash
# Host test of the fast music install: source/install/audconv.c (AUD_F_HALFRATE, s16 and IMA
# speed-ups), vorbfast.c (residue decoder, linked with --wrap like the Vita build) and vmus.c
# (longest track first, statistics).
# usage: inst_vmus_fast_test.sh MAIN_OBB PATCH_OBB OBBMAN_TXT REF_VMUS_DIR VORBIS_SRC OUT_DIR SCRATCH_DIR [quick]
#   OBBMAN_TXT:   the manifest from make_obbman.py (metadata only)
#   REF_VMUS_DIR: a full-rate vmus/ (75 files; ffmpeg-made or installer-made)
#   VORBIS_SRC:   libvorbis-1.3.7 source tree (the version the SDK's libvorbis.a is built from);
#                 built here as a static library so --wrap reaches res0.o -> codebook.o
#   OUT_DIR:      test output root (created); SCRATCH_DIR: binary, objects, PCM of one track at a time
#   quick:        skip the instruction counts and the timing runs
# Reads the inputs only, writes under OUT_DIR and SCRATCH_DIR only (no rm). Needs gcc, host libogg
# runtime, ffmpeg, perf (instruction counts). Heavy: run it alone.
set -u
MAIN=$1 PATCH=$2 MAN=$3 REF=$4 VSRC=$5 OUT=$6 SCR=$7 QUICK=${8:-}
REPO=$(cd "$(dirname "$0")/../.." && pwd)
VITASDK=${VITASDK:?set VITASDK to a softfp VitaSDK}
BIN=$SCR/inst_vmus_fast_test
fails=0
ok() { echo "PASS $*"; }
bad() { echo "FAIL $*"; fails=$((fails + 1)); }
field() { sed -n "s/.* $1=\([^ ]*\).*/\1/p"; }

mkdir -p "$OUT/meta" "$SCR/inc" "$SCR/vobj" || exit 2
cp "$MAN" "$OUT/meta/obbman.txt" || exit 2
cp -r "$VITASDK/arm-vita-eabi/include/ogg" "$SCR/inc/" || exit 2
grep -q 'libVorbis 1.3.7' "$VSRC/lib/info.c" || { echo "not libvorbis 1.3.7: $VSRC"; exit 2; }
for f in "$VSRC"/lib/*.c; do
    b=$(basename "$f" .c)
    case $b in barkmel | psytune | tone | vorbisfile | vorbisenc) continue ;; esac
    gcc -O2 -c -w -I"$VSRC/include" -I"$SCR/inc" -I"$VSRC/lib" "$f" -o "$SCR/vobj/$b.o" || exit 2
done
ar rcs "$SCR/libvorbis137.a" "$SCR"/vobj/*.o || exit 2
# the port's flags for these files: -O2 -fno-strict-aliasing, no fast-math, no contraction
S=$REPO/source/install
gcc -O2 -g -fno-strict-aliasing -Wall -Wextra -Werror -ffp-contract=off -fno-fast-math -I"$VSRC/include" -I"$SCR/inc" \
    -I"$S" "$S/audconv.c" "$S/vorbfast.c" "$S/vmus.c" "$S/obbman.c" "$REPO/extras/scripts/inst_vmus_fast_test.c" \
    -Wl,--wrap=vorbis_book_decodevv_add "$SCR/libvorbis137.a" /usr/lib/x86_64-linux-gnu/libogg.so.0 -lz -lm \
    -lpthread -o "$BIN" || exit 2
A=("$OUT/meta/" "$MAIN" "$PATCH")
run() { "$BIN" run "${A[@]}" "$@"; }
music() { grep ' main/music/' "$MAN" | sed 's,.* main/,,'; }
sounds() { grep ' main/Sounds/[^/]*\.ogg$' "$MAN" | sed 's,.* main/,,'; }

echo "== 1. vorbfast is bit-exact: every game sound, mono 22050 (vsnd's chain), libvorbis vs vorbfast"
n=0 same=0 words=0 slow=0
for nm in $(sounds); do
    n=$((n + 1))
    "$BIN" pcm "${A[@]}" "$nm" 1 22050 c35 "$SCR/a.s16" >/dev/null || { bad "decode $nm"; continue; }
    l=$("$BIN" pcm "${A[@]}" "$nm" 1 22050 fast "$SCR/b.s16") || { bad "decode $nm"; continue; }
    cmp -s "$SCR/a.s16" "$SCR/b.s16" && same=$((same + 1)) || echo "  differs: $nm"
    words=$((words + $(echo "$l" | field vf_words))) slow=$((slow + $(echo "$l" | field vf_slow)))
done
[ "$same" = "$n" ] && ok "sounds: $same/$n PCM identical ($words residue words through vorbfast, $slow on the exact slow path)" ||
    bad "sounds: only $same/$n identical"

echo "== 2. every music track: vorbfast == libvorbis (resampler chain), half-rate length and quality"
: >"$OUT/qual.txt"
nq=0 nqok=0
for nm in $(music); do
    nq=$((nq + 1))
    "$BIN" qual "${A[@]}" "$nm" >>"$OUT/qual.txt" && nqok=$((nqok + 1))
done
[ "$nqok" = "$nq" ] && ok "music: $nqok/$nq bit-exact with vorbfast and the same length at half rate" ||
    bad "music: only $nqok/$nq"
python3 -I - "$OUT/qual.txt" <<'EOF'
import re, sys
rows = [l for l in open(sys.argv[1]) if 'in=2ch/44100Hz' in l or 'in=1ch/44100Hz' in l]
g = lambda p: [float(re.search(p, l).group(1)) for l in rows]
l66, l99, l107 = g(r'LP6\.6k ([-0-9.]+)'), g(r'LP9\.9k ([-0-9.]+)'), g(r'LP10\.7k ([-0-9.]+)')
old, new, delta = g(r'old ([-0-9.]+) dB'), g(r'new ([-0-9.]+) dB'), g(r'delta ([-+0-9.]+)\)')
cl = [int(re.search(r'clipped samples c35 \d+ half (\d+)', l).group(1)) for l in rows]
cla = [int(re.search(r'clipped samples c35 (\d+) half', l).group(1)) for l in rows]
print("  %d tracks at 44100 Hz: half rate vs the C35 chain (half rate moved 1/4 sample back): SNR below 6.6 kHz "
      "min %.1f dB, below 9.9 kHz min %.1f dB, below 10.7 kHz min %.1f dB" % (len(rows), min(l66), min(l99), min(l107)))
print("  IMA ADPCM noise (SNR of the decoded file against its own input): old %.2f..%.2f dB, new %.2f..%.2f dB, "
      "new minus old %+.2f..%+.2f dB (mean %+.3f)" % (min(old), max(old), min(new), max(new), min(delta), max(delta),
                                                    sum(delta) / len(delta)))
print("  clipped samples: C35 chain %d, half rate %d (all tracks)" % (sum(cla), sum(cl)))
# The ADPCM noise of a track is 20..35 dB below its signal; the half-rate difference must stay far
# under it (>= 50 dB) and the ADPCM noise must not grow audibly. It grows a little where the 10.7..11
# kHz band (no longer rolled off by swr) gives the coder more to follow: measured -0.50 dB
# worst (blunt_hit_high_1, a 0.65 s hit), -0.31 dB worst for real music, mean -0.05 dB.
ok = min(l66) >= 50 and min(l99) >= 50 and min(delta) >= -0.6 and sum(delta) / len(delta) >= -0.1
print(("PASS" if ok else "FAIL") + " tolerance: aligned SNR >= 50 dB below 9.9 kHz; ADPCM noise at most 0.6 dB "
      "worse on any track and 0.1 dB on average")
# Review: the same comparison per 8192-frame window (a local click, transient or edge cannot hide
# in the whole-track figure), measured against the old file's own ADPCM noise in that window
seg = [re.search(r'seg9\.9k min ([-0-9.]+) dB at (\d+) \(old IMA noise there ([-0-9.]+) dB\) first ([-0-9.]+) '
                 r'last ([-0-9.]+)', l) for l in rows]
smin = [float(m.group(1)) for m in seg]
marg = [float(m.group(1)) - float(m.group(3)) for m in seg]
edge = [min(float(m.group(4)), float(m.group(5))) for m in seg]
w = min(range(len(rows)), key=lambda i: smin[i])
print("  per window (8192 frames, aligned, below 9.9 kHz): worst %.1f dB (%s), first/last window worst %.1f dB; "
      "worst window vs the old file's ADPCM noise there: at least %.1f dB below it"
      % (min(smin), rows[w].split()[0], min(edge), min(marg)))
ok2 = min(smin) >= 30 and min(edge) >= 30 and min(marg) >= 10
print(("PASS" if ok2 else "FAIL") + " tolerance: every window >= 30 dB (first and last too) and >= 10 dB under the "
      "old file's own ADPCM noise in that window")
sys.exit(0 if ok and ok2 else 1)
EOF
[ $? = 0 ] || fails=$((fails + 1))
grep -v 'in=2ch/44100Hz\|in=1ch/44100Hz' "$OUT/qual.txt" | sed 's/^/  (not half rate) /'

echo "== 3. installer step, 3 threads, half rate: sizes and headers of all 75 files equal to $REF"
D=$OUT/fresh
mkdir -p "$D"
line=$(run "$D/" 3 force); echo "  $line"
[ "$(echo "$line" | cut -d' ' -f1)" = rc=0 ] && [ "$(echo "$line" | field converted)" = 75 ] && ok "75 converted" || bad "run"
[ "$(echo "$line" | field halfrate)" = 74 ] && ok "74 at half rate (the 22050 Hz title track needs no rate change)" ||
    bad "halfrate=$(echo "$line" | field halfrate), expected 74"
nh=0
for f in "$REF"/*; do "$BIN" hdr "$f" "$D/vmus/$(basename "$f")" && nh=$((nh + 1)); done
[ "$nh" = 75 ] && ok "75/75 headers and sizes identical to the reference" || bad "headers/sizes: $nh/75"
[ "$(find "$D" -name '*.tmp' | wc -l)" = 0 ] && ok "no .tmp left" || bad ".tmp left"

echo "== 4. the reference set (old files) is accepted, the new set is accepted, a rerun writes nothing"
mkdir -p "$OUT/refview" && ln -sfn "$REF" "$OUT/refview/vmus"
line=$(run "$OUT/refview/" 3 check); echo "  ref: $line"
[ "$(echo "$line" | cut -d' ' -f1)" = rc=1 ] && ok "old set accepted (75 present)" || bad "old set not accepted"
m1=$(stat -c %Y.%i "$D"/vmus/* | md5sum)
line=$(run "$D/" 3); echo "  rerun: $line"
[ "$(echo "$line" | cut -d' ' -f1)" = rc=1 ] && [ "$(stat -c %Y.%i "$D"/vmus/* | md5sum)" = "$m1" ] &&
    ok "new set accepted, nothing rewritten" || bad "rerun"

echo "== 5. an independent reader (ffmpeg) decodes the new files: frame count = header, peak level like the old file"
for nm in ambushed_by_khergit.ogg blunt_hit_high_1.ogg calm_night_2.ogg; do
    fr_new=$(ffmpeg -v error -nostdin -f wav -i "$D/vmus/$nm" -f s16le - | wc -c)
    fr_old=$(ffmpeg -v error -nostdin -f wav -i "$REF/$nm" -f s16le - | wc -c)
    vn=$(ffmpeg -v info -nostdin -f wav -i "$D/vmus/$nm" -af volumedetect -f null - 2>&1 | sed -n 's/.*max_volume: //p')
    vo=$(ffmpeg -v info -nostdin -f wav -i "$REF/$nm" -af volumedetect -f null - 2>&1 | sed -n 's/.*max_volume: //p')
    [ "$fr_new" = "$fr_old" ] && ok "$nm: $((fr_new / 4)) frames both, max volume new $vn, old $vo" || bad "$nm: $fr_new vs $fr_old bytes"
done

echo "== 6. cancel after 40 MB, resume: finished tracks kept, the rest converted, result identical"
C=$OUT/cancel
mkdir -p "$C"
line=$(run "$C/" 3 cancel41943040); echo "  $line"
[ "$(echo "$line" | cut -d' ' -f1)" = rc=-8 ] && ok "cancelled" || bad "cancel rc"
[ "$(find "$C" -name '*.tmp' | wc -l)" = 0 ] && ok "no .tmp left" || bad ".tmp left"
done_n=$(ls "$C/vmus" | wc -l)
line=$(run "$C/" 3); echo "  resume: $line"
[ "$(echo "$line" | field converted)" = $((75 - done_n)) ] && ok "resume converted the other $((75 - done_n))" || bad "resume"
diff -rq "$C/vmus" "$D/vmus" >/dev/null && ok "after resume identical to the fresh run (deterministic)" || bad "resume result differs"

echo "== 7. switches: full (C35 chain) and nofast still produce the old-format files"
F=$OUT/full
mkdir -p "$F"
line=$(run "$F/" 3 force full nofast); echo "  $line"
nh=0
for f in "$REF"/*; do "$BIN" hdr "$f" "$F/vmus/$(basename "$f")" && nh=$((nh + 1)); done
[ "$(echo "$line" | field halfrate)" = 0 ] && [ "$nh" = 75 ] && ok "vmusfull + novorbfast: 75 files, 0 at half rate" || bad "full mode"

if [ -z "$QUICK" ]; then
    echo "== 8. work per mode, one thread, the 74 tracks of the music phase (instructions, user space)"
    names=$(music | grep -v mount_and_blade_title_screen)
    for mode in c35 fast half; do
        perf stat -x, -e instructions:u -o "$OUT/perf_$mode.txt" "$BIN" bench "${A[@]}" $mode $names >"$OUT/bench_$mode.txt" || bad "bench $mode"
        echo "  $mode: $(cat "$OUT/bench_$mode.txt"), $(grep instructions "$OUT/perf_$mode.txt" | cut -d, -f1) instructions"
    done
    ic=$(grep instructions "$OUT/perf_c35.txt" | cut -d, -f1) ih=$(grep instructions "$OUT/perf_half.txt" | cut -d, -f1)
    python3 -I -c "import sys; c,h=int(sys.argv[1]),int(sys.argv[2]); print('  half / c35 = %.3f -> device music phase 358 s * %.3f = %.0f s (the C42b measurement scaled by work)' % (h/c, h/c, 358*h/c))" "$ic" "$ih"

    echo "== 9. wall time on this host, 3 threads: C35 chain vs C43"
    W=$OUT/wall
    mkdir -p "$W/a" "$W/b"
    echo "  C35: $(run "$W/a/" 3 force full nofast | grep -o 'wall=[^ ]*')"
    echo "  C43: $(run "$W/b/" 3 force | grep -o 'wall=[^ ]*.*vf_slow=[0-9]*')"
fi

echo "== $fails failure(s)"
exit $((fails > 0))

#!/bin/bash
# Host test suite of the installer step "vmus" (source/install/vmus.c + audconv.c + obbman.c).
# usage: inst_vmus_test.sh MAIN_OBB PATCH_OBB OBBMAN_TXT REF_VMUS_DIR OUT_DIR SCRATCH_DIR [quick]
#   OBBMAN_TXT:   the manifest from make_obbman.py (metadata only)
#   REF_VMUS_DIR: today's ffmpeg-made vmus/ (75 files)
#   OUT_DIR:      test output root (created); SCRATCH_DIR: binary, headers, one track's PCM at a time
#   quick:        skip the single-thread timing run
# Reads the inputs only, writes under OUT_DIR and SCRATCH_DIR only. Needs host ffmpeg (the same
# 8.0.1 that made the references) and the host's libvorbis 1.3.7 runtime. Heavy: run it alone.
# This suite checks the full-rate chain (resampler), so its runs use VMUS_TEST_MODE=full; the
# half-rate chain the installer now uses is checked by inst_vmus_fast_test.sh. vorbfast.c is linked
# (--wrap) but stays inactive here: the shared libvorbis calls its own codebook code internally.
export VMUS_TEST_MODE=full
set -u
MAIN=$1 PATCH=$2 MAN=$3 REF=$4 OUT=$5 SCR=$6 QUICK=${7:-}
REPO=$(cd "$(dirname "$0")/../.." && pwd)
VITASDK=${VITASDK:?set VITASDK to a softfp VitaSDK}
BIN=$SCR/inst_vmus_test
LIB=/usr/lib/x86_64-linux-gnu
fails=0
ok() { echo "PASS $*"; }
bad() { echo "FAIL $*"; fails=$((fails + 1)); }
field() { sed -n "s/.* $1=\([^ ]*\).*/\1/p"; }
run() { "$BIN" run "$OUT/meta/" "$MAIN" "$PATCH" "$@"; }
noleft() { local n; n=$(find "$1" -name '*.tmp' | wc -l); [ "$n" = 0 ] && ok "no .tmp left in $1" || bad "$n .tmp left in $1"; }

mkdir -p "$OUT/meta" "$SCR/inc" || exit 2
cp "$MAN" "$OUT/meta/obbman.txt" || exit 2
# the SDK's ogg/vorbis headers are portable (stdint types); the host has only the runtime libraries
cp -r "$VITASDK/arm-vita-eabi/include/ogg" "$VITASDK/arm-vita-eabi/include/vorbis" "$SCR/inc/" || exit 2
gcc -O2 -g -Wall -Wextra -ffp-contract=off -I"$SCR/inc" -I"$REPO/source/install" \
    "$REPO/source/install/vmus.c" "$REPO/source/install/obbman.c" "$REPO/source/install/vorbfast.c" \
    "$REPO/extras/scripts/inst_vmus_test.c" -Wl,--wrap=vorbis_book_decodevv_add \
    "$LIB/libvorbisfile.so.3" "$LIB/libvorbis.so.0" "$LIB/libogg.so.0" -lz -lm -lpthread -o "$BIN" || exit 2

# ffmpeg's s16 PCM of a track, read from the OBB range (the ffmpeg chain the reference files were made with)
ffpcm() { # name out.s16
    local row; row=$(grep -m1 " main/music/$1\$" "$MAN")
    local slot off size; read -r _ slot off size _ <<<"$row"
    local obb=$MAIN; [ "$slot" = patch ] && obb=$PATCH
    dd if="$obb" iflag=skip_bytes,count_bytes skip="$off" count="$size" status=none |
        ffmpeg -loglevel error -nostdin -i pipe:0 -ac 2 -ar 22050 -f s16le - >"$2"
}
names() { grep ' main/music/' "$MAN" | sed 's,.* main/music/,,'; }

echo "== 1. fresh conversion, 3 threads"
D=$OUT/fresh
mkdir -p "$D"
line=$(run "$D/" 3 force); echo "  $line"; run_speed=$(echo "$line" | sed -n 's/.*wall=\([0-9.]*\)s.*/\1/p')
[ "$(echo "$line" | cut -d' ' -f1)" = rc=0 ] && ok "run rc=0" || bad "run"
[ "$(echo "$line" | field converted)" = 75 ] && ok "75 converted" || bad "converted"
[ "$(ls "$D/vmus" | wc -l)" = 75 ] && ok "75 files" || bad "file count"
tot=$(cat "$D"/vmus/* | wc -c); reft=$(cat "$REF"/* | wc -c)
[ "$tot" = "$reft" ] && ok "total size $tot B == reference" || bad "total size $tot != $reft"
noleft "$D"

echo "== 2. per track: header/size, encoder exactness on ffmpeg PCM, decoder PCM tolerance, ADPCM SNR"
: >"$OUT/tracks.txt"
nexact=0 nhdr=0 npcm=0 n=0
for nm in $(names); do
    n=$((n + 1))
    ffpcm "$nm" "$SCR/pcm.s16"
    e=$("$BIN" cmpenc "$REF/$nm" 2 <"$SCR/pcm.s16") && nexact=$((nexact + 1))
    a=$("$BIN" audit "$D/vmus/$nm" "$REF/$nm" <"$SCR/pcm.s16") && nhdr=$((nhdr + 1))
    p=$("$BIN" pcmcmp "$OUT/meta/" "$MAIN" "$PATCH" "$nm" <"$SCR/pcm.s16") && npcm=$((npcm + 1))
    printf '%s\n  enc: %s\n  wav: %s\n  pcm: %s\n' "$nm" "$e" "$a" "$p" >>"$OUT/tracks.txt"
done
rm -f "$SCR/pcm.s16"
[ $nexact = $n ] && ok "encoder byte-exact on ffmpeg PCM: $nexact/$n" || bad "encoder exact only $nexact/$n"
[ $nhdr = $n ] && ok "header and size equal to the reference: $nhdr/$n" || bad "header/size only $nhdr/$n"
[ $npcm = $n ] && ok "decoder chain: same frame count as ffmpeg: $npcm/$n" || bad "pcm frame count only $npcm/$n"
python3 -I - "$OUT/tracks.txt" <<'EOF'
import re, sys
t = open(sys.argv[1]).read()
diff = [float(x) for x in re.findall(r'samples differing ([0-9.]+)%', t)]
mx = [int(x) for x in re.findall(r'max\|d\|=(\d+)', t)]
snr = [float(x) for x in re.findall(r'\| samples.*SNR=([0-9.inf]+) dB', t)]
dl = [float(x) for x in re.findall(r'\(delta ([-+0-9.]+)\)', t)]
sref = [float(x) for x in re.findall(r'SNR ref ([0-9.]+) dB', t)]
sor = [float(x) for x in re.findall(r'ours vs ref decoded: SNR ([0-9.]+) dB', t)]
print("  decoder PCM vs ffmpeg PCM: samples differing %.4f%% mean, %.4f%% worst; max|d| %d; SNR worst %.1f dB"
      % (sum(diff) / len(diff), max(diff), max(mx), min(snr)))
print("  ADPCM vs ffmpeg PCM: reference SNR %.2f..%.2f dB; ours minus reference: %+.3f..%+.3f dB (mean %+.4f)"
      % (min(sref), max(sref), min(dl), max(dl), sum(dl) / len(dl)))
print("  ours vs reference, both decoded: SNR %.1f..%.1f dB" % (min(sor), max(sor)))
ok = max(mx) <= 2 and min(snr) >= 80 and min(dl) >= -0.05
print(("PASS" if ok else "FAIL") + " tolerance: decoder max|d| <= 2 LSB, PCM SNR >= 80 dB, ADPCM SNR not worse than ffmpeg's by > 0.05 dB")
EOF
[ $? = 0 ] || fails=$((fails + 1))

echo "== 3. post-decoder chain (rematrix, resampler, s16) on ffmpeg's own float decode"
for nm in mount_and_blade_title_screen.ogg blunt_hit_high_1.ogg ambushed_by_nord.ogg; do
    row=$(grep -m1 " main/music/$nm\$" "$MAN"); read -r _ _ off size _ <<<"$row"
    dd if="$MAIN" iflag=skip_bytes,count_bytes skip="$off" count="$size" status=none >"$SCR/src.ogg"
    info=$(ffprobe -v error -select_streams a:0 -show_entries stream=channels,sample_rate -of csv=p=0 "$SCR/src.ogg")
    rate=${info%,*} ch=${info#*,}
    ffmpeg -loglevel error -nostdin -i "$SCR/src.ogg" -f f32le - >"$SCR/f.f32"
    ffmpeg -loglevel error -nostdin -i "$SCR/src.ogg" -ac 2 -ar 22050 -f s16le - >"$SCR/pcm.s16"
    echo "  $nm: $("$BIN" floatcmp "$ch" "$rate" "$SCR/f.f32" <"$SCR/pcm.s16")"
done
rm -f "$SCR/src.ogg" "$SCR/f.f32" "$SCR/pcm.s16"

echo "== 4. second run: all present -> skipped, nothing rewritten"
m1=$(stat -c %Y.%i "$D"/vmus/* | md5sum)
line=$(run "$D/" 3); echo "  $line"
[ "$(echo "$line" | cut -d' ' -f1)" = rc=1 ] && ok "rerun rc=1" || bad "rerun"
[ "$(stat -c %Y.%i "$D"/vmus/* | md5sum)" = "$m1" ] && ok "files untouched" || bad "files rewritten"

echo "== 5. today's ffmpeg-made files are accepted as they are (check only, writes nothing)"
mkdir -p "$OUT/refview" && ln -sfn "$REF" "$OUT/refview/vmus"
line=$(run "$OUT/refview/" 3 check); echo "  $line"
[ "$(echo "$line" | cut -d' ' -f1)" = rc=1 ] && ok "reference vmus accepted (75 present)" || bad "reference not accepted"
V3K=${VITA3K_DATA:-$HOME/.local/share/Vita3K/Vita3K/ux0/data/warband}/
if [ -d "$V3K/vmus" ]; then
    line=$(run "$V3K" 3 check); echo "  Vita3K: $line"
    [ "$(echo "$line" | cut -d' ' -f1)" = rc=1 ] && ok "Vita3K vmus accepted" || bad "Vita3K vmus not accepted"
fi

echo "== 6. resume: truncated file, wrong-length file, stale .tmp -> only those two converted"
R=$OUT/resume
mkdir -p "$R/vmus"
cp -p "$D"/vmus/* "$R/vmus/"
head -c 1000000 "$D/vmus/ambushed_by_nord.ogg" >"$R/vmus/ambushed_by_nord.ogg"
cat "$D/vmus/armorer.ogg" "$D/vmus/armorer.ogg" | head -c "$(($(stat -c %s "$D/vmus/armorer.ogg") + 1024))" >"$R/vmus/armorer.ogg"
head -c 4096 /dev/urandom >"$R/vmus/calm_night_2.ogg.tmp"
line=$(run "$R/" 3 check); echo "  check: $line"
[ "$(echo "$line" | field todo)" = 2 ] && ok "check: 2 to do" || bad "check todo"
m1=$(stat -c %Y.%i "$R/vmus/calm_night_2.ogg")
line=$(run "$R/" 3); echo "  $line"
[ "$(echo "$line" | field converted)" = 2 ] && ok "2 converted" || bad "resume converted"
cmp -s "$R/vmus/ambushed_by_nord.ogg" "$D/vmus/ambushed_by_nord.ogg" && cmp -s "$R/vmus/armorer.ogg" "$D/vmus/armorer.ogg" &&
    ok "repaired files identical to the fresh run" || bad "repaired files differ"
[ "$(stat -c %Y.%i "$R/vmus/calm_night_2.ogg")" = "$m1" ] && ok "other files untouched" || bad "other files rewritten"
[ -e "$R/vmus/calm_night_2.ogg.tmp" ] && echo "  (stale .tmp of a finished track stays; overwritten only when that track is converted)"

echo "== 7. title only (phase 1), then the rest; single thread is deterministic like 3 threads"
T=$OUT/title
mkdir -p "$T"
line=$(run "$T/" 1 title); echo "  $line"
[ "$(echo "$line" | field converted)" = 1 ] && [ "$(ls "$T/vmus")" = mount_and_blade_title_screen.ogg ] &&
    ok "title only" || bad "title only"
cmp -s "$T/vmus/mount_and_blade_title_screen.ogg" "$D/vmus/mount_and_blade_title_screen.ogg" && ok "title identical" || bad "title differs"
line=$(run "$T/" 3 check); echo "  $line"
[ "$(echo "$line" | field todo)" = 74 ] && ok "74 left" || bad "74 left"

echo "== 8. cancel after 30 MB: no .tmp left, finished tracks valid and kept"
C=$OUT/cancel
mkdir -p "$C"
line=$(run "$C/" 3 cancel31457280); echo "  $line"
[ "$(echo "$line" | cut -d' ' -f1)" = rc=-8 ] && ok "rc=-8" || bad "cancel rc"
noleft "$C"
done_n=$(ls "$C/vmus" | wc -l)
good=0; for f in "$C"/vmus/*; do cmp -s "$f" "$D/vmus/$(basename "$f")" && good=$((good + 1)); done
[ "$good" = "$done_n" ] && ok "$done_n finished tracks identical to the fresh run" || bad "finished tracks differ"
line=$(run "$C/" 3); echo "  resume: $line"
[ "$(echo "$line" | field converted)" = $((75 - done_n)) ] && ok "resume converted the rest" || bad "resume after cancel"

echo "== 9. damaged source (manifest CRC of one track changed): rejected, nothing left"
E=$OUT/damaged
mkdir -p "$E/meta"
sed 's,^\(file main [0-9]* [0-9]* \)[0-9a-f]*\( main/music/armorer.ogg\)$,\100000000\2,' "$MAN" >"$E/meta/obbman.txt"
line=$("$BIN" run "$E/meta/" "$MAIN" "$PATCH" "$E/" 3 title); echo "  title only (not affected): $line"
line=$("$BIN" run "$E/meta/" "$MAIN" "$PATCH" "$E/" 3); echo "  $line"
[ "$(echo "$line" | cut -d' ' -f1)" = rc=-4 ] && [ "$(echo "$line" | sed -n "s/.*failed='\([^']*\)'.*/\1/p")" = armorer.ogg ] &&
    ok "rc=-4 on armorer.ogg" || bad "damaged source"
noleft "$E"
[ ! -e "$E/vmus/armorer.ogg" ] && ok "no output for the damaged track" || bad "output written for the damaged track"

if [ -z "$QUICK" ]; then
    echo "== 10. timing: 1 thread"
    S=$OUT/single
    mkdir -p "$S"
    line=$(run "$S/" 1 force); echo "  $line"
    diff -rq "$S/vmus" "$D/vmus" >/dev/null && ok "1-thread output identical to 3-thread output" || bad "1 vs 3 threads differ"
fi

echo "== $fails failure(s)"
exit $((fails > 0))

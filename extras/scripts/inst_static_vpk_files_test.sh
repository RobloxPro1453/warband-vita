#!/bin/bash
# Host test suite of the installer step "static_vpk_files" (source/install/static_vpk_files.c).
# usage: inst_static_vpk_files_test.sh VGLYPH_DIR V3K_DATA OBBMAN_DIR MAIN_OBB PATCH_OBB OUT_DIR SCRATCH_DIR
#   VGLYPH_DIR: make_vglyph.py output (today's 4 DDS, the reference; stands for the VPK's install/vglyph/)
#   V3K_DATA:   a working ux0:data/warband (Vita3K) whose vglyph/ is accepted as is (read only)
#   OBBMAN_DIR: folder with obbman.txt (make_obbman.py); with MAIN_OBB/PATCH_OBB for the table check
#   OUT_DIR:    test output root (every run makes a new folder, nothing is deleted)
# Reads the inputs only. Writes under OUT_DIR and SCRATCH_DIR only.
set -u
VG=$1 V3K=$2 OBBMAN=$3 MAIN=$4 PATCH=$5 OUT=$6 SCR=$7
REPO=$(cd "$(dirname "$0")/../.." && pwd)
BIN=$SCR/inst_static_vpk_files_test
NAMES="gamepad_buttons.dds gamepad_layout.dds gamepad_layout_tr.dds mouse_icon.dds"
declare -A MD5=([gamepad_buttons.dds]=92379964874deb3a5f2660336f9fd62e [gamepad_layout.dds]=4b200e581f1fa2705d86a979e8001f90
    [gamepad_layout_tr.dds]=09aedc3c649084bead674c8659ac65e5 [mouse_icon.dds]=fd9ef19d4627183fc328f3e65815fdf1)
fails=0
ok() { echo "PASS $*"; }
bad() { echo "FAIL $*"; fails=$((fails + 1)); }
expect() { # expect <rc> <label> <args...>
    local want=$1 label=$2; shift 2
    local line; line=$("$BIN" "$@")
    echo "  $label: $line"
    case "$line" in "rc=$want "*) ok "$label" ;; *) bad "$label (want rc=$want)" ;; esac
}
stamp() { (cd "$1" && stat -c '%n %Y.%i' $NAMES 2>/dev/null | tr '\n' ' '); }
md5all() { # md5all <dir>: the 4 copies equal the reference md5s and cmp-equal VGLYPH_DIR
    local d=$1 n good=0
    for n in $NAMES; do
        [ "$(md5sum < "$d/$n" 2>/dev/null | cut -d' ' -f1)" = "${MD5[$n]}" ] && cmp -s "$d/$n" "$VG/$n" && good=$((good + 1))
    done
    echo $good
}
notmp() { local f; for f in "$1"/*.tmp; do [ -e "$f" ] && { bad "left behind: $f"; return; }; done; ok "no .tmp in $1"; }

OUT=$OUT/run-$(date +%Y%m%d-%H%M%S)
mkdir -p "$OUT" "$SCR" || exit 2
gcc -O2 -Wall -Wextra -Werror -I"$REPO/source/install" "$REPO/source/install/static_vpk_files.c" \
    "$REPO/source/install/obbman.c" "$REPO/extras/scripts/inst_static_vpk_files_test.c" -lz -o "$BIN" || exit 2

echo "== 0. references and the VPK stand-in (META/vglyph = the 4 DDS of VGLYPH_DIR, nothing else)"
META=$OUT/meta; mkdir -p "$META/vglyph"
for n in $NAMES; do cp "$VG/$n" "$META/vglyph/$n"; done
[ "$(md5all "$META/vglyph")" = 4 ] && ok "reference md5s (4/4)" || bad "reference md5s"
echo "  table vs the OBB originals (what glyph_redirect compares):"
"$BIN" obbcheck "$OBBMAN" "$MAIN" "$PATCH" | sed 's/^/  /' | tee "$SCR/sv_obb.txt"
grep -q '^  obbcheck bad=0' "$SCR/sv_obb.txt" && ok "table == OBB originals" || bad "table vs OBB"

echo "== 1. fresh data folder (no vglyph/)"
D=$OUT/fresh; mkdir -p "$D"
expect 0 run run "$D" "$META"
g=$(md5all "$D/vglyph"); [ "$g" = 4 ] && ok "4/4 copies md5 == reference and cmp-equal" || bad "only $g/4 copies equal"
stat -c '  %n %s B' "$D"/vglyph/*
[ "$(ls "$D/vglyph" | wc -l)" = 4 ] && ok "exactly 4 files in vglyph/" || bad "extra files in vglyph/"
notmp "$D/vglyph"
"$BIN" run "$D" "$META" | grep -q 'monotone=1' && ok "progress monotone" || bad progress

echo "== 2. second run: skipped, nothing rewritten"
s1=$(stamp "$D/vglyph"); expect 1 rerun run "$D" "$META"; s2=$(stamp "$D/vglyph")
[ "$s1" = "$s2" ] && ok "files untouched" || bad "files rewritten"
expect 0 "done(data, meta)" done "$D" "$META"
expect 0 "done(data) format only" done "$D"

echo "== 3. today's working set (Vita3K vglyph/: 3 files, mouse_icon.dds missing) is kept, the gap filled"
D=$OUT/v3k; mkdir -p "$D/vglyph"
ls "$V3K/vglyph" | sed 's/^/  v3k has: /'
cp -p "$V3K"/vglyph/*.dds "$D/vglyph/"
expect -3 "done(v3k copy) before" done "$D" "$META"
s1=$(stamp "$D/vglyph"); expect 0 "fill" run "$D" "$META"; s2=$(stamp "$D/vglyph")
for n in gamepad_buttons.dds gamepad_layout.dds gamepad_layout_tr.dds; do
    [ "$(echo "$s1" | grep -o "$n [0-9.]*")" = "$(echo "$s2" | grep -o "$n [0-9.]*")" ] && ok "$n kept" || bad "$n rewritten"
done
[ "$(md5all "$D/vglyph")" = 4 ] && ok "4/4 md5 after fill" || bad "md5 after fill"
expect -3 "done(real V3K folder) unchanged, still missing mouse_icon" done "$V3K"

echo "== 4. damaged copy (same size, one byte) + stale .tmp -> only that file; force -> all"
D=$OUT/repair; mkdir -p "$D"; cp -r "$OUT/fresh/vglyph" "$D/"
printf 'X' | dd of="$D/vglyph/gamepad_layout.dds" bs=1 seek=100000 conv=notrunc status=none
head -c 777 /dev/urandom > "$D/vglyph/mouse_icon.dds.tmp"
expect 0 "done(format only) cannot see a pixel byte" done "$D"
expect -3 "done(with meta) sees it" done "$D" "$META"
s1=$(stamp "$D/vglyph"); expect 0 repair run "$D" "$META"; s2=$(stamp "$D/vglyph")
[ "$(md5all "$D/vglyph")" = 4 ] && ok "4/4 md5 after repair" || bad "md5 after repair"
ch=$(diff <(echo "$s1" | tr ' ' '\n' | paste - -) <(echo "$s2" | tr ' ' '\n' | paste - -) | grep -c '^>')
[ "$ch" = 1 ] && ok "1 file rewritten" || bad "$ch files rewritten"
[ -e "$D/vglyph/mouse_icon.dds.tmp" ] && echo "  (stale .tmp of a file this run did not write stays; the next write of that name truncates it)"
expect 0 force run "$D" "$META" force
[ "$(md5all "$D/vglyph")" = 4 ] && ok "4/4 md5 after force" || bad "md5 after force"
printf 'DDS ' | dd of="$D/vglyph/mouse_icon.dds" bs=1 seek=84 conv=notrunc status=none # fourcc -> 'DDS '
expect -3 "done(format only) sees a wrong fourcc" done "$D"
head -c 1000 "$VG/gamepad_buttons.dds" > "$D/vglyph/gamepad_buttons.dds" # truncated
expect 0 "repair fourcc + truncated" run "$D" "$META"
[ "$(md5all "$D/vglyph")" = 4 ] && ok "4/4 md5 after second repair" || bad "md5 after second repair"

echo "== 5. bad VPK sources: rejected before anything is written"
mk_meta() { local m=$OUT/$1; mkdir -p "$m/vglyph"; cp "$META"/vglyph/*.dds "$m/vglyph/"; echo "$m"; }
M=$(mk_meta meta_missing); mv "$M/vglyph/mouse_icon.dds" "$M/mouse_icon.dds.away"
D=$OUT/rej_missing; mkdir -p "$D"
expect -3 "source missing" run "$D" "$M"
[ -z "$(ls -A "$D")" ] && ok "nothing written" || bad "wrote: $(ls -A "$D")"
M=$(mk_meta meta_short); head -c 262000 "$VG/gamepad_layout.dds" > "$M/vglyph/gamepad_layout.dds"
D=$OUT/rej_short; mkdir -p "$D"
expect -4 "source wrong size" run "$D" "$M"
[ -z "$(ls -A "$D")" ] && ok "nothing written" || bad "wrote: $(ls -A "$D")"
M=$(mk_meta meta_dxt1); printf 'DXT1' | dd of="$M/vglyph/gamepad_buttons.dds" bs=1 seek=84 conv=notrunc status=none
D=$OUT/rej_dxt1; mkdir -p "$D"
expect -4 "source DXT1 instead of DXT5 (same size)" run "$D" "$M"
M=$(mk_meta meta_256); printf '\x00\x01\x00\x00\x00\x04\x00\x00' | dd of="$M/vglyph/gamepad_layout_tr.dds" bs=1 seek=12 conv=notrunc status=none
expect -4 "source 256x1024 (same size, other shape)" run "$D" "$M"
[ -z "$(ls -A "$D")" ] && ok "nothing written" || bad "wrote: $(ls -A "$D")"
expect -3 "no META folder" run "$D" "$SCR/no-such-dir"

echo "== 6. data folder problems"
D=$OUT/blocked; mkdir -p "$D"; echo x > "$D/vglyph"
expect -1 "vglyph is a file" run "$D" "$META"
expect -1 "data folder missing" run "$OUT/no-such-data" "$META"
[ ! -e "$OUT/no-such-data" ] && ok "no data folder created" || bad "created the data folder"

echo "== 7. cancel after the first file"
D=$OUT/cancel; mkdir -p "$D"
expect -8 cancel cancel "$D" "$META"
notmp "$D/vglyph"
ls "$D/vglyph" | sed 's/^/  written before cancel: /'
[ "$(ls "$D/vglyph" | wc -l)" = 1 ] && cmp -s "$D/vglyph/gamepad_buttons.dds" "$VG/gamepad_buttons.dds" && ok "one whole file, no half file" || bad "cancel state"
expect 0 "resume after cancel" run "$D" "$META"
[ "$(md5all "$D/vglyph")" = 4 ] && ok "4/4 after resume" || bad "after resume"

echo "== 8. timing (warm cache): 10 forced copies, 10 skip checks, 10 done(meta)"
D=$OUT/fresh
for i in 1 2 3 4 5 6 7 8 9 10; do "$BIN" run "$D" "$META" force; done | grep -o 'ms=[0-9.]*' | tr '\n' ' ' | sed 's/^/  force: /'; echo
for i in 1 2 3 4 5 6 7 8 9 10; do "$BIN" run "$D" "$META"; done | grep -o 'ms=[0-9.]*' | tr '\n' ' ' | sed 's/^/  skip:  /'; echo
for i in 1 2 3 4 5 6 7 8 9 10; do "$BIN" done "$D" "$META"; done | grep -o 'ms=[0-9.]*' | tr '\n' ' ' | sed 's/^/  done:  /'; echo
/usr/bin/time -f "  force run: %e s wall, %M KB max RSS" "$BIN" run "$D" "$META" force > /dev/null

echo "fails=$fails"
exit $((fails != 0))

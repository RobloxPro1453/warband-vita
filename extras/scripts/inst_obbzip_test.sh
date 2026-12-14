#!/bin/bash
# Host test suite of the installer step "obbzip" (source/install/obbzip.c + apkzip.c): the OBB files
# from a zip, checked and placed by obb_check_place.c afterwards, like installer.c does.
# usage: inst_obbzip_test.sh MAIN_OBB PATCH_OBB USER_ZIP META_DIR WORK_DIR
#   MAIN_OBB, PATCH_OBB: the original OBBs (read only; the test zips are made from them)
#   USER_ZIP:  a downloaded com.taleworlds.mbwarband.zip (read only; "-" to skip that scenario)
#   META_DIR:  folder with obbman.txt (extras/scripts/make_install_meta.sh)
#   WORK_DIR:  test zips (made once with python zipfile, ~2 GB) and out/ (must not exist yet; every
#              scenario writes up to 833 MB there). Nothing is removed by this script.
# OBBZIP_LEGACY=1 runs the one-thread way (installer switch nofastinst). Reads the inputs only.
# Heavy: run it alone.
set -u
MAIN=$1 PATCH=$2 UZIP=$3 META=$4 WORK=$5
REPO=$(cd "$(dirname "$0")/../.." && pwd)
OUT=$WORK/out
BIN=$WORK/inst_obbzip_test
MAINN=main.40.com.taleworlds.mbwarband.obb
PATCHN=patch.60.com.taleworlds.mbwarband.obb
MD5_MAIN=f6559817b01b54a2b5eaa0099da2a184
MD5_PATCH=6588afa12d2db40b0a4d6ecc8a204567
fails=0
ok() { echo "PASS $*"; }
bad() { echo "FAIL $*"; fails=$((fails + 1)); }
md5of() { md5sum "$1" | cut -d' ' -f1; }
run() { # run <label> <args...>: prints and keeps the line in $LINE
    local label=$1; shift
    LINE=$("$BIN" "$@")
    echo "  $label: $LINE"
}
has() { case "$LINE" in *"$1"*) ok "$2" ;; *) bad "$2 (want '$1')" ;; esac }
nopart() { [ -e "$1/$MAINN.part" ] || [ -e "$1/$PATCHN.part" ] && bad "a .part is left in $1" || ok "no .part left"; }
both_md5() {
    [ "$(md5of "$1/$MAINN")" = $MD5_MAIN ] && ok "main md5 $MD5_MAIN" || bad "main md5"
    [ "$(md5of "$1/$PATCHN")" = $MD5_PATCH ] && ok "patch md5 $MD5_PATCH" || bad "patch md5"
}
card() { mkdir -p "$OUT/$1/install" && echo "$OUT/$1"; }

[ -e "$OUT" ] && { echo "$OUT exists: remove it first"; exit 2; }
mkdir -p "$OUT" || exit 2
gcc -O2 -Wall -Wextra -Wformat=2 -I"$REPO/source/install" \
    "$REPO/source/install/obbzip.c" "$REPO/source/install/apkzip.c" "$REPO/source/install/obbman.c" \
    "$REPO/source/install/obb_check_place.c" "$REPO/extras/scripts/inst_obbzip_test.c" -pthread -lz -o "$BIN" || exit 2

echo "== 0. test zips (python zipfile, made once)"
python3 -I - "$MAIN" "$PATCH" "$WORK" <<'EOF' || exit 2
import os, sys, zipfile, shutil
main, patch, work = sys.argv[1:4]
mn, pn = os.path.basename(main), os.path.basename(patch)
def mk(name, fn):
    p = os.path.join(work, name)
    if os.path.exists(p):
        return p
    fn(p + ".tmp")
    os.rename(p + ".tmp", p)
    print("  made", p, os.path.getsize(p))
    return p
def user_like(p):  # like the download: the folder entry, then both OBBs, deflate
    with zipfile.ZipFile(p, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr(zipfile.ZipInfo("com.taleworlds.mbwarband/"), b"")
        z.write(main, "com.taleworlds.mbwarband/" + mn)
        z.write(patch, "com.taleworlds.mbwarband/" + pn)
def mixed(p):  # main stored, deep folder, other case; patch deflate, deeper folder
    with zipfile.ZipFile(p, "w") as z:
        z.write(main, "Android/obb/com.taleworlds.mbwarband/" + mn.upper(), zipfile.ZIP_STORED)
        z.write(patch, "a/b/c/d/" + pn, zipfile.ZIP_DEFLATED)
def enc(p):  # main.40 entry with the encryption bit set (local header and central directory)
    with zipfile.ZipFile(p, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("com.taleworlds.mbwarband/" + mn, b"x" * 1000)
    b = bytearray(open(p, "rb").read())
    b[6] |= 1
    c = b.find(b"PK\x01\x02")
    b[c + 8] |= 1
    open(p, "wb").write(b)
def other(p):  # the names with other contents (another version)
    with zipfile.ZipFile(p, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("com.taleworlds.mbwarband/" + mn, b"\0" * 100000)
        z.writestr("com.taleworlds.mbwarband/" + pn, b"\0" * 100000)
def trunc(p):  # an incomplete download (first 200 MB)
    with open(os.path.join(work, "t_user.zip"), "rb") as s, open(p, "wb") as d:
        d.write(s.read(200 << 20))
def flip(p):  # one byte changed inside main's deflate data
    shutil.copyfile(os.path.join(work, "t_user.zip"), p)
    with open(p, "r+b") as f:
        f.seek(100_000_000)
        c = f.read(1)
        f.seek(100_000_000)
        f.write(bytes([c[0] ^ 0xFF]))
mk("t_user.zip", user_like)
mk("t_mixed.zip", mixed)
mk("t_enc.zip", enc)
mk("t_other.zip", other)
mk("t_trunc.zip", trunc)
mk("t_flip.zip", flip)
EOF
for z in t_user t_mixed t_enc t_other; do unzip -Z1 "$WORK/$z.zip" | sed "s/^/  $z: /"; done

echo "== 1. user-like zip in install/ (deflate, folder com.taleworlds.mbwarband/)"
D=$(card s1)
ln -s "$WORK/t_user.zip" "$D/install/com.taleworlds.mbwarband.zip"
run find find "$META" "$D"; has "main=ok" "main found"; has "patch=ok" "patch found"
START=$(date +%s.%N)
run install install "$META" "$D"
echo "  host wall time: $(echo "$(date +%s.%N) - $START" | bc) s"
has "rc=0 " "install ok"; has "want=3 " "both wanted"; has "unzip=0 done=3 place2=1 st=1,1" "extracted, then in place and checked"
has "pipe=1 " "writer thread (C51)"
both_md5 "$D"; nopart "$D"
cmp -s "$D/$MAINN" "$MAIN" && cmp -s "$D/$PATCHN" "$PATCH" && ok "byte-identical (cmp)" || bad "cmp"
[ -L "$D/install/com.taleworlds.mbwarband.zip" ] && ok "zip left as it was" || bad "zip gone"

echo "== 1b. the same with ctx.legacy_io (nofastinst: the C50 one-thread way)"
D=$(card s1b)
ln -s "$WORK/t_user.zip" "$D/install/com.taleworlds.mbwarband.zip"
START=$(date +%s.%N)
LINE=$(OBBZIP_LEGACY=1 "$BIN" install "$META" "$D"); echo "  legacy: $LINE"
echo "  host wall time: $(echo "$(date +%s.%N) - $START" | bc) s"
has "rc=0 " "install ok"; has "unzip=0 done=3 place2=1 st=1,1" "both placed"; has "pipe=0 " "one thread"
both_md5 "$D"; nopart "$D"

echo "== 2. second run: both in place -> nothing extracted"
i1=$(stat -c %i.%Y "$D/$MAINN" "$D/$PATCHN" | tr '\n' ' ')
run rerun install "$META" "$D"
has "rc=0 place1=1 want=0 " "nothing wanted"; has "unzip=1 " "no extraction"
[ "$i1" = "$(stat -c %i.%Y "$D/$MAINN" "$D/$PATCHN" | tr '\n' ' ')" ] && ok "files untouched" || bad "files touched"

if [ "$UZIP" != "-" ]; then
    echo "== 3. the real downloaded zip in the data root (extra .url entry, NTFS extra fields)"
    D=$(card s3)
    ln -s "$UZIP" "$D/com.taleworlds.mbwarband.zip"
    START=$(date +%s.%N)
    run install install "$META" "$D"
    echo "  host wall time: $(echo "$(date +%s.%N) - $START" | bc) s"
    has "rc=0 " "install ok"; has "done=3 place2=1 st=1,1" "both placed"
    both_md5 "$D"; nopart "$D"
fi

echo "== 4. resume: main already placed, a stale patch .part and a cut patch under its name"
D=$(card s4)
ln "$OUT/s1/$MAINN" "$D/$MAINN"
ln -s "$WORK/t_user.zip" "$D/install/x.zip"
head -c 5000000 /dev/urandom > "$D/$PATCHN.part"
head -c 1000000 "$PATCH" > "$D/$PATCHN"
im=$(stat -c %i.%Y "$D/$MAINN")
run install install "$META" "$D"
has "rc=0 " "install ok"; has "want=2 " "only patch wanted"; has "done=2 place2=1 st=1,1" "patch extracted"
[ "$im" = "$(stat -c %i.%Y "$D/$MAINN")" ] && ok "main untouched" || bad "main touched"
[ "$(stat -c %s "$D/$PATCHN.bad" 2>/dev/null)" = 1000000 ] && ok "cut patch moved to .bad" || bad "no .bad"
both_md5 "$D"; nopart "$D"

echo "== 5. stored main in a deep folder with other case, deflate patch"
D=$(card s5)
ln -s "$WORK/t_mixed.zip" "$D/install/obbs.ZIP"
run find find "$META" "$D"; has "main=ok" "stored main found"
run install install "$META" "$D"
has "rc=0 " "install ok"; has "done=3 place2=1 st=1,1" "both placed"
both_md5 "$D"; nopart "$D"

echo "== 6. cancel from the progress callback"
D=$(card s6)
ln -s "$WORK/t_user.zip" "$D/install/c.zip"
run cancel install "$META" "$D" 40
has "rc=-8 " "cancelled"; nopart "$D"
[ -e "$D/$MAINN" ] && bad "main written" || ok "nothing placed"
run "after cancel" install "$META" "$D"
has "rc=0 " "next run completes"; both_md5 "$D"

echo "== 6b. cancel in the legacy way, then the pipelined way completes"
D=$(card s6b)
ln -s "$WORK/t_user.zip" "$D/install/c.zip"
LINE=$(OBBZIP_LEGACY=1 "$BIN" install "$META" "$D" 400); echo "  legacy cancel: $LINE"
has "rc=-8 " "cancelled"; nopart "$D"
run "after cancel" install "$META" "$D"
has "rc=0 " "next run completes"; both_md5 "$D"

echo "== 6c. write error in the writer thread (file size limit 100 MB: card full), then a full run"
D=$(card s6c)
ln -s "$WORK/t_user.zip" "$D/install/c.zip"
LINE=$(trap '' XFSZ; ulimit -f 102400; "$BIN" install "$META" "$D"); echo "  write error: $LINE"
has "rc=-1 " "write error reported (INST_E_IO)"; has "done=0 " "nothing done"; nopart "$D"
[ -e "$D/$MAINN" ] && bad "main written" || ok "nothing placed"
LINE=$(trap '' XFSZ; ulimit -f 102400; OBBZIP_LEGACY=1 "$BIN" install "$META" "$D"); echo "  write error, legacy: $LINE"
has "rc=-1 " "write error reported (legacy)"; nopart "$D"
run "after the write errors" install "$META" "$D"
has "rc=0 " "next run completes"; both_md5 "$D"

echo "== 7. damaged deflate data (one byte flipped in main)"
D=$(card s7)
ln -s "$WORK/t_flip.zip" "$D/install/f.zip"
run flip install "$META" "$D"
has "rc=-4 " "damaged zip rejected"; has "unzip=-4 done=0" "nothing done"; nopart "$D"
[ -e "$D/$MAINN" ] && bad "main written" || ok "nothing placed"
LINE=$(OBBZIP_LEGACY=1 "$BIN" install "$META" "$D"); echo "  flip, legacy: $LINE"
has "rc=-4 " "damaged zip rejected (legacy)"; nopart "$D"

echo "== 8. unusable zips: incomplete download, encrypted, other version, none"
D=$(card s8)
ln -s "$WORK/t_trunc.zip" "$D/install/com.taleworlds.mbwarband.zip"
run trunc find "$META" "$D"; has "main=damaged" "incomplete zip seen as damaged"
run trunc install "$META" "$D"; has "rc=-3 " "no extraction"; nopart "$D"
D=$(card s9)
ln -s "$WORK/t_enc.zip" "$D/install/e.zip"
run enc find "$META" "$D"; has "main=encrypted" "encrypted entry"; has "patch=none" "no patch"
D=$(card s10)
ln -s "$WORK/t_other.zip" "$D/o.zip"
run other find "$META" "$D"; has "main=other" "other main"; has "patch=other" "other patch"
D=$(card s11)
python3 -I -c 'import sys,zipfile; zipfile.ZipFile(sys.argv[1],"w").writestr("readme.txt","hi")' "$D/install/u.zip"
run unrelated find "$META" "$D"; has "zips=1 main=none" "unrelated zip ignored"
D=$(card s12)
ln -s "$WORK/t_trunc.zip" "$D/install/a.zip"
ln -s "$WORK/t_user.zip" "$D/install/b.zip"
run "damaged + good" find "$META" "$D"; has "main=ok" "the good zip wins"

echo "fails=$fails"
exit $((fails != 0))

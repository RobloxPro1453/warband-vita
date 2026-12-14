#!/bin/bash
# make_install_meta.sh - the installer's VPK metadata (app0:install/), metadata only, no game data
# except our own vglyph art and a generated silent WAV.
#
# Usage (heavy: md5 of both OBBs, BRF scan):
#   extras/scripts/make_install_meta.sh REF_DIR [OUT_DIR] [SO_DIR]
#   REF_DIR  your own work folder, outside the repo (env WARBAND_REF_DIR also works): the two OBBs in
#            REF_DIR/obb/ (or env WARBAND_OBB_DIR) and today's reference outputs: texpack/, hgpack/,
#            sndpack/, glslpack.bin, vsnd/, vmus/, vtex_out/, vglyph/
#   OUT_DIR  default: install_meta/ in the repo root (CMake's INSTALL_META_DIR default, git-ignored)
#   SO_DIR   a folder with libMBExpMobile.so and libfmodex.so from your APK (default: REF_DIR/so_libs)
#
# Writes OUT_DIR/{obbman.txt, vtex.txt, texpack.txt, hgpack.txt, sndpack.txt, expect.txt,
# silence.wav, vglyph/*.dds}. Each generator refuses inputs whose md5 is not the known one.
set -euo pipefail
S=$(cd "$(dirname "$0")" && pwd)
REF=${1:-${WARBAND_REF_DIR:?usage: make_install_meta.sh REF_DIR [OUT_DIR] [SO_DIR]}}
OUT=${2:-$S/../../install_meta}
SO=${3:-$REF/so_libs}
OBB=${WARBAND_OBB_DIR:-$REF/obb}
MAIN=$OBB/main.40.com.taleworlds.mbwarband.obb
PATCH=$OBB/patch.60.com.taleworlds.mbwarband.obb
mkdir -p "$OUT/vglyph"

python3 -I "$S/make_obbman.py" "$MAIN" "$PATCH" "$OUT/obbman.txt"
python3 -I "$S/make_vtexman.py" "$OUT/obbman.txt" "$MAIN" "$OUT/vtex.txt"
python3 -I "$S/make_texpack_meta.py" "$REF/texpack/texpack.bin" "$OUT/texpack.txt"
python3 -I "$S/make_hgpack_meta.py" "$REF/hgpack/hgpack.bin" "$OUT/hgpack.txt"
python3 -I "$S/make_sndpack_meta.py" "$REF/sndpack/vsnd.pak" "$OUT/sndpack.txt"
python3 -I "$S/make_inst_expect.py" "$REF" "$SO" "$OUT/expect.txt"
cp -p "$REF"/vglyph/*.dds "$OUT/vglyph/"
# 10 s of stereo 22050 Hz IMA ADPCM silence (vmus format): io.c plays it for a music track that is
# not converted yet (deferred music), never the OBB's Ogg (FMOD decodes that to ~19 MB of PCM).
ffmpeg -nostdin -loglevel error -y -f lavfi -i anullsrc=r=22050:cl=stereo -t 10 -c:a adpcm_ima_wav \
    -f wav "$OUT/silence.wav"
(cd "$OUT" && md5sum obbman.txt vtex.txt texpack.txt hgpack.txt sndpack.txt expect.txt silence.wav vglyph/*.dds > md5.txt)
cat "$OUT/md5.txt"

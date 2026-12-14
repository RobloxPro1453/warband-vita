# Building from source

Players do not need this: download `warband.vpk` from
[Releases](https://github.com/ShadowKingPSV/warband-vita/releases). These notes are for developers
who want to rebuild the port, for example to relink it with modified libraries.

The build runs on Linux (or WSL). You need CMake 3.14 or newer, git, `make`, `unzip` and Python 3.
`vdpm` (step 2) also needs `curl` and `xz` (`xz-utils` on Ubuntu).
ffmpeg and Pillow are needed only by some scripts in `extras/scripts/`.

## 1. A softfp VitaSDK

The Android engine uses the softfp float ABI, so the port and every library linked into it must be
built for softfp. A standard (hardfp) VitaSDK does not work, and softfp libraries must not be
installed into it.

Download the softfp SDK from the
[vitasdk-softfp autobuilds](https://github.com/vitasdk-softfp/autobuilds/releases) (tested:
`master-linux-v2.23`), unpack it and set:

```sh
export VITASDK=/path/to/vitasdk-softfp
export PATH=$VITASDK/bin:$PATH
```

The `vdpm` in this SDK installs packages from
[vitasdk-softfp/packages](https://github.com/vitasdk-softfp/packages), which are softfp builds.

If you cannot download the SDK, build it with
[vitasdk-softfp/buildscripts](https://github.com/vitasdk-softfp/buildscripts). This takes longer and
needs the usual toolchain build tools (on Ubuntu: `build-essential`, `bison`, `flex`, `texinfo`,
`autoconf`, `automake`, `libtool`, `pkg-config`, `patch`, `bzip2`). The scripts download their
sources while they build:

```sh
git clone https://github.com/vitasdk-softfp/buildscripts
cmake -S buildscripts -B buildscripts/build -DCMAKE_INSTALL_PREFIX=/path/to/vitasdk-softfp
make -C buildscripts/build -j4
```

A source-built SDK has the same `vdpm` and also `vita-makepkg`.

## 2. Packaged libraries

Install with `vdpm`:

```sh
vdpm kubridge zlib libogg libvorbis opus flac libsndfile mpg123 lame SceShaccCgExt libmathneon taihen
```

The math library package is named `libmathneon`, not `mathneon`.

`vdpm` downloads prebuilt packages from the releases of
[vitasdk-softfp/packages](https://github.com/vitasdk-softfp/packages). If that download is not
possible, build each package from its folder in that repository with `vita-makepkg` (not as root;
it also needs `bsdtar`, from `libarchive-tools` on Ubuntu, and `libtool-bin`, `gettext` and
`autopoint` for flac), then unpack the result into the SDK:

```sh
cd packages/zlib
vita-makepkg -C -f -d
tar -C $VITASDK -xJf zlib-*.pkg.tar.xz --exclude='.*'
```

Build libvorbis after libogg, and libsndfile after flac, lame, libogg, libvorbis, mpg123 and opus.

Install these before step 3: the OpenSLES build uses the libsndfile headers.

## 3. vitaShaRK and OpenSLES from source

The packaged vitaShaRK and OpenSLES are too old. vitaGL calls `shark_set_shader_association_path`,
which the vitaShaRK package does not have, so the link fails with it. Build both from source and
install them into the softfp SDK (this replaces the packaged versions if you installed them).
Run these commands outside the repository, for example in its parent folder:

```sh
git clone https://github.com/Rinnegatamante/vitaShaRK
git -C vitaShaRK checkout df24065e65098b2d1ac533760109ad4367573f28
make -C vitaShaRK install

git clone https://github.com/frangarcj/opensles
git -C opensles checkout e13877791c36b7bb5f952f2e476314c373f77d68
make -C opensles/libopensles
make -C opensles/libopensles install
```

These are the tested commits. OpenSLES was built with its default Makefile settings (no
`HAVE_SCE_THREADS` or `HAVE_PTHREAD`). Both Makefiles install into `$VITASDK/arm-vita-eabi`.

## 4. vitaGL with the port's patch

```sh
git clone https://github.com/Rinnegatamante/vitaGL lib/vitagl
git -C lib/vitagl checkout "$(cat patches/vitagl.base)"
git -C lib/vitagl apply ../../patches/vitagl.patch
```

CMake builds vitaGL itself with the right flags (`SOFTFP_ABI=1` and others, see
`VITAGL_MAKE_FLAGS` in `CMakeLists.txt`). A patched vitaGL tree elsewhere works too: add
`-DVITAGL_DIR=<path>` in step 6.

## 5. Installer metadata (`install_meta/`)

A `RELEASE` build needs the installer metadata in `install_meta/` in the repository root (or
`-DINSTALL_META_DIR=<dir>`). Without it, CMake stops with "RELEASE: no installer metadata". The
folder holds 11 files: `obbman.txt`, `vtex.txt`, `texpack.txt`, `hgpack.txt`, `sndpack.txt`,
`expect.txt`, `silence.wav` and four button pictures in `vglyph/`. They are names, sizes and
checksums of the original files, the port's own button art and a silent WAV. They contain no game
data.

The simplest way is to take them from the release VPK. Use the VPK of the same version as the
source you build. If no release is published yet for your version, there is no VPK to take them
from: build without `RELEASE` (see step 6).

```sh
unzip warband.vpk 'install/*' -d vpk_install
mv vpk_install/install install_meta
```

`extras/scripts/make_install_meta.sh REF_DIR` can make the same files from your own game files, but
it needs reference outputs (`texpack/`, `hgpack/`, `sndpack/`, `glslpack.bin`, `vsnd/`, `vmus/`,
`vtex_out/`, `vglyph/`) in `REF_DIR`. Some of these (`vsnd/`, `vmus/`) were made with ffmpeg by
tools that are not in this repository, and each generator checks the md5 of its input. The script's
comments list the inputs.

A build without `RELEASE` works without `install_meta/`, but its VPK has no installer.

## 6. Build

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DPERF_BUILD=ON -DRELEASE=ON
cmake --build build -j2
```

The output is `build/warband.vpk`. `RELEASE=ON` removes the development hooks.
`CMAKE_BUILD_TYPE=Debug` with `PERF_BUILD=ON` is the configuration tested on the device (optimised
port code, the same vitaGL flags).

Without `install_meta/`, leave out `-DRELEASE=ON`:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DPERF_BUILD=ON
cmake --build build -j2
```

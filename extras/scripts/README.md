# extras/scripts

Helper scripts of the port. Most people never need them: the release VPK and its installer do the
work on the Vita. Each script's header comment lists its arguments.

Never commit the outputs of these scripts if they are made from game files (`.gitignore` covers
the usual folders).

## Build tools

Used when building the port from source (see `BUILDING.md`).

| Script | What it does |
|---|---|
| `make_install_meta.sh` | Makes `install_meta/`, the installer metadata a `RELEASE` build needs. Runs the `make_*_meta.py`, `make_obbman.py`, `make_vtexman.py` and `make_inst_expect.py` scripts below. Needs reference outputs (see `BUILDING.md`). |
| `make_obbman.py`, `make_vtexman.py`, `make_texpack_meta.py`, `make_hgpack_meta.py`, `make_sndpack_meta.py`, `make_inst_expect.py` | The single manifests inside `install_meta/` (names, sizes and checksums, no game data). |
| `make_vglyph.py` | Draws the PS Vita button pictures (`vglyph/*.dds`) from scratch. |
| `make_instfont.py` | Generates `source/install/instfont.h`, the installer's bitmap font (DejaVu Sans). |
| `nscr_gen.py` | Generates `source/nativescr_gen.h` from your own `Modules/Native/scripts.txt`. |
| `make_texpack.py`, `make_hgpack.py`, `make_sndpack.py`, `make_glslpack.py`, `make_vtex.py` | Host-side versions of steps the installer now runs on the Vita. Their outputs are reference data for `make_install_meta.sh` and the host tests. |

## Log and analysis tools

| Script | What it does |
|---|---|
| `logalarm.py` | Lists problems found in a `log.txt` (hitches, memory, errors). |
| `mem_report.py` | Memory report per mission from a `log.txt`. |
| `get_dump.sh` | Downloads the newest `psp2core` crash dump from the Vita over VitaShell's FTP (argument: the Vita's IP address). |
| `scene_terrain_rank.py`, `strig_decode.py` | Analysis of the game's scenes and Native scripts, used while optimising. |

`logalarm.py` and `mem_report.py` work best on a log from a test build. The release `log.txt`
keeps only a few kinds of lines (build, boot, load, installer, memory and errors).

## Host tests (internal)

The `*_test.sh` and `*_test.c` files, `nativescr_plant.sh`, `vita_rename_shim.c`, `nscr_host.h`
and `c48_host/` are the developer's tests. They compile parts of `source/` on Linux and compare
the results with known outputs. They are kept for reference and are not needed to build or use
the port.

- Need none of your own game files: `saveasync_test.sh`, `c48_enghot_test.sh`,
  `c81_trk_test.sh`, `fndk_controls_math_test.sh`, `install_ask_path_test.sh`,
  `logger_format_test.sh`, `logalarm_test.py`, `pthread_once_test.sh`, `pthr_sem_time_test.sh`
  and `errno_table_test.sh`. `release_hotpath_check.sh` needs no game files either: with VITASDK
  and the patched vitaGL headers it compiles the GL and perfgame wrappers for both configurations
  and checks that RELEASE drops the measurement-only code while the test build keeps it.
- Need the patched vitaGL source tree (BUILDING step 4, or `VITAGL_DIR`): `c48_test.sh`.
- Need your own game files: `nativescr_test.sh`, `nativescr_plant.sh` (your `Modules/Native`),
  `obbio_test.c`, `obb_check_place_test.c` and `inst_obbzip_test.sh` (your OBB files).
- The other `inst_*_test.sh` scripts and `menutex_test.sh` compare against reference outputs made
  on the developer's machine (files checked by md5). Without those files they cannot run as
  written.
- `inst_c45_test.sh` also compares against code from before the release, which is not in this
  repository.

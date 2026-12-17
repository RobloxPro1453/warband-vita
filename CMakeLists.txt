cmake_minimum_required(VERSION 3.14)

if (NOT DEFINED ENV{VITASDK} AND NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  message(FATAL_ERROR "Please define VITASDK env var to point to your SDK path or set CMAKE_TOOLCHAIN_FILE.")
endif ()

set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "Toolchain file")

project(warband C CXX)

include("${VITASDK}/share/vita.cmake" REQUIRED)

# Vita application configuration
set(VITA_APP_NAME "Mount & Blade: Warband")
set(VITA_TITLEID "MBWB00001")
set(VITA_VPKNAME "warband")
set(VITA_VERSION "00.01")
set(PORT_VERSION "1.0.1")   # shown in the in-game Credits
add_compile_definitions(PORT_VERSION="${PORT_VERSION}")
set(VITA_MKSFOEX_FLAGS "-d ATTRIBUTE2=12")

# Release build: the configuration tried on the device (CMAKE_BUILD_TYPE=Debug +
# PERF_BUILD=ON, same vitaGL flags), without test hooks: no remote control (shot/press/quit.req),
# no stall watchdog, no measurement probes or 10 s lines, no switch files (install_repair only),
# a small log.txt (off with ux0:data/warband/log_off). Functional fixes stay. Device only.
#   cmake -DCMAKE_BUILD_TYPE=Debug -DPERF_BUILD=ON -DRELEASE=ON <src>
option(RELEASE "Release build: no test hooks" OFF)
if (RELEASE)
  set(VITA_VERSION "01.01")
endif()

# Optional: used for "send" and "dump" targets
set(PSVITAIP "" CACHE STRING "PSVita IP (for FTP access), e.g. -DPSVITAIP=<your Vita IP>")
set(PARSECOREPATH "$ENV{PARSECOREPATH}" CACHE STRING "vita-parse-core main.py")

# Game-specific definitions
set(DATA_PATH "ux0:data/warband/") # Path to data (with trailing /)
set(SO_PATH "${DATA_PATH}libMBExpMobile.so")
set(FMOD_SO_PATH "${DATA_PATH}libfmodex.so") # Path to .so
add_definitions(-DDATA_PATH="${DATA_PATH}" -DSO_PATH="${SO_PATH}" -DFMOD_SO_PATH="${FMOD_SO_PATH}")

option(VITA3K_BUILD "Build for the Vita3K emulator (skips kubridge module check)" OFF)
if (RELEASE AND VITA3K_BUILD)
  message(FATAL_ERROR "RELEASE is for the device only: do not combine it with VITA3K_BUILD")
endif()
if (VITA3K_BUILD)
  add_definitions(-DVITA3K_BUILD)
else()
  # Real hardware: mirror the log to ux0:data/warband/log.txt (WARBAND_FILE_LOG; release: a small
  # one, off with ux0:data/warband/log_off). WARBAND_IO_GATE: the sceIo* wrappers below, release included.
  add_definitions(-DWARBAND_FILE_LOG -DWARBAND_IO_GATE)
  set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wl,--wrap=sceClibPrintf -Wl,--wrap=sceIoRead")
  # Stall watchdog (source/stallwd.c): card I/O calls in flight
  # The same wrappers are the read-ahead's foreground gate (readahead.c); Dopen/Dread/GetstatByFd added
  set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wl,--wrap=sceIoOpen -Wl,--wrap=sceIoClose -Wl,--wrap=sceIoWrite -Wl,--wrap=sceIoPread -Wl,--wrap=sceIoPwrite -Wl,--wrap=sceIoGetstat -Wl,--wrap=sceIoRemove -Wl,--wrap=sceIoRename -Wl,--wrap=sceIoSyncByFd -Wl,--wrap=sceIoDopen -Wl,--wrap=sceIoDread -Wl,--wrap=sceIoGetstatByFd")
  if (NOT RELEASE)
    # diagnosis only: [audio] lines (warband.c), the stall watchdog's malloc lock owner and thread list
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wl,--wrap=sceAudioOutOpenPort -Wl,--wrap=sceAudioOutOutput -Wl,--wrap=__malloc_lock -Wl,--wrap=__malloc_unlock -Wl,--wrap=sceKernelCreateThread")
  endif()
endif()

# GPU wait split ([gpu] line, source/perfgpu.c): vitaGL's GXM calls go through timing wrappers.
# Not in release (measurement only; their other reader, the stall watchdog, is off there too).
if (NOT RELEASE)
  set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wl,--wrap=sceGxmBeginScene -Wl,--wrap=sceGxmEndScene -Wl,--wrap=sceGxmDisplayQueueAddEntry -Wl,--wrap=sceGxmFinish -Wl,--wrap=sceGxmNotificationWait")
endif()

# Port type
option(NDK_PORT "This should be on if the game is done with Android NDK (has an android_main entry point)" ON)
if (NDK_PORT)
  add_definitions(-DNDK_PORT)
endif()

option(USE_SCELIBC_IO "Use SceLibcBridge for IO and some other std functions" OFF)
if (USE_SCELIBC_IO)
  add_definitions(-DUSE_SCELIBC_IO)
endif()

set(SHADER_FORMAT "GLSL") # Preferred shader format (one of 'GLSL', 'CG', 'GXP')
if (${SHADER_FORMAT} STREQUAL "GLSL")
  add_definitions(-DUSE_GLSL_SHADERS)
elseif (${SHADER_FORMAT} STREQUAL "CG")
  add_definitions(-DUSE_CG_SHADERS)
elseif (${SHADER_FORMAT} STREQUAL "GXP")
  add_definitions(-DUSE_GXP_SHADERS)
else()
  message(FATAL_ERROR "SHADER_FORMAT option can only be one of: 'GLSL', 'CG', 'GXP'")
endif()

set(valid_dump_formats GLSL CG)
option(DUMP_COMPILED_SHADERS "When using GLSL or CG shader format, cache compiled shaders on disk" OFF)
if (DUMP_COMPILED_SHADERS)
  if (SHADER_FORMAT IN_LIST valid_dump_formats)
    add_definitions(-DDUMP_COMPILED_SHADERS)
  else()
    message(WARNING "DUMP_COMPILED_SHADERS has no effect for the chosen shader format ${SHADER_FORMAT}")
  endif()
endif()

# Unique debug definition for loader's logging to not interfere with anything
if (CMAKE_BUILD_TYPE STREQUAL "Debug")
  add_definitions(-DDEBUG_SOLOADER)
  # Uncomment this for verbose FalsoJNI logging:
  #add_definitions(-DFALSOJNI_DEBUGLEVEL=0)
  # Uncomment this for OpenGL logging:
  #add_definitions(-DDEBUG_OPENGL)
  # Uncomment this for so_util logging:
  #add_definitions(-DSO_UTIL_VERBOSE=1)
  # Uncomment this for verbose FalsoNDK logging (separate things):
  #add_definitions(-DDEBUG_POLL_AND_WAKE=1)
  #add_definitions(-DDEBUG_EPOLL=1)
  #add_definitions(-DDEBUG_PIPEFD=1)
  #add_definitions(-DDEBUG_CALLBACKS=1)
  # Space-separated flags passed to vitaGL
  set(VITAGL_MAKE_FLAGS "SOFTFP_ABI=1 TEST=1 LOG_ERRORS=1 NO_SPLASHSCREEN=1 HAVE_SHADER_CACHE=1")
else()
  # Space-separated flags passed to vitaGL
  set(VITAGL_MAKE_FLAGS "SOFTFP_ABI=1 NO_DEBUG=1 NO_SPLASHSCREEN=1 HAVE_SHADER_CACHE=1")
endif()

# makes sincos, sincosf, etc. visible
add_definitions(-D_GNU_SOURCE -D__POSIX_VISIBLE=999999)

set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wl,-q -mfloat-abi=softfp -std=gnu11 -Wno-deprecated")
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wl,-q -mfloat-abi=softfp -std=gnu++20 -Wno-write-strings -Wno-psabi")

if (CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -O1 -g3")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -O1 -g3")
else ()
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -O3 -g0 -ffast-math")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -O3 -g0 -ffast-math")
endif()

# Fast device build: Debug in every other respect (logging, vitaGL flags, shader cache),
# but the port code optimized. The toolchain's CMAKE_C_FLAGS_DEBUG ("-O0 -g") comes last
# on the command line, so it has to be replaced, not CMAKE_C_FLAGS.
option(PERF_BUILD "Debug build with optimized port code and less bookkeeping" OFF)
if (RELEASE)
    set(WARBAND_TAG "release")
elseif (PERF_BUILD)
    set(WARBAND_TAG "fast")
else()
    set(WARBAND_TAG "debug")
endif()
if (PERF_BUILD)
    add_compile_definitions(PERF_BUILD WARBAND_BUILD_TAG="${WARBAND_TAG}")
    set(CMAKE_C_FLAGS_DEBUG "-O2 -g -fno-strict-aliasing")
    set(CMAKE_CXX_FLAGS_DEBUG "-O2 -g -fno-strict-aliasing")
else()
    add_compile_definitions(WARBAND_BUILD_TAG="${WARBAND_TAG}")
endif()
if (RELEASE)
    if (NOT PERF_BUILD OR NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
        message(WARNING "RELEASE: use CMAKE_BUILD_TYPE=Debug and PERF_BUILD=ON, the configuration tried on the device")
    endif()
    add_compile_definitions(WARBAND_RELEASE WARBAND_VERSION="${VITA_VERSION}")
endif()
# __FILE__ (assert messages) relative to the repo, so the eboot carries no builder's home path
add_compile_options(-fmacro-prefix-map=${CMAKE_SOURCE_DIR}/=)

set(SOURCES
    source/main.c
    source/dynlib.c
    source/warband.c
    source/dxtscale.c
    source/menutex.c
    source/lazymesh.c
    source/visitors.c
    source/vtext.c
        source/splash.c
    source/gl_mt.c
    source/gl_mt_gen.c
    source/java.c
    source/ime.c
    source/patch.c
    source/lang.c
    source/options_patch.c
    source/tapconfirm.c
    source/cheat.c
    source/convshot.c
    source/bootcuts.c
    source/cbnav.c
    source/menufocus.c
    source/loadsave.c
    source/charfocus.c
    source/glslpack.c
    source/bootload.c
    source/readahead.c
    source/obbio.c
    source/texpack.c
    source/packstream.c
    source/hiresgear.c
    source/perfthr.c
    source/perfgpu.c
    source/perfgame.c
    source/perfgame2.c
    source/perfgame3.c
    source/perfmap.c
    source/shadowauto.c
    source/memgov.c
    source/c87.c
    source/savefast.c
    source/saveasync.c
    source/hitch.c
    source/ptick.c
    source/loadprof.c
    source/enghot.c
    source/strigspread.c
    source/nativescr.c
    source/ctlcheat.c
    source/stallwd.c
    source/install/installer.c
    source/install/instui.c
    source/install/apkzip.c
    source/install/so_libs.c
    source/install/obbman.c
    source/install/obb_check_place.c
    source/install/obbzip.c
    source/install/static_vpk_files.c
    source/install/glslpack.c
    source/install/vtex.c
    source/install/texpack.c
    source/install/hgpack.c
    source/install/vsnd.c
    source/install/sndpack.c
    source/install/vmus.c
    source/install/audconv.c
    source/install/vorbfast.c
    source/install/shprecomp.c
    source/reimpl/bits/_ctype.c
    source/reimpl/errno.c
    source/reimpl/io.c
    source/reimpl/log.c
    source/reimpl/mem.c
    source/reimpl/pthr.c
    source/reimpl/sys.c
    source/reimpl/time64.c
    source/utils/dialog.c
    source/utils/glutil.c
    source/utils/init.c
    source/utils/logger.c
    source/utils/settings.c
    source/utils/utils.c
    lib/falso_jni/FalsoJNI.c
    lib/falso_jni/FalsoJNI_ImplBridge.c
    lib/falso_jni/FalsoJNI_Logger.c
    lib/falso_jni/converter.c
    lib/sha1/sha1.c
    lib/fios/fios.c
    lib/so_util/so_util.c)

if (RELEASE)
  list(REMOVE_ITEM SOURCES source/perfgpu.c) # [gpu] line and GXM wrappers: measurement only
endif()

if(NOT NDK_PORT)
list(APPEND SOURCES
  source/reimpl/asset_manager.cpp
  source/reimpl/controls.c
  source/reimpl/controls.h)
endif()

add_executable(${CMAKE_PROJECT_NAME} ${SOURCES})
# perfgame3.c transcribes engine float code (m2m vertex/normal/colour math): IEEE rounding after
# every operation, no contraction, no NEON vectorisation (NEON flushes denormals).
set_source_files_properties(source/perfgame3.c PROPERTIES COMPILE_OPTIONS "-fno-fast-math;-ffp-contract=off;-fno-tree-vectorize")
# nativescr.c computes store_relation / store_distance_to_party_from_party exactly like the engine
set_source_files_properties(source/nativescr.c PROPERTIES COMPILE_OPTIONS "-fno-fast-math;-ffp-contract=off;-fno-tree-vectorize")
# ptick.c transcribes engine float code (get_quad_at_point edge test, grid index) and memoises libm
set_source_files_properties(source/ptick.c PROPERTIES COMPILE_OPTIONS "-fno-fast-math;-ffp-contract=off;-fno-tree-vectorize")
# perfmap.c transcribes Game::update_tracks (trkfast): the engine's float operations, in order
set_source_files_properties(source/perfmap.c PROPERTIES COMPILE_OPTIONS "-fno-fast-math;-ffp-contract=off;-fno-tree-vectorize")
# Installer audio (source/install/audconv.c and its callers): the swresample/IMA arithmetic of
# the host tests (extras/scripts/inst_vsnd_test.sh, inst_vmus_test.sh), IEEE rounding, no contraction.
# vorbfast.c: libvorbis' residue additions, bit-identical (no NEON: it flushes denormals).
set_source_files_properties(source/install/audconv.c source/install/vsnd.c source/install/vmus.c
                            source/install/vorbfast.c
                            PROPERTIES COMPILE_OPTIONS "-fno-fast-math;-ffp-contract=off;-fno-tree-vectorize")

add_subdirectory(lib/libc_bridge)
add_dependencies(${CMAKE_PROJECT_NAME} SceLibcBridge)

if(NDK_PORT)
  add_subdirectory(lib/falso_ndk)
  add_dependencies(${CMAKE_PROJECT_NAME} FalsoNDK)
endif()

# VitaGL built from lib/vitagl via its own Makefile.
# Made this way so that testing quick adjustments to VitaGL is possible,
# as well as changing build flags in a fast and efficient way.
separate_arguments(VITAGL_MAKE_ARGS UNIX_COMMAND "${VITAGL_MAKE_FLAGS}")

# lib/vitagl: vitaGL at the commit in patches/vitagl.base with patches/vitagl.patch applied (README.md)
set(VITAGL_DIR "${CMAKE_SOURCE_DIR}/lib/vitagl" CACHE PATH "Patched vitaGL source tree")
set(VITAGL_LIB ${VITAGL_DIR}/libvitaGL.a)

# Force a full rebuild of vitaGL whenever VITAGL_MAKE_FLAGS change
# In the vitaGL dir, not the build dir: its objects are shared by every build dir.
set(VITAGL_FLAGS_STAMP ${VITAGL_DIR}/vitagl_flags.stamp)
set(vitagl_old_flags "")
if (EXISTS ${VITAGL_FLAGS_STAMP})
  file(READ ${VITAGL_FLAGS_STAMP} vitagl_old_flags)
endif()
if (NOT vitagl_old_flags STREQUAL VITAGL_MAKE_FLAGS)
  file(GLOB_RECURSE vitagl_stale_objs ${VITAGL_DIR}/source/*.o)
  file(REMOVE ${vitagl_stale_objs} ${VITAGL_LIB})
  file(WRITE ${VITAGL_FLAGS_STAMP} "${VITAGL_MAKE_FLAGS}")
endif()

include(ProcessorCount)
ProcessorCount(VITAGL_NPROC)
if (VITAGL_NPROC EQUAL 0)
  set(VITAGL_NPROC 4)
endif()

# The objects are shared by every build dir: the configure-time check above is not enough when another
# build dir rebuilt them with other flags since, so the flags are compared again on every build.
add_custom_target(vitaGL_build
                  COMMAND ${CMAKE_COMMAND} -DVITAGL_DIR=${VITAGL_DIR} "-DVITAGL_MAKE_FLAGS=${VITAGL_MAKE_FLAGS}"
                          -P ${CMAKE_SOURCE_DIR}/extras/cmake/vitagl_flags_check.cmake
                  COMMAND make -C ${VITAGL_DIR} -j2 ${VITAGL_MAKE_ARGS}
                  BYPRODUCTS ${VITAGL_LIB}
                  COMMENT "Building VitaGL"
                  VERBATIM)

add_library(vitaGL STATIC IMPORTED)
set_target_properties(vitaGL PROPERTIES
                      IMPORTED_LOCATION ${VITAGL_LIB}
                      INTERFACE_INCLUDE_DIRECTORIES ${VITAGL_DIR}/source)
add_dependencies(${CMAKE_PROJECT_NAME} vitaGL_build)

target_include_directories(${CMAKE_PROJECT_NAME} SYSTEM
                           PUBLIC ${CMAKE_SOURCE_DIR}/lib
                           )

target_include_directories(${CMAKE_PROJECT_NAME}
                           PUBLIC ${CMAKE_SOURCE_DIR}/source
                           )

if(NDK_PORT)
  target_link_libraries(${CMAKE_PROJECT_NAME}
                        FalsoNDK
                        )
endif()

# install/vorbfast.c replaces libvorbis' residue codeword loop (res0.o -> codebook.o call)
target_link_options(${CMAKE_PROJECT_NAME} PRIVATE -Wl,--wrap=vorbis_book_decodevv_add)

target_link_libraries(${CMAKE_PROJECT_NAME}
                      -Wl,--whole-archive pthread -Wl,--no-whole-archive
                      OpenSLES
                      sndfile
                      mp3lame
                      mpg123
                      opus
                      vorbis
                      ogg
                      vorbisenc
                      vorbisfile
                      FLAC
                      stdc++
                      vitaGL
                      vitashark
                      SceShaccCgExt
                      taihen_stub
                      SceShaccCg_stub
                      z
                      m
                      ScePgf_stub
                      mathneon
                      kubridge_stub
                      ${CMAKE_BINARY_DIR}/lib/libc_bridge/stubs/libSceLibcBridge_stub.a
                      SceHid_stub
                      SceTouch_stub
                      SceMotion_stub
                      SceAppMgr_stub
                      SceAppUtil_stub
                      SceAudio_stub
                      SceAudioIn_stub
                      SceCommonDialog_stub
                      SceDisplay_stub
                      SceKernelDmacMgr_stub
                      SceFios2_stub
                      SceCtrl_stub
                      SceGxm_stub
                      ScePower_stub
                      SceTouch_stub
                      SceVshBridge_stub
                      )

vita_create_self(eboot.bin ${CMAKE_PROJECT_NAME} UNSAFE NOASLR)
# LiveArea PNGs. Default (release included): extras/livearea. Other PNGs: a folder with
# icon0/pic0/bg0/startup.png, e.g.
#   python3 -I extras/scripts/make_livearea.py <main/Textures> <out dir>   then -DLIVEAREA_DIR=<out dir>
set(LIVEAREA_DIR "" CACHE PATH "Other LiveArea PNGs, e.g. from extras/scripts/make_livearea.py (empty: extras/livearea)")
if (LIVEAREA_DIR STREQUAL "" OR NOT EXISTS "${LIVEAREA_DIR}/pic0.png")
  if (NOT LIVEAREA_DIR STREQUAL "")
    message(WARNING "No LiveArea PNGs in ${LIVEAREA_DIR}, using extras/livearea")
  endif()
  set(LIVEAREA_DIR ${CMAKE_SOURCE_DIR}/extras/livearea)
endif()

# Installer metadata (app0:install/): names, sizes and CRC32s of the original OBB/APK contents
# and of today's generated files, our vglyph art and a silent WAV; no game data. Generated, never
# committed (install_meta/ is in .gitignore):  extras/scripts/make_install_meta.sh <REF_DIR> [OUT_DIR]
set(INSTALL_META_DIR "${CMAKE_SOURCE_DIR}/install_meta" CACHE PATH "extras/scripts/make_install_meta.sh output")
set(INSTALL_META_FILES "")
set(inst_meta_names obbman.txt vtex.txt texpack.txt hgpack.txt sndpack.txt expect.txt silence.wav
    vglyph/gamepad_buttons.dds vglyph/gamepad_layout.dds vglyph/gamepad_layout_tr.dds vglyph/mouse_icon.dds)
set(inst_meta_ok 1)
foreach(f ${inst_meta_names})
  if (NOT EXISTS "${INSTALL_META_DIR}/${f}")
    set(inst_meta_ok 0)
  endif()
endforeach()
if (inst_meta_ok)
  foreach(f ${inst_meta_names})
    list(APPEND INSTALL_META_FILES "${INSTALL_META_DIR}/${f}" "install/${f}")
  endforeach()
elseif (RELEASE)
  message(FATAL_ERROR "RELEASE: no installer metadata in ${INSTALL_META_DIR} (run extras/scripts/make_install_meta.sh)")
else()
  message(WARNING "No installer metadata in ${INSTALL_META_DIR} (run extras/scripts/make_install_meta.sh): the VPK has no installer data, the game starts as before")
endif()

vita_create_vpk(${VITA_VPKNAME}.vpk ${VITA_TITLEID} eboot.bin
                VERSION ${VITA_VERSION}
                NAME ${VITA_APP_NAME}
                FILE ${CMAKE_SOURCE_DIR}/extras/cpuinfo cpuinfo
                ${CMAKE_SOURCE_DIR}/extras/meminfo meminfo
                ${CMAKE_SOURCE_DIR}/extras/urandom urandom
                ${LIVEAREA_DIR}/icon0.png sce_sys/icon0.png
                ${LIVEAREA_DIR}/pic0.png sce_sys/pic0.png
                ${LIVEAREA_DIR}/startup.png sce_sys/livearea/contents/startup.png
                ${LIVEAREA_DIR}/bg0.png sce_sys/livearea/contents/bg0.png
                ${CMAKE_SOURCE_DIR}/extras/livearea/template.xml sce_sys/livearea/contents/template.xml
                ${CMAKE_SOURCE_DIR}/extras/rgl_config.txt rgl_config.txt
                ${INSTALL_META_FILES}
                )

add_custom_target(send
                  COMMAND echo destroy | nc ${PSVITAIP} 1338
                  COMMAND echo destroy | nc ${PSVITAIP} 1338
                  COMMAND curl -T eboot.bin ftp://${PSVITAIP}:1337/ux0:/app/${VITA_TITLEID}/
                  COMMAND echo launch ${VITA_TITLEID} | nc ${PSVITAIP} 1338
                  DEPENDS ${VITA_VPKNAME}.vpk-vpk
                  )

add_custom_target(send_kvdb
                  COMMAND echo destroy | nc ${PSVITAIP} 1338
                  COMMAND curl -T eboot.bin ftp://${PSVITAIP}:1337/ux0:/app/${VITA_TITLEID}/
                  COMMAND echo launch ux0:/app/${VITA_TITLEID}/eboot.bin | nc ${PSVITAIP} 1338
                  DEPENDS ${VITA_VPKNAME}.vpk-vpk
                  )

add_custom_target(dump
                  COMMAND ${CMAKE_SOURCE_DIR}/extras/scripts/get_dump.sh ${PSVITAIP}
                  COMMAND python3 ${PARSECOREPATH} coredump ${CMAKE_PROJECT_NAME}
                  )

add_custom_target(reboot
                  COMMAND echo reboot | nc ${PSVITAIP} 1338
                  )

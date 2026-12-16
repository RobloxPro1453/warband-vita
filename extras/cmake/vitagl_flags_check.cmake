# Run before every vitaGL make (CMakeLists.txt, vitaGL_build): when the objects in VITAGL_DIR were
# built with other flags (another build dir, e.g. a test build), delete them so make rebuilds them.
set(stamp ${VITAGL_DIR}/vitagl_flags.stamp)
set(old "")
if (EXISTS ${stamp})
  file(READ ${stamp} old)
endif()
if (NOT old STREQUAL VITAGL_MAKE_FLAGS)
  message(STATUS "vitaGL flags changed (${old} -> ${VITAGL_MAKE_FLAGS}): full vitaGL rebuild")
  file(GLOB_RECURSE objs ${VITAGL_DIR}/source/*.o)
  file(REMOVE ${objs} ${VITAGL_DIR}/libvitaGL.a)
  file(WRITE ${stamp} "${VITAGL_MAKE_FLAGS}")
endif()

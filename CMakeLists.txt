cmake_minimum_required(VERSION 3.14)
set(CMAKE_POLICY_VERSION_MINIMUM 3.5 CACHE STRING "Minimum policy version for legacy SDK scripts")

if (NOT DEFINED ENV{VITASDK} AND NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  message(FATAL_ERROR "Define VITASDK (e.g. export VITASDK=$HOME/vitasdk).")
endif ()
set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "Toolchain file")

project(nbajamhd C ASM)
include("${VITASDK}/share/vita.cmake" REQUIRED)

# ---------------------------------------------------------------- per-port settings (edit these)
set(VITA_APP_NAME "NBA JAM HD")        # bubble name
set(VITA_TITLEID "NBAJ00171")        # 4 letters + 5 digits, unique per app
set(VITA_VPKNAME "nbajamhd")
set(VITA_VERSION "01.00")
set(VITA_MKSFOEX_FLAGS "-d ATTRIBUTE2=12")
set(PSVITAIP "192.168.1.100" CACHE STRING "PSVita IP")

set(DATA_PATH "ux0:data/nbajamhd/" CACHE STRING "Game data folder on the Vita (with trailing /)")
set(GAME_APP "NBAJam.app" CACHE STRING "Bundle folder inside DATA_PATH (Payload/<name>.app of the IPA)")
set(GAME_EXECUTABLE "NBAJam" CACHE STRING "CFBundleExecutable from Info.plist")
set(GAME_BUNDLE_ID "com.ea.nbajam.bv" CACHE STRING "CFBundleIdentifier from Info.plist")
set(GAME_VERSION "1.1.71" CACHE STRING "CFBundleVersion from Info.plist")
set(GAME_NAME "NBA JAM" CACHE STRING "CFBundleDisplayName from Info.plist")
set(GAME_APP_DELEGATE "BGAppDelegate" CACHE STRING "App delegate class (used if UIApplicationMain gets none)")
set(GAME_GL_VIEW "BGEAGLView" CACHE STRING "UIView subclass that MainWindow.nib creates for OpenGL")
add_definitions(-DDATA_PATH="${DATA_PATH}" -DGAME_APP="${GAME_APP}" -DGAME_EXECUTABLE="${GAME_EXECUTABLE}"
                -DGAME_BUNDLE_ID="${GAME_BUNDLE_ID}" -DGAME_VERSION="${GAME_VERSION}" -DGAME_NAME="${GAME_NAME}"
                -DGAME_APP_DELEGATE="${GAME_APP_DELEGATE}" -DGAME_GL_VIEW="${GAME_GL_VIEW}")
# ----------------------------------------------------------------

# iOS 8+ apps lay out their UI for a landscape UIScreen (bounds follow the interface orientation): report a 480x320
# screen and drawable and present it without rotation. OFF = old portrait iPhone model (the game rotates itself).
option(GAME_LANDSCAPE_UI "Landscape UIScreen / drawable (iOS 8+ apps)" ON) # NBA JAM 1.1.71: iOS 8
if (GAME_LANDSCAPE_UI)
  add_definitions(-DGAME_LANDSCAPE_UI)
endif()

if (CMAKE_BUILD_TYPE STREQUAL "Debug")
  add_definitions(-DDEBUG_LOADER)
endif()

## Vendored vitaGL (native hardfp; the softfp boundary with the game is handled by SOFTFP wrappers)
set(VITAGL_VENDOR_DIR ${CMAKE_CURRENT_SOURCE_DIR}/vendor/vitaGL)
set(VITAGL_MAKE_FLAGS_STR "NO_DEBUG=1 HAVE_SHADER_CACHE=1 NO_SPLASHSCREEN=1 HAVE_GLSL_UBOS=1 SAMPLERS_SPEEDHACK=1 DRAW_SPEEDHACK=2")
separate_arguments(VITAGL_MAKE_FLAGS UNIX_COMMAND "${VITAGL_MAKE_FLAGS_STR}")
include(ExternalProject)
ExternalProject_Add(
  vitaGL_vendored
  SOURCE_DIR ${VITAGL_VENDOR_DIR}
  BUILD_IN_SOURCE 1
  CONFIGURE_COMMAND ""
  BUILD_COMMAND make ${VITAGL_MAKE_FLAGS}
  INSTALL_COMMAND ""
)
add_library(vitaGL_vendored_lib STATIC IMPORTED)
set_target_properties(vitaGL_vendored_lib PROPERTIES IMPORTED_LOCATION ${VITAGL_VENDOR_DIR}/libvitaGL.a)
add_dependencies(vitaGL_vendored_lib vitaGL_vendored)

include_directories(
  ${VITAGL_VENDOR_DIR}/source
  $ENV{VITASDK}/arm-vita-eabi/include/freetype2
  ${CMAKE_CURRENT_SOURCE_DIR}/source
)

# -ffixed-r9: iOS code treats r9 as a scratch register and doesn't preserve it. If the loader used r9,
# any call to/from the game could corrupt it.
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wl,-q -O2 -g -ffixed-r9 -DSKIP_SPLASHSCREEN -Wall -Wno-unused-function -D_GNU_SOURCE")
set(CMAKE_ASM_FLAGS "${CMAKE_ASM_FLAGS} -ffixed-r9")

add_executable(${CMAKE_PROJECT_NAME}
  source/main.c
  source/log.c
  source/macho.c
  source/asm.S
  source/imports.c
  source/darwin.c
  source/darwin_printf.c
  source/objc_rt.c
  source/foundation.c
  source/uikit.c
  source/text.c
  source/cgraphics.c
  source/sqlite_vita.c
  vendor/sqlite/sqlite3.c
  source/audio.c
  source/movie.c
  source/cxx.c
  source/gles.c
  source/vitagl_no_splash.c
  source/coreaudio.c
  source/input.c
  source/cgbi.c
  source/patch.c
  source/vfp_vector.c
  source/gcd_blocks.c
  source/libcxx.c
  source/cpu.c
  source/profiler.c
)

target_link_libraries(${CMAKE_PROJECT_NAME}
  -Wl,--whole-archive pthread -Wl,--no-whole-archive
  vitaGL_vendored_lib
  vitashark
  SceShaccCgExt
  stdc++
  taihen_stub
  SceShaccCg_stub
  mathneon
  freetype
  png16
  z
  bz2
  m
  kubridge_stub
  SceAppMgr_stub
  SceCtrl_stub
  SceTouch_stub
  SceDisplay_stub
  SceSysmodule_stub
  ScePower_stub
  SceKernelDmacMgr_stub
  SceGxm_stub
  SceCommonDialog_stub
  SceAppUtil_stub
  SceAudio_stub
  SceAudiodec_stub
  SceAvPlayer_stub
  SceIofilemgr_stub
  SceIme_stub
)

# SQLite amalgamation (public domain): no OS layer, the VFS is in source/sqlite_vita.c
set_source_files_properties(vendor/sqlite/sqlite3.c PROPERTIES COMPILE_FLAGS
  "-w -DSQLITE_OS_OTHER=1 -DSQLITE_THREADSAFE=0 -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_OMIT_WAL -DSQLITE_TEMP_STORE=3 -DSQLITE_DEFAULT_MEMSTATUS=0")
set_source_files_properties(source/sqlite_vita.c PROPERTIES COMPILE_FLAGS "-DSQLITE_OS_OTHER=1")

vita_create_self(eboot.bin ${CMAKE_PROJECT_NAME} UNSAFE NOASLR)
# LiveArea: extras/livearea_local/ (made from your own IPA by tools/make_livearea.py, never committed)
# when present, otherwise the generic images in extras/livearea/.
if(EXISTS ${CMAKE_SOURCE_DIR}/extras/livearea_local/icon0.png)
  set(LIVEAREA_DIR ${CMAKE_SOURCE_DIR}/extras/livearea_local)
else()
  set(LIVEAREA_DIR ${CMAKE_SOURCE_DIR}/extras/livearea)
endif()

vita_create_vpk(${VITA_VPKNAME}.vpk ${VITA_TITLEID} eboot.bin
  VERSION ${VITA_VERSION}
  NAME ${VITA_APP_NAME}
  FILE ${LIVEAREA_DIR}/icon0.png sce_sys/icon0.png
  FILE ${LIVEAREA_DIR}/pic0.png sce_sys/pic0.png
  FILE ${LIVEAREA_DIR}/bg0.png sce_sys/livearea/contents/bg0.png
  FILE ${LIVEAREA_DIR}/startup.png sce_sys/livearea/contents/startup.png
  FILE ${LIVEAREA_DIR}/template.xml sce_sys/livearea/contents/template.xml
)


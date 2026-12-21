cmake_minimum_required(VERSION 3.16)
list(APPEND CMAKE_MODULE_PATH ${CMAKE_SOURCE_DIR}/cmake)

if(APPLE)
  if(CMAKE_OSX_ARCHITECTURES MATCHES "arm64")
    # ARM Macs start at OS 11.
    set(CMAKE_OSX_DEPLOYMENT_TARGET "11.0" CACHE STRING "Minimum OS X deployment version")
  else()
    # SDL2 requires at least this version for everything to work properly.
    set(CMAKE_OSX_DEPLOYMENT_TARGET "10.9" CACHE STRING "Minimum OS X deployment version")
  endif()
endif()

project(pd C CXX)

include(TargetArch)
include(FindPkgConfig)
include(AssetUtils)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# On first build set the build type to RelWithDebInfo if it's not already set
if (NOT EXISTS ${CMAKE_BINARY_DIR}/CMakeCache.txt)
  if (NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE "RelWithDebInfo" CACHE STRING "" FORCE)
  endif()
endif()

# Options

set(ROMID "ntsc-final" CACHE STRING "Which ROM to build an executable for: ntsc-final, pal-final or jpn-final")
option(FORCE_CROSSCOMPILE "Force cross compiling" NO)

# Determine target arch

target_architecture(TARGET_ARCH)
if(TARGET_ARCH STREQUAL "i386")
  # for historical reasons
  set(TARGET_ARCH "i686")
endif()

# TODO
set(TARGET_IS_BIG_ENDIAN FALSE)

if((TARGET_ARCH MATCHES "unknown") OR (TARGET_ARCH STREQUAL ""))
  message(FATAL_ERROR "Unknown target arch")
elseif(TARGET_ARCH MATCHES "64")
  set(TARGET_IS_64BIT TRUE)
else()
  set(TARGET_IS_64BIT FALSE)
endif()

message(STATUS "Target arch: ${TARGET_ARCH}")

# Determine target OS and platform identifier ($arch-$os)

if(WIN32)
  # Windows
  set(TARGET_OS "windows")
elseif(APPLE)
  # OSX
  set(TARGET_OS "osx")
elseif(NINTENDO_SWITCH)
  # Switch
  set(TARGET_OS "nswitch")
elseif(UNIX)
  # Generic *nix; assume Linux
  set(TARGET_OS "linux")
else()
  # ???
  message(FATAL_ERROR "Unknown target OS or compiler")
endif()

set(TARGET_PLATFORM "${TARGET_ARCH}-${TARGET_OS}")

message(STATUS "Target platform: ${TARGET_PLATFORM}")

# Calculate version info and binary name

set(VERSION_IS_PAL 0)

if(ROMID STREQUAL "ntsc-final")
  set(VERSION 2)
  set(BIN_REGION "")
elseif(ROMID STREQUAL "pal-final")
  set(VERSION 4)
  set(BIN_REGION ".pal")
  set(VERSION_IS_PAL 1)
elseif(ROMID STREQUAL "jpn-final")
  set(VERSION 5)
  set(BIN_REGION ".jpn")
else()
  message(FATAL_ERROR "Unknown ROM ID: ${ROMID}")
endif()

# git commit hash
execute_process(
  COMMAND git rev-parse --short HEAD
  WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
  OUTPUT_VARIABLE VERSION_HASH
  OUTPUT_STRIP_TRAILING_WHITESPACE
)

# git branch name
execute_process(
  COMMAND git rev-parse --abbrev-ref HEAD
  WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
  OUTPUT_VARIABLE VERSION_BRANCH
  OUTPUT_STRIP_TRAILING_WHITESPACE
)

# Which release Check for Updates follows. A build made from a v* tag looks at
# the stable release; anything else - the CI's branch builds, and a copy
# somebody compiled themselves - looks at the rolling dev prerelease. The CI
# passes this; the default is dev because that is what a build off a branch is.
#
# It has to be decided here rather than worked out at runtime: the release job
# forces the branch name to dabs-mod for both kinds of build, so the binary has
# nothing in it that says which one it was.
if(NOT DEFINED UPDATE_CHANNEL)
  set(UPDATE_CHANNEL "dev")
endif()
if(NOT ((UPDATE_CHANNEL STREQUAL "dev") OR (UPDATE_CHANNEL STREQUAL "stable")))
  message(FATAL_ERROR "UPDATE_CHANNEL must be dev or stable, not ${UPDATE_CHANNEL}")
endif()
set(VERSION_CHANNEL "${UPDATE_CHANNEL}")

# A build the release job made. Only these update themselves unasked: "newer"
# is any other commit, so a build of your own would replace itself with the
# release the first time it was started.
option(PD_RELEASE_BUILD "Built by the release job (updates itself automatically)" OFF)
if(PD_RELEASE_BUILD)
  set(VERSION_RELEASE 1)
else()
  set(VERSION_RELEASE 0)
endif()
message(STATUS "Update channel: ${VERSION_CHANNEL}")

# The file name this build is written to, so the game knows what to call the
# copy Check for Updates downloads. It is worked out here rather than at the
# add_executable() below because versioninfo.h is generated before that point,
# and the two must not be able to disagree about the name.
set(BIN_BASENAME "pd${BIN_REGION}.${TARGET_ARCH}")
if(WIN32)
  # CMake appends .exe to OUTPUT_NAME itself, so the name the target is given
  # and the name on disk are not the same string. The updater wants the one on
  # disk; add_executable() below wants the other.
  set(VERSION_BINNAME "${BIN_BASENAME}.exe")
else()
  set(VERSION_BINNAME "${BIN_BASENAME}")
endif()

set(VERSION_TARGET "${TARGET_PLATFORM}")
set(VERSION_ARCH "${TARGET_ARCH}")
set(VERSION_ROMID "${ROMID}")
set(VERSION_BUILD "${CMAKE_BUILD_TYPE}")

if((VERSION_BRANCH STREQUAL "") OR (VERSION_BRANCH STREQUAL "HEAD"))
  set(VERSION_BRANCH "port-custom")
endif()

message(STATUS "Version: ${VERSION_ROMID}, hash ${VERSION_HASH}, branch ${VERSION_BRANCH}")

configure_file("${CMAKE_SOURCE_DIR}/port/include/versioninfo.h.in" "${CMAKE_BINARY_DIR}/port/include/versioninfo.h" @ONLY)

# The patch notes (patchnotes.txt; the top of that file says how to add an
# entry, port/src/patchnotes.c what the game does with them). The build carries
# the newest entry's number, which is how it knows what an update would bring
# that it does not have, and a copy of the whole file, which is how the main
# menu can say what the update just started brought without asking anything.
#
# Unlike the commit hash, a new entry does not need `cmake -B build .` by hand:
# the file is a configure dependency, so the next build configures again.
set(PATCHNOTES_FILE "${CMAKE_SOURCE_DIR}/patchnotes.txt")
set(PATCHNOTES_NUMBER 0)
set(PATCHNOTES_BYTES "")
if(EXISTS "${PATCHNOTES_FILE}")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${PATCHNOTES_FILE}")
  file(STRINGS "${PATCHNOTES_FILE}" PATCHNOTES_HEADERS REGEX "^notes +[0-9]+")
  foreach(PATCHNOTES_LINE IN LISTS PATCHNOTES_HEADERS)
    string(REGEX MATCH "^notes +([0-9]+)" PATCHNOTES_MATCH "${PATCHNOTES_LINE}")
    if(CMAKE_MATCH_1 GREATER PATCHNOTES_NUMBER)
      set(PATCHNOTES_NUMBER "${CMAKE_MATCH_1}")
    endif()
  endforeach()
  file(READ "${PATCHNOTES_FILE}" PATCHNOTES_HEX HEX)
  string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," PATCHNOTES_BYTES "${PATCHNOTES_HEX}")
endif()
message(STATUS "Patch notes: newest entry ${PATCHNOTES_NUMBER}")
configure_file("${CMAKE_SOURCE_DIR}/port/include/patchnotesdata.h.in" "${CMAKE_BINARY_DIR}/port/include/patchnotesdata.h" @ONLY)

set(ASSET_DIR "src/assets/${ROMID}")
set(GENERATED_DIR "src/generated/${ROMID}")

set(ENV{ROMID} ${ROMID})

# Build folder postfix

set(BUILD_ID "${VERSION_ROMID}-${VERSION_TARGET}")

# Compiler defs

add_definitions(
  -DMATCHING=0
  -DPIRACYCHECKS=0
  -DROM_SIZE=32
  -DAVOID_UB=1
  -D_LANGUAGE_C=1
  -DPAL=${VERSION_IS_PAL}
  -DVERSION=${VERSION}
)

if(TARGET_IS_64BIT)
  add_definitions(-DPLATFORM_64BIT=1)
endif()

# Compiler flags

# Include directories
include_directories("${CMAKE_SOURCE_DIR}/include")
include_directories("${CMAKE_SOURCE_DIR}/include/PR")
include_directories("${CMAKE_SOURCE_DIR}/src/include")
include_directories("${CMAKE_BINARY_DIR}/src/generated/${ROMID}")
include_directories("${CMAKE_SOURCE_DIR}/src/lib/ultra/audio")
include_directories("${CMAKE_SOURCE_DIR}/port/include")
include_directories("${CMAKE_BINARY_DIR}/port/include")

# The decomp is built at -Og. Two things that made -O2 play a different game
# were found on 2026-09-06 (a sincosf the game had to define, and an
# uninitialised pad2.flags in chrTickGoPos; CLAUDE-notes/performance.md), and
# with them fixed the seeded replay is identical at -Og and -O2 on a match and
# a solo mission. The whole decomp at -O2 measured no faster than the hot
# files alone (PD_HOT_O2 below), so it stays an option.
option(PD_DECOMP_O2 "Compile the whole decomp at -O2 instead of -Og" OFF)
if(NOT (CMAKE_BUILD_TYPE STREQUAL "Debug"))
  if(PD_DECOMP_O2)
    add_compile_options(-O2)
  else()
    add_compile_options(-Og)
  endif()
endif()

# Common CFLAGS
add_compile_options(
  -fno-inline-functions
  -fno-strict-aliasing
  -funsigned-char
  -fwrapv
  -include "versioninfo.h"
)

# Common warning flags
add_compile_options(
  -Wall
  -Wno-address
  -Wno-int-in-bool-context
  -Wno-misleading-indentation
  -Wno-missing-braces
  -Wno-multichar
  -Wno-tautological-compare
  -Wno-unused-but-set-variable
  -Wno-unused-value
  -Wno-unused-variable
  -fdiagnostics-color=always
)

# C specific flags
add_compile_options($<$<COMPILE_LANGUAGE:C>:-Wno-pointer-sign>)

# C++ specific flags
add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-Wno-unused-function>)

# Platform-specific flags
if (APPLE)
  # Make it look for libs in the executable folder manually since CMake's rpath system is wack
  set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -rpath @executable_path")
else()
  # This warning is not recognized by XCode/Clang for some reason.
  add_compile_options(-Wno-format-truncation)
endif()

# Dependencies

set(LIBS )

# SDL2
find_package(SDL2 REQUIRED)
if(NINTENDO_SWITCH)
  if(NOT SDL2_LIBRARY OR NOT SDL2_INCLUDE_DIR)
    # sometimes FindSDL2 just wants us to suffer and does not set these
    set(SDL2_LIBRARY "SDL2")
    set(SDL2_INCLUDE_DIR "${DEVKITPRO}/portlibs/switch/include/SDL2")
  endif()
endif()
include_directories(SYSTEM "${SDL2_INCLUDE_DIR}")
list(APPEND LIBS "${SDL2_LIBRARY}")

# ZLib
find_package(ZLIB REQUIRED)

# What Ghost Trials reaches the ghost server over. See the note at the top of
# port/src/ghostnet.c for why this is two different things.
if(WIN32)
  # WinHTTP, which is part of Windows. Nothing to find and nothing to ship -
  # no libcurl, none of the dozen DLLs under it, and no CA bundle question,
  # because certificates are the operating system's business.
  message(STATUS "using WinHTTP - ghost server support enabled")
  list(APPEND LIBS winhttp)
else()
  # libcurl everywhere else, there being no system HTTP API to use instead.
  # macOS carries it in the SDK; on Linux it is libcurl4-openssl-dev to build
  # against and libcurl4, which every desktop already has, to run.
  find_package(CURL QUIET)

  if(CURL_FOUND)
    message(STATUS "libcurl found - ghost server support enabled")
    add_definitions(-DPD_HAVE_CURL)
    include_directories(SYSTEM ${CURL_INCLUDE_DIRS})
    list(APPEND LIBS ${CURL_LIBRARIES})
  else()
    # Loudly, and naming the package. This was a STATUS line that nobody reads
    # away from a developer machine where curl happens to be installed, and
    # every CI job silently built accounts, leaderboards and uploads out of
    # the release for as long as it stayed one.
    message(WARNING
      "libcurl not found - Ghost Trials will build WITHOUT accounts, leaderboards "
      "or uploads, and its network menus will say so. Install libcurl4-openssl-dev "
      "on Debian or Ubuntu.")
  endif()
endif()
if(ZLIB_INCLUDE_DIR)
  include_directories(SYSTEM "${ZLIB_INCLUDE_DIR}")
endif()
list(APPEND LIBS "${ZLIB_LIBRARY}")

# GL
if(NOT GL_LIBRARY)
  if(WIN32)
    set(GL_LIBRARY opengl32)
  elseif(NINTENDO_SWITCH)
    set(GL_LIBRARY EGL glapi drm_nouveau)
  elseif(APPLE)
    set(GL_LIBRARY "-framework OpenGL")
  else()
    set(GL_LIBRARY GL)
  endif()
endif()
list(APPEND LIBS "${GL_LIBRARY}")

# Vulkan: the second renderer (port/fast3d/gfx_vulkan.cpp, Video.Renderer).
# Nothing links against a Vulkan library - SDL finds the loader at run time,
# and a machine without one starts on OpenGL - so all it needs to build is
# the headers and shaderc, which compiles its combiner shaders as they are
# first seen. Without either the build goes on with OpenGL alone.
option(PD_VULKAN "Build the Vulkan renderer" ON)
if(PD_VULKAN AND NOT NINTENDO_SWITCH)
  find_path(VULKAN_HEADERS_DIR vulkan/vulkan.h)
  find_path(SHADERC_INCLUDE_DIR shaderc/shaderc.h)
  # Static only: a shared shaderc (or its DLL's import library) would be one
  # more library every player has to have before the game starts at all. The
  # combined archive carries glslang and SPIRV-Tools, except where Debian and
  # Ubuntu split them back out, so whichever of their static parts are there
  # go in after it, dependants first.
  find_library(SHADERC_LIBRARY NAMES libshaderc_combined.a)
  set(PD_VULKAN_LIBS "")
  if(SHADERC_LIBRARY)
    list(APPEND PD_VULKAN_LIBS "${SHADERC_LIBRARY}")
    foreach(part glslang MachineIndependent GenericCodeGen OSDependent OGLCompiler HLSL
                 glslang-default-resource-limits SPIRV SPIRV-Tools-opt SPIRV-Tools)
      find_library(SHADERC_PART_${part} NAMES "lib${part}.a")
      if(SHADERC_PART_${part})
        list(APPEND PD_VULKAN_LIBS "${SHADERC_PART_${part}}")
      endif()
    endforeach()
    # MSYS2's shaderc is built on winpthreads, which Windows links whole and
    # static below, for everything
    if(NOT WIN32)
      list(APPEND PD_VULKAN_LIBS pthread)
    endif()
  endif()

  set(PD_VULKAN_OK FALSE)
  if(VULKAN_HEADERS_DIR AND SHADERC_INCLUDE_DIR AND SHADERC_LIBRARY)
    # That it all links, which a split or partial install may not
    include(CheckCXXSourceCompiles)
    set(CMAKE_REQUIRED_INCLUDES "${SHADERC_INCLUDE_DIR}")
    set(CMAKE_REQUIRED_LIBRARIES ${PD_VULKAN_LIBS})
    if(WIN32)
      list(APPEND CMAKE_REQUIRED_LIBRARIES -static-libstdc++)
    endif()
    check_cxx_source_compiles("
      #include <shaderc/shaderc.h>
      int main() {
        shaderc_compiler_t c = shaderc_compiler_initialize();
        shaderc_compilation_result_t r = shaderc_compile_into_spv(c, \"\", 0, shaderc_vertex_shader, \"\", \"main\", 0);
        shaderc_result_release(r);
        shaderc_compiler_release(c);
        return 0;
      }" PD_SHADERC_LINKS)
    unset(CMAKE_REQUIRED_INCLUDES)
    unset(CMAKE_REQUIRED_LIBRARIES)
    set(PD_VULKAN_OK ${PD_SHADERC_LINKS})
  endif()

  if(PD_VULKAN_OK)
    message(STATUS "Vulkan renderer enabled (${SHADERC_LIBRARY})")
    add_definitions(-DPD_HAVE_VULKAN)
    include_directories(SYSTEM "${VULKAN_HEADERS_DIR}" "${SHADERC_INCLUDE_DIR}")
    list(APPEND LIBS ${PD_VULKAN_LIBS})
  else()
    message(WARNING
      "Vulkan headers or a static shaderc not found - building with the OpenGL renderer only. "
      "Install libvulkan-dev and libshaderc-dev on Debian or Ubuntu, or mingw-w64-x86_64-vulkan-headers "
      "and mingw-w64-x86_64-shaderc on MSYS2.")
  endif()
endif()

# Platform-specific extra libs
if(NOT EXTRA_LIBRARIES)
  if(WIN32)
    # winpthreads whole and static, and libgcc static, which would otherwise
    # bring the DLL in again. Linked only where something asked for it, the
    # exe had pthread_mutex_lock of its own and pthread_cond_wait from
    # libwinpthread-1.dll: one mutex run by two copies, whose layouts differ
    # between versions, and the in-game updater replaces only the exe - so an
    # updated install crashed the first time Vulkan's worker waited.
    set(EXTRA_LIBRARIES dbghelp -static-libstdc++ -static-libgcc
        -Wl,-Bstatic,--whole-archive -lwinpthread -Wl,--no-whole-archive,-Bdynamic)
  elseif(NINTENDO_SWITCH)
    set(EXTRA_LIBRARIES stdc++ pthread)
  else()
    set(EXTRA_LIBRARIES stdc++ m dl)
  endif()
endif()
list(APPEND LIBS "${EXTRA_LIBRARIES}")

# Sources

file(GLOB_RECURSE SRC_PORT "${CMAKE_SOURCE_DIR}/port/*.c")
file(GLOB_RECURSE SRC_PORT_CXX "${CMAKE_SOURCE_DIR}/port/*.cpp")
# RARLAB's unrar, for .rar mod downloads (port/src/external/unrar, see its
# license.txt). Its files include one another, so only the makefile's objects
# are compiled, as its library target does.
list(FILTER SRC_PORT_CXX EXCLUDE REGEX "/external/unrar/")
set(SRC_UNRAR
  strlist strfn pathfn smallfn global file filefn filcreat archive arcread unicode
  system crypt crc rawread encname resource match timefn rdwrfn consio options
  errhnd rarvm secpassword rijndael getbits sha1 sha256 blake2s hash extinfo
  extract volume list find unpack headers threadpool rs16 cmddata ui largepage
  filestr scantree dll qopen
)
if(WIN32)
  list(APPEND SRC_UNRAR isnt motw) # Windows-only sources, unguarded
endif()
list(TRANSFORM SRC_UNRAR PREPEND "${CMAKE_SOURCE_DIR}/port/src/external/unrar/")
list(TRANSFORM SRC_UNRAR APPEND ".cpp")
set_source_files_properties(${SRC_UNRAR} PROPERTIES
  COMPILE_DEFINITIONS "RARDLL;SILENT;_FILE_OFFSET_BITS=64;_LARGEFILE_SOURCE"
  COMPILE_OPTIONS "-w"
)
list(APPEND SRC_PORT_CXX ${SRC_UNRAR})

# The patch half of HDiffPatch (port/src/external/hdiffpatch, MIT), for the
# GoldenEye XBLA Community Edition updater the player supplies (its art only). Its files
# include one another from its own root, and it is built without its threads.
list(FILTER SRC_PORT EXCLUDE REGEX "/external/hdiffpatch/")
set(HDP_DIR "${CMAKE_SOURCE_DIR}/port/src/external/hdiffpatch")
set(SRC_HDP
  "${HDP_DIR}/hdpglue.c"
  "${HDP_DIR}/file_for_patch.c"
  "${HDP_DIR}/libHDiffPatch/HPatch/patch.c"
  "${HDP_DIR}/libHDiffPatch/HDiff/private_diff/limit_mem_diff/adler_roll.c"
  "${HDP_DIR}/dirDiffPatch/dir_patch/dir_patch.c"
  "${HDP_DIR}/dirDiffPatch/dir_patch/dir_patch_tools.c"
  "${HDP_DIR}/dirDiffPatch/dir_patch/new_dir_output.c"
  "${HDP_DIR}/dirDiffPatch/dir_patch/new_stream.c"
  "${HDP_DIR}/dirDiffPatch/dir_patch/ref_stream.c"
  "${HDP_DIR}/dirDiffPatch/dir_patch/res_handle_limit.c"
)
set_source_files_properties(${SRC_HDP} PROPERTIES
  INCLUDE_DIRECTORIES "${HDP_DIR}"
  COMPILE_DEFINITIONS "_GNU_SOURCE;_FILE_OFFSET_BITS=64;_IS_USED_MULTITHREAD=0;_IS_NEED_WINDOW_DIFF=0"
  COMPILE_OPTIONS "-w;-O2"
)
list(APPEND SRC_PORT ${SRC_HDP})


# Recast/Detour (port/src/external/recastnavigation, zlib, v1.6.0 - see its
# VERSION.txt), for the simulants' navmesh. Only the port's wrapper,
# port/src/simnav.cpp, its links, port/src/simnavlinks.cpp, and the simulants' agents,
# port/src/simnavagents.cpp, include it. -O2: a build runs at stage load.
# DT_POLYREF64 and DT_VIRTUAL_QUERYFILTER (simnavagents.cpp's filter prices
# ways blamed for a stuck simulant) must be the same for the library and the wrapper.
list(FILTER SRC_PORT_CXX EXCLUDE REGEX "/external/recastnavigation/")
set(RECAST_DIR "${CMAKE_SOURCE_DIR}/port/src/external/recastnavigation")
file(GLOB SRC_RECAST
  "${RECAST_DIR}/Recast/Source/*.cpp"
  "${RECAST_DIR}/Detour/Source/*.cpp"
  "${RECAST_DIR}/DetourCrowd/Source/*.cpp"
  "${RECAST_DIR}/DetourTileCache/Source/*.cpp"
)
set(RECAST_INCLUDES
  "${RECAST_DIR}/Recast/Include"
  "${RECAST_DIR}/Detour/Include"
  "${RECAST_DIR}/DetourCrowd/Include"
  "${RECAST_DIR}/DetourTileCache/Include"
)
set_source_files_properties(${SRC_RECAST} PROPERTIES
  INCLUDE_DIRECTORIES "${RECAST_INCLUDES}"
  COMPILE_DEFINITIONS "DT_POLYREF64=1;DT_VIRTUAL_QUERYFILTER=1"
  COMPILE_OPTIONS "-w;-O2"
)
set_source_files_properties("${CMAKE_SOURCE_DIR}/port/src/simnav.cpp" "${CMAKE_SOURCE_DIR}/port/src/simnavlinks.cpp"
  "${CMAKE_SOURCE_DIR}/port/src/simnavagents.cpp" PROPERTIES
  INCLUDE_DIRECTORIES "${RECAST_INCLUDES}"
  COMPILE_DEFINITIONS "DT_POLYREF64=1;DT_VIRTUAL_QUERYFILTER=1"
  COMPILE_OPTIONS "-O2"
)
list(APPEND SRC_PORT_CXX ${SRC_RECAST})

# The display list interpreter (port/fast3d) is the port's own C++, not
# decompiled code, and it is where a crowded frame spends most of its main
# thread: every vertex is lit and transformed and every triangle written out
# in software before the GPU sees it. -Og leaves that path unvectorised and
# uninlined, so it alone goes at -O2; the -Og above is for the decomp.
file(GLOB SRC_FAST3D "${CMAKE_SOURCE_DIR}/port/fast3d/*.cpp")
set_source_files_properties(${SRC_FAST3D} PROPERTIES
  COMPILE_OPTIONS "-O2;-finline-functions"
)

# The XBLA mesh loader is the same kind of loop: every skinned mesh posed, and
# the release's reflections worked out per vertex, per model, every frame. At
# -Og its small helpers (xblaMeshRound, the matrix transforms) stay calls. No
# -march or fast maths, so the floats - and the shot test that reads the posed
# triangles - come out the same.
set_source_files_properties("${CMAKE_SOURCE_DIR}/port/src/xblamesh.c" PROPERTIES
  COMPILE_OPTIONS "-O2;-finline-functions"
)

# Enhance Textures' resampler is a few float loops over every texel a texture
# uploads, run on the render thread as the texture is first drawn. Its clamps
# are min/max on floats, which the vectoriser will not touch while NaN and
# signed-zero rules apply, so at -O2 a 64x64 texture at 8x costs 7 ms and at
# -O3 with fast maths 2.3 ms (the down pass alone 4.2 ms to 0.6). Its inputs
# are bytes over 255 and never NaN; the output differs by one 8-bit step in a
# few texels in a million.
set_source_files_properties("${CMAKE_SOURCE_DIR}/port/fast3d/gfx_texscale.cpp" PROPERTIES
  COMPILE_OPTIONS "-O3;-ffast-math"
)

# PD_HOT_O2: the decompiled files a crowded match spends its time in
# (collision, character movement and AI, model animation, room and portal
# visibility) at -O2 as well. Worth about 3% of the main thread on an 80-sim
# match (25.4M to 24.6M instructions a frame); -O3 gains another 1% and is not
# worth the code size. Shown behaviour-preserving by the seeded replay.
option(PD_HOT_O2 "Compile the hottest decompiled files at -O2" ON)
if(PD_HOT_O2)
  set(SRC_HOT
    "${CMAKE_SOURCE_DIR}/src/lib/collision.c"
    "${CMAKE_SOURCE_DIR}/src/lib/model.c"
    "${CMAKE_SOURCE_DIR}/src/lib/modelasm_c.c"
    "${CMAKE_SOURCE_DIR}/src/lib/lib_17ce0.c"
    "${CMAKE_SOURCE_DIR}/src/game/chr.c"
    "${CMAKE_SOURCE_DIR}/src/game/chraction.c"
    "${CMAKE_SOURCE_DIR}/src/game/chrai.c"
    "${CMAKE_SOURCE_DIR}/src/game/chraicommands.c"
    "${CMAKE_SOURCE_DIR}/src/game/prop.c"
    "${CMAKE_SOURCE_DIR}/src/game/bg.c"
    "${CMAKE_SOURCE_DIR}/src/game/bot.c"
    "${CMAKE_SOURCE_DIR}/src/game/pad.c"
  )
  set_source_files_properties(${SRC_HOT} PROPERTIES COMPILE_OPTIONS "-O2")
endif()

file(GLOB_RECURSE SRC_GAME "${CMAKE_SOURCE_DIR}/src/game/*.c")

file(GLOB SRC_LIB_MP3 "${CMAKE_SOURCE_DIR}/src/lib/mp3/*.c")
file(GLOB SRC_LIB_NAUDIO "${CMAKE_SOURCE_DIR}/src/lib/naudio/*.c")
file(GLOB SRC_LIB_ULTRA_AUDIO "${CMAKE_SOURCE_DIR}/src/lib/ultra/audio/*.c")
file(GLOB SRC_LIB_GU "${CMAKE_SOURCE_DIR}/src/lib/ultra/gu/*.c")
set(SRC_LIB
  src/lib/ultra/io/vimodentsclan1.c
  src/lib/ultra/io/vimodepallan1.c
  src/lib/ultra/io/vimodempallan1.c
  src/lib/ultra/io/vitbl.c
  src/lib/ailist.c
  src/lib/anim.c
  src/lib/args.c
  src/lib/audiodma.c
  src/lib/audiomgr.c
  src/lib/base.c
  src/lib/collision.c
  src/lib/debughud.c
  src/lib/dma.c
  src/lib/fault.c
  src/lib/joy.c
  src/lib/lib_2f490_c.c
  src/lib/lib_2fc60.c
  src/lib/lib_3e3e0.c
  src/lib/lib_04f60nb.c
  src/lib/lib_17ce0.c
  src/lib/lib_034d0.c
  src/lib/lib_39c80.c
  src/lib/lib_15850.c
  src/lib/mema.c
  src/lib/memp.c
  src/lib/model.c
  src/lib/modelasm_c.c
  src/lib/mp3.c
  src/lib/mtx_c.c
  src/lib/mtx.c
  src/lib/music.c
  src/lib/path.c
  src/lib/profile.c
  src/lib/rdp.c
  src/lib/rmon.c
  src/lib/rng_c.c
  src/lib/rzip_c.c
  src/lib/snd.c
  src/lib/speaker.c
  src/lib/varsinit.c
  src/lib/vi.c
  src/textureconfig.c
)
list(PREPEND SRC_LIB "${CMAKE_SOURCE_DIR}")

set(SRC
  ${SRC_GAME}
  ${SRC_PORT}
  ${SRC_PORT_CXX}
  ${SRC_LIB_MP3}
  ${SRC_LIB_NAUDIO}
  ${SRC_LIB_ULTRA_AUDIO}
  ${SRC_LIB_GU}
  ${SRC_LIB}
)

if(WIN32)
  list(APPEND SRC "${CMAKE_SOURCE_DIR}/dist/windows/icon.rc")
  list(APPEND LIBS powrprof) # unrar's system.cpp
  list(APPEND LIBS ws2_32 winmm) # ENet (port/external/enet.c), the netplay transport
endif()

# Asset files

generate_asset_headers("lang/" "${CMAKE_SOURCE_DIR}/tools/assetmgr/mklang" "en" JSON_HEADERS)
generate_asset_headers("pads/" "${CMAKE_SOURCE_DIR}/tools/assetmgr/mkpads" "" JSON_HEADERS)
generate_asset_headers("tiles/" "${CMAKE_SOURCE_DIR}/tools/assetmgr/mktiles" "" JSON_HEADERS)
generate_asset_headers("animations.json" "${CMAKE_SOURCE_DIR}/tools/assetmgr/mkanims" "" JSON_HEADERS)
generate_asset_headers("sequences.json" "${CMAKE_SOURCE_DIR}/tools/assetmgr/mksequences" "" JSON_HEADERS)
generate_asset_headers("textures.json" "${CMAKE_SOURCE_DIR}/tools/assetmgr/mktextures" "" JSON_HEADERS)

add_custom_target(pd_headers ALL DEPENDS ${JSON_HEADERS})

# Language packs: lang/<code>/ compiled into packs embedded in the binary
# (tools/langpack/build.py, CLAUDE-notes/languages.md). With no languages in
# lang/, or no Python, the table is empty and the game is English only.
set(LANGPACK_C "${CMAKE_BINARY_DIR}/langpacks.c")
file(GLOB_RECURSE LANG_SOURCES CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/lang/*.json")
# lang/_source/ is the generated English catalogs (tools/langpack/extract.py), not a language
list(FILTER LANG_SOURCES EXCLUDE REGEX "/lang/_source/")
find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
  add_custom_command(
    OUTPUT ${LANGPACK_C}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/langpack/build.py
            --src ${CMAKE_SOURCE_DIR}/lang --embed ${LANGPACK_C} --quiet
    DEPENDS ${CMAKE_SOURCE_DIR}/tools/langpack/build.py
            ${CMAKE_SOURCE_DIR}/tools/langpack/check.py
            ${CMAKE_SOURCE_DIR}/tools/langpack/latin.py
            ${LANG_SOURCES}
    COMMENT "Building language packs"
  )
else()
  message(WARNING "No Python 3: the build embeds no language packs")
  file(WRITE ${LANGPACK_C} "#include <stddef.h>\nstruct langpackembedded { const char *code; const char *text; unsigned int len; };\nconst struct langpackembedded g_LangPacksEmbedded[] = { { NULL, NULL, 0 } };\nconst int g_LangNumPacksEmbedded = 0;\n")
endif()
list(APPEND SRC ${LANGPACK_C})

# Game target

set(BIN_NAME "${BIN_BASENAME}")
add_executable(pd ${SRC})
add_dependencies(pd pd_headers)
target_link_libraries(pd ${LIBS})
set_target_properties(pd PROPERTIES OUTPUT_NAME "${BIN_NAME}")
if(WIN32)
  set_target_properties(pd PROPERTIES WIN32_EXECUTABLE TRUE)
endif()

# pd-nettest: the netplay transport, buffers and delta codec tested on their
# own (tools/nettest/nettest.c), with none of the game linked in. Not built by
# default: `cmake --build build --target pd-nettest`, then run it.
add_executable(pd-nettest EXCLUDE_FROM_ALL
  "${CMAKE_SOURCE_DIR}/tools/nettest/nettest.c"
  "${CMAKE_SOURCE_DIR}/tools/nettest/nettesthostile.c"
  "${CMAKE_SOURCE_DIR}/tools/nettest/nettestsnap.c"
  "${CMAKE_SOURCE_DIR}/port/src/net/netsnap.c"
  "${CMAKE_SOURCE_DIR}/port/src/net/netcmd.c"
  "${CMAKE_SOURCE_DIR}/port/src/net/netbuf.c"
  "${CMAKE_SOURCE_DIR}/port/src/net/netdelta.c"
  "${CMAKE_SOURCE_DIR}/port/src/net/nettransport.c"
  "${CMAKE_SOURCE_DIR}/port/external/enet.c"
)
if(WIN32)
  target_link_libraries(pd-nettest ws2_32 winmm -static-libgcc)
else()
  target_link_libraries(pd-nettest m)
endif()

# Additional commands for specific platforms.

if(NINTENDO_SWITCH)
  add_custom_command(TARGET pd POST_BUILD
    COMMAND nacptool --create "Perfect Dark" "fgsfds and contributors" "${VERSION_ROMID}/${VERSION_BRANCH}/${VERSION_HASH}" "${BIN_NAME}.nacp"
    COMMAND aarch64-none-elf-strip -o ${CMAKE_BINARY_DIR}/${BIN_NAME}.stripped.elf ${CMAKE_BINARY_DIR}/${BIN_NAME}.elf
    COMMAND elf2nro ${CMAKE_BINARY_DIR}/${BIN_NAME}.stripped.elf ${CMAKE_BINARY_DIR}/${BIN_NAME}.nro --icon=${CMAKE_SOURCE_DIR}/dist/nswitch/icon.jpg --nacp=${BIN_NAME}.nacp
  )
endif()

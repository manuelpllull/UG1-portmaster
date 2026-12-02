# The PortMaster build: Linux, SDL 2 and the system's GLES (docs/PORTMASTER_PLAN.md). Included by CMakeLists.txt,
# after project().
#
#   armhf (the handhelds), in the image of portmaster/Dockerfile.armhf:
#   cmake -S . -B build-armhf -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/armhf-linux.cmake
#
# One binary for every PortMaster system that runs 32-bit ports: ARMv7-A with NEON, no ARMv8-only instructions.

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

set(NFSU_VERSION "1.0.1")
option(NFSU_LOG_DEBUG   "Verbose runtime logging" OFF)
option(NFSU_ASSERT_SOFT "Log failed assertions instead of trapping" OFF)

include(cmake/sources.cmake)

# NFSU_X86_TEST: the same code for 32-bit x86 (32-bit pointers, as on armhf), for smoke tests on a PC with Mesa
# (tools/smoke/). SSE2 arithmetic, no x87: floats round as on ARM.
option(NFSU_X86_TEST "32-bit x86 test build (tools/smoke)" OFF)
if(NFSU_X86_TEST)
  set(NFSU_ARCH_FLAGS -m32 -march=pentium4 -msse2 -mfpmath=sse)
  add_link_options(-m32)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm|ARM)")
  set(NFSU_ARCH_FLAGS -march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard -mtune=cortex-a53)
else()
  message(FATAL_ERROR "The Linux build targets armhf (${CMAKE_SYSTEM_PROCESSOR} given): use cmake/armhf-linux.cmake, "
                      "or -DNFSU_X86_TEST=ON for the x86 test build")
endif()
set(NFSU_COMMON_FLAGS
  ${NFSU_ARCH_FLAGS}
  # Every multiply and add rounded on its own (VFPv4 has fused multiply-add; the x87 results the native code
  # reproduces are not fused).
  -ffp-contract=off
  -fno-math-errno
  -fno-exceptions -fno-asynchronous-unwind-tables -fno-unwind-tables
  -ffunction-sections -fdata-sections
  -Wall -Wextra
  -ffile-prefix-map=${CMAKE_SOURCE_DIR}/=
)
set(NFSU_DEFINES WITH_MMX NFSU_PORTMASTER)
# 64-bit file offsets and inode numbers: 32-bit readdir and stat fail (EOVERFLOW) on file systems with large ones.
set(NFSU_RUNTIME_DEFINES ${NFSU_DEFINES} NFSU_VERSION="${NFSU_VERSION}" _FILE_OFFSET_BITS=64)
if(NFSU_LOG_DEBUG)
  list(APPEND NFSU_RUNTIME_DEFINES NFSU_LOG_DEBUG)
endif()
if(NFSU_ASSERT_SOFT)
  list(APPEND NFSU_RUNTIME_DEFINES NFSU_ASSERT_SOFT)
endif()

find_package(SDL2 REQUIRED)
if(TARGET SDL2::SDL2)
  set(NFSU_SDL2 SDL2::SDL2)
else()
  set(NFSU_SDL2 ${SDL2_LIBRARIES})
endif()

set(NFSU_GENERATED_DIR "${CMAKE_SOURCE_DIR}/src/nfsu/generated" CACHE PATH "Generated game code (tools/generate.ps1)")
if(NFSU_EMBED_EXE)
  set_property(SOURCE "${NFSU_GENERATED_DIR}/nfsu_image.cpp" APPEND PROPERTY COMPILE_DEFINITIONS NFSU_EMBED_EXE)
endif()
set(NFSU_INCLUDES
  ${CMAKE_SOURCE_DIR}/include
  ${CMAKE_SOURCE_DIR}/src/nfsu
  ${NFSU_GENERATED_DIR}
  ${SDL2_INCLUDE_DIRS}
)

# The runtime sources that build without the generated code, compiled only (no binary).
if(NFSU_RUNTIME_CHECK)
  add_library(nfsu_runtime_check OBJECT ${NFSU_STANDALONE_SOURCES})
  target_compile_options(nfsu_runtime_check PRIVATE ${NFSU_COMMON_FLAGS} -O2)
  target_compile_definitions(nfsu_runtime_check PRIVATE ${NFSU_RUNTIME_DEFINES})
  target_include_directories(nfsu_runtime_check PRIVATE ${NFSU_INCLUDES})
  target_link_libraries(nfsu_runtime_check PRIVATE ${NFSU_SDL2})
  return()
endif()

file(GLOB NFSU_GENERATED_SOURCES CONFIGURE_DEPENDS "${NFSU_GENERATED_DIR}/*.cpp")
if(NOT NFSU_GENERATED_SOURCES)
  message(FATAL_ERROR "${NFSU_GENERATED_DIR} is empty: run tools/recompiler/generate.py first, or configure with "
                      "-DNFSU_RUNTIME_CHECK=ON")
endif()

# Generated game code: large; -O2, no SLP vectorisation (it packs guest stores into NEON stores through the stack).
add_library(nfsu_game OBJECT ${NFSU_GENERATED_SOURCES})
if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
  set(NFSU_NO_SLP -fno-slp-vectorize)
else()
  set(NFSU_NO_SLP -fno-tree-slp-vectorize)
endif()
target_compile_options(nfsu_game PRIVATE ${NFSU_COMMON_FLAGS} -O2 ${NFSU_NO_SLP}
                       -Wno-unused-label -Wno-unused-variable -Wno-unused-parameter -Wno-unused-but-set-variable
                       -Wno-unused-function -Wno-parentheses-equality -Wno-self-assign)
# Start-up method registration (nfsu.cpp, runs once) gains nothing from -O2 and compiles much faster at -O1.
set(NFSU_LIGHT_SOURCES ${NFSU_GENERATED_SOURCES})
list(FILTER NFSU_LIGHT_SOURCES INCLUDE REGEX "/nfsu\.cpp$")
set_source_files_properties(${NFSU_LIGHT_SOURCES} PROPERTIES COMPILE_OPTIONS -O1)
target_compile_definitions(nfsu_game PRIVATE ${NFSU_DEFINES})
target_include_directories(nfsu_game PRIVATE ${NFSU_INCLUDES})

add_library(nfsu_runtime OBJECT ${NFSU_RUNTIME_SOURCES})
target_compile_options(nfsu_runtime PRIVATE ${NFSU_COMMON_FLAGS} -O2)
target_compile_definitions(nfsu_runtime PRIVATE ${NFSU_RUNTIME_DEFINES})
target_include_directories(nfsu_runtime PRIVATE ${NFSU_INCLUDES})

# nfsu.armhf: the PortMaster binary. SDL 2 is the system's (PortMaster's runtime), GLES comes through SDL.
add_executable(nfsu src/nfsu/main.cpp $<TARGET_OBJECTS:nfsu_game> $<TARGET_OBJECTS:nfsu_runtime>)
set_target_properties(nfsu PROPERTIES OUTPUT_NAME "nfsu.armhf" SUFFIX "")
target_compile_options(nfsu PRIVATE ${NFSU_COMMON_FLAGS} -O2)
target_compile_definitions(nfsu PRIVATE ${NFSU_RUNTIME_DEFINES})
target_include_directories(nfsu PRIVATE ${NFSU_INCLUDES})
target_link_options(nfsu PRIVATE -Wl,--gc-sections -Wl,-O1)
target_link_libraries(nfsu PRIVATE ${NFSU_SDL2} pthread dl m)
# The handhelds' button prompts, read beside the binary (src/nfsu/prompts.cpp, tools/glyphs_handheld.py).
add_custom_command(TARGET nfsu POST_BUILD
                   COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_SOURCE_DIR}/assets/glyphs_handheld.bin
                           $<TARGET_FILE_DIR:nfsu>/glyphs.bin)

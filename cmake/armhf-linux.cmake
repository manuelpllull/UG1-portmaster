# Cross toolchain for the PortMaster build: 32-bit ARM Linux (armhf) against Debian 10's armhf C library and libstdc++
# (glibc 2.28), with the SDL 2 the build image installs in /opt/r36s (portmaster/Dockerfile.armhf).
# The compiler is the image's clang (/opt/llvm) with lld; Debian 10's own gcc 8 is too old for this code.
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR armv7l)

set(NFSU_LINUX_LLVM "/opt/llvm" CACHE PATH "LLVM root of the build image")
if(NOT EXISTS "${NFSU_LINUX_LLVM}/bin/clang")
  message(FATAL_ERROR "${NFSU_LINUX_LLVM}/bin/clang not found: build in the image of portmaster/Dockerfile.armhf")
endif()
set(CMAKE_C_COMPILER "${NFSU_LINUX_LLVM}/bin/clang")
set(CMAKE_CXX_COMPILER "${NFSU_LINUX_LLVM}/bin/clang++")
set(CMAKE_C_COMPILER_TARGET arm-linux-gnueabihf)
set(CMAKE_CXX_COMPILER_TARGET arm-linux-gnueabihf)
set(CMAKE_AR "${NFSU_LINUX_LLVM}/bin/llvm-ar" CACHE FILEPATH "")
set(CMAKE_RANLIB "${NFSU_LINUX_LLVM}/bin/llvm-ranlib" CACHE FILEPATH "")
set(CMAKE_EXE_LINKER_FLAGS_INIT "-fuse-ld=lld")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "-fuse-ld=lld")

set(CMAKE_FIND_ROOT_PATH /opt/r36s /usr/arm-linux-gnueabihf /usr/lib/arm-linux-gnueabihf)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
set(CMAKE_PREFIX_PATH /opt/r36s)

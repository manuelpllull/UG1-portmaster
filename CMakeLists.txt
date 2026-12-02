# NFSUG1 for PortMaster: Need for Speed Underground (a static recompilation of the PC game) on Linux handhelds, with
# SDL 2 and OpenGL ES. The build itself is in cmake/linux.cmake.
#
#   armhf (the handhelds), in the image of portmaster/Dockerfile.armhf:
#   cmake -S . -B build-armhf -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/armhf-linux.cmake
#
# 3.13 is the CMake of the PortMaster build image (Debian 10).
cmake_minimum_required(VERSION 3.13...3.16)

option(NFSU_RUNTIME_CHECK "Only compile the runtime sources that build without the generated code" OFF)
# NFSU_EMBED_EXE embeds the executable the code was generated from (src/nfsu/embedded.h): the game then also runs
# from a copy-protected 1.4 executable, whose own code and data cannot be read. Such a binary contains the game's
# executable, so it is for the player's own use and not for distribution.
option(NFSU_EMBED_EXE "Embed the game executable (runs from a copy-protected 1.4 executable)" ON)

project(nfsu C CXX)
include(cmake/linux.cmake)

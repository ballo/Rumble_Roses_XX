# Rumble_Roses_XX - ReXGlue Recompiled Project
#
# The SDK package provides rexglue_project and the rexglue_setup_* functions.

cmake_minimum_required(VERSION 3.25)
project(Rumble_Roses_XX LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if (REXSDK_DIR)
  add_subdirectory("${REXSDK_DIR}" rexglue-sdk)
else ()
  find_package(rexglue 0.13.1 REQUIRED CONFIG)
endif ()
rexglue_project(Rumble_Roses_XX OUTPUT_DIR generated/default)

# Host sources. src/main.cpp stays on the executable.
set(RUMBLEROSESXX_HOST_SOURCES src/Rumble_Roses_XX_hooks.cpp)

# OBJECT and never STATIC, an archive drops the REX_EXPORT symbols.
add_library(Rumble_Roses_XX_common OBJECT ${RUMBLEROSESXX_HOST_SOURCES})
rexglue_setup_host_library(Rumble_Roses_XX_common)

if (WIN32)
  add_executable(Rumble_Roses_XX WIN32 src/main.cpp)
else ()
  add_executable(Rumble_Roses_XX src/main.cpp)
endif ()

rexglue_setup_target(Rumble_Roses_XX)
target_link_libraries(Rumble_Roses_XX PRIVATE Rumble_Roses_XX_common)

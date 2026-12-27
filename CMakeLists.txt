# clangd-ready: one merged clangd compilation database for a workspace of CMake projects.
# Standalone: cmake -S src_ClangdReady -B build && cmake --build build
cmake_minimum_required(VERSION 3.22)
project(clangd_ready VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
find_package(Threads REQUIRED)

# src_ArchiveEngine (submodule): only its util module, for arc::sha256 (SHA-NI / ARMv8 crypto at run time).
set(ARC_BUILD_ARCHIVE OFF)
set(ARC_BUILD_FS OFF)
set(ARC_BUILD_NET OFF)
set(ARC_BUILD_TAG OFF)
add_subdirectory(src_ArchiveEngine)

# Essential engine: no main(), no CLI parsing details a host cannot reuse.
add_library(clangd_ready_core STATIC
  src/json.cc src/util.cc src/ui.cc src/discovery.cc src/coverage.cc src/merge.cc
  src/state.cc src/cmake.cc src/android.cc src/clangd.cc src/cli.cc)
target_include_directories(clangd_ready_core PUBLIC include)
target_link_libraries(clangd_ready_core PUBLIC Threads::Threads arc_util)
if(MSVC)
  target_compile_options(clangd_ready_core PRIVATE /W4)
else()
  target_compile_options(clangd_ready_core PRIVATE -Wall -Wextra -Wpedantic)
endif()

add_executable(clangd-ready src/main.cc)
target_link_libraries(clangd-ready PRIVATE clangd_ready_core)

include(GNUInstallDirs)
install(TARGETS clangd-ready RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

cmake_minimum_required(VERSION 3.30)

project(project LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED OFF)
set(CMAKE_CXX_EXTENSIONS OFF)

include(FetchContent)

set(BOOST_INCLUDE_LIBRARIES charconv json multiprecision nowide uuid)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

FetchContent_Declare(
    Boost
    URL https://github.com/boostorg/boost/releases/download/boost-1.92.0/boost-1.92.0-cmake.tar.xz
    DOWNLOAD_EXTRACT_TIMESTAMP ON
    EXCLUDE_FROM_ALL
)

FetchContent_MakeAvailable(Boost)
find_package(Threads REQUIRED)

# Keep the CLI, language server and archives in the top-level build directory.
if(NOT DEFINED CMAKE_RUNTIME_OUTPUT_DIRECTORY)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
endif()
if(NOT DEFINED CMAKE_ARCHIVE_OUTPUT_DIRECTORY)
    set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
endif()

add_subdirectory(src/mamba)
add_subdirectory(src/lsp)
add_subdirectory(src/runtime)

if(TARGET mamba_runtime)
    # Generated programs link the runtime separately from the compiler.
    add_dependencies(project mamba_runtime mamba_runtime_freestanding)
endif()

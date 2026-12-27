cmake_minimum_required(VERSION 3.30)

project(project LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED OFF)
set(CMAKE_CXX_EXTENSIONS OFF)

include(FetchContent)

set(BOOST_PROCESS_USE_STD_FS ON)
set(BOOST_INCLUDE_LIBRARIES beast dll charconv crc hash2 json multiprecision nowide process uuid)
if(EMSCRIPTEN)
    # Mamba encodes type identities in a 64-bit word. Keep that layout in
    # clang, then lower the compiler's linear memory to wasm32 at link time.
    add_compile_options(-sMEMORY64=2 -fwasm-exceptions)
    add_link_options(-sMEMORY64=2 -fwasm-exceptions)
    set(BOOST_INCLUDE_LIBRARIES charconv json multiprecision nowide uuid)
    set(BOOST_UUID_LINK_LIBATOMIC OFF)
endif()
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

FetchContent_Declare(
    Boost
    URL https://github.com/boostorg/boost/releases/download/boost-1.92.0/boost-1.92.0-cmake.tar.xz
    DOWNLOAD_EXTRACT_TIMESTAMP ON
    EXCLUDE_FROM_ALL
)

FetchContent_MakeAvailable(Boost)
if(EMSCRIPTEN)
    # Boost.Container otherwise selects its Win32 mutex implementation.
    target_compile_definitions(boost_container PRIVATE BOOST_HAS_THREADS BOOST_HAS_PTHREADS)
endif()
if(WIN32)
    # CMake already links the built target. Boost's auto-link names a different archive.
    target_compile_definitions(boost_process INTERFACE BOOST_PROCESS_NO_LIB)
endif()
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
if(EMSCRIPTEN)
    target_link_libraries(mamba_web PRIVATE lsp_analysis)
    return()
endif()
add_subdirectory(src/toolchain)
add_subdirectory(src/helicopter)
add_subdirectory(src/lakers)

# Keep the compiler's build-tree name for existing development workflows.
add_custom_target(kdj)
add_dependencies(kdj project lsp lakers heli jvav)
install(PROGRAMS "$<TARGET_FILE:project>" DESTINATION bin
        RENAME "mamba${CMAKE_EXECUTABLE_SUFFIX}" COMPONENT KDJ)
install(TARGETS lsp lakers heli jvav RUNTIME DESTINATION bin COMPONENT KDJ)
if(WIN32)
    install(PROGRAMS src/toolchain/kdj.cmd DESTINATION bin COMPONENT KDJ)
    install(FILES docs/website/install.ps1 DESTINATION libexec COMPONENT KDJ)
elseif(UNIX)
    install(PROGRAMS docs/website/install.sh DESTINATION bin RENAME kdj COMPONENT KDJ)
endif()
install(DIRECTORY src/stdlib DESTINATION . COMPONENT KDJ)
install(FILES LICENSE DESTINATION . COMPONENT KDJ)

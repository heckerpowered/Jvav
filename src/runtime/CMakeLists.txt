cmake_minimum_required(VERSION 3.30)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    # A bare-metal toolchain can build an archive before a board supplies startup.
    if(NOT DEFINED CMAKE_TRY_COMPILE_TARGET_TYPE)
        set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
    endif()
    project(mamba_runtime LANGUAGES C)
endif()

set(MAMBA_FREESTANDING_HEAP_BYTES 1048576 CACHE STRING "Static object storage in bytes, zero to disable or a multiple of 4096")

function(add_jvav_runtime target)
    add_library(${target} STATIC src/allocator.c src/memory.c src/object.c src/vector.c src/string.c src/stream.c ${ARGN})
    set_source_files_properties(src/allocator.c PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)
    target_include_directories(${target} PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_compile_features(${target} PRIVATE c_std_11)
    # Keep the runtime's own byte operations independent of hosted C builtins.
    if(MSVC AND CMAKE_C_COMPILER_ID STREQUAL "Clang")
        target_compile_options(${target} PRIVATE /clang:-ffreestanding)
    elseif(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(${target} PRIVATE -ffreestanding)
    endif()
endfunction()

add_jvav_runtime(mamba_runtime_freestanding src/freestanding.c src/bytes.c)
target_compile_definitions(mamba_runtime_freestanding PRIVATE
    JVAV_FREESTANDING=1 JVAV_HEAP_BYTES=${MAMBA_FREESTANDING_HEAP_BYTES})
# The static arena is reused for different object types over its lifetime.
if(MSVC AND CMAKE_C_COMPILER_ID STREQUAL "Clang")
    target_compile_options(mamba_runtime_freestanding PRIVATE /clang:-fno-strict-aliasing)
elseif(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(mamba_runtime_freestanding PRIVATE -fno-strict-aliasing)
endif()

# Both native backends use the same host services. The standalone project
# deliberately needs only a freestanding C toolchain.
if(NOT CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR AND (UNIX OR WIN32))
    add_jvav_runtime(mamba_runtime src/system.c src/standard_streams.c src/file.c src/tcp.c)
    if(WIN32)
        target_link_libraries(mamba_runtime PUBLIC ws2_32)
    endif()
endif()

FetchContent_Declare(fast_io
    URL https://github.com/cppfastio/fast_io/archive/4775a7dc41be07046e773eb042389096ce6664d2.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP ON
    SOURCE_SUBDIR include
)
FetchContent_MakeAvailable(fast_io)
add_library(mamba_fast_io INTERFACE)
target_include_directories(mamba_fast_io SYSTEM INTERFACE "${fast_io_SOURCE_DIR}/include")

find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(language_dir "${CMAKE_CURRENT_BINARY_DIR}/languages")
set(language_compiler "${CMAKE_CURRENT_SOURCE_DIR}/tools/compile_languages.py")
set(catalogs "${CMAKE_CURRENT_SOURCE_DIR}/locales/en.json" "${CMAKE_CURRENT_SOURCE_DIR}/locales/zh-CN.json")
set(language_resources
    "${language_dir}/messages.h" "${language_dir}/builtin_packs.inc"
    "${language_dir}/en.mlang" "${language_dir}/zh-CN.mlang"
)
add_custom_command(OUTPUT ${language_resources}
    COMMAND Python3::Interpreter "${language_compiler}" --output "${language_dir}" --embed ${catalogs}
    DEPENDS "${language_compiler}" ${catalogs}
    VERBATIM
)
add_custom_target(mamba_languages DEPENDS ${language_resources})
add_library(mamba_messages INTERFACE)
add_dependencies(mamba_messages mamba_languages)
target_include_directories(mamba_messages INTERFACE "${language_dir}")

file(GLOB_RECURSE SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/code_analysis/*.cpp"
)

file(GLOB_RECURSE HEADERS CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/include/*.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/include/*.hpp"
)

add_library(mamba STATIC ${SOURCES} ${HEADERS} src/language_pack.cpp)
set(instruction_tables "${CMAKE_CURRENT_SOURCE_DIR}/../stdlib/intrinsic/reference_only.tsv")
foreach(target IN ITEMS aarch64 x86_64 jvm msil)
    list(APPEND instruction_tables "${CMAKE_CURRENT_SOURCE_DIR}/../stdlib/intrinsic/${target}/instructions.tsv")
endforeach()
foreach(target IN ITEMS aarch64 x86_64)
    list(APPEND instruction_tables "${CMAKE_CURRENT_SOURCE_DIR}/../stdlib/intrinsic/${target}/registers.tsv")
endforeach()
set(opcode_index "${CMAKE_CURRENT_BINARY_DIR}/opcodes.inc")
set(opcode_compiler "${CMAKE_CURRENT_SOURCE_DIR}/tools/compile_opcodes.py")
add_custom_command(OUTPUT "${opcode_index}"
    COMMAND Python3::Interpreter "${opcode_compiler}" "${opcode_index}" ${instruction_tables}
    DEPENDS "${opcode_compiler}" ${instruction_tables}
    VERBATIM
)
target_sources(mamba PRIVATE "${opcode_index}")
target_include_directories(mamba PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(mamba PRIVATE Threads::Threads mamba_messages mamba_fast_io Boost::charconv Boost::multiprecision Boost::nowide)

# Embed ordinary sources so the driver and editor share a relocatable library.
# The AArch64 sources are bundled. Custom machines can supply their own sources.
# The host supplies the default stream implementation. An explicit output
# target selects its own sources. Boards can instead supply the provider ABI.
option(MAMBA_USE_STREAM_PROVIDER "Use the external stream provider instead of native system calls" OFF)
if(NOT MAMBA_USE_STREAM_PROVIDER AND WIN32)
    set(stream_target windows)
elseif(NOT MAMBA_USE_STREAM_PROVIDER AND CMAKE_SYSTEM_NAME MATCHES "^(Linux|Darwin)$"
   AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|x86_64|amd64|AMD64)$" AND CMAKE_SIZEOF_VOID_P EQUAL 8)
    string(TOLOWER "${CMAKE_SYSTEM_NAME}" stream_kernel)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
        set(stream_cpu arm64)
    else()
        set(stream_cpu x86_64)
    endif()
    set(stream_target ${stream_kernel}_${stream_cpu})
else()
    set(stream_target provider)
endif()
target_compile_definitions(mamba PRIVATE MAMBA_STREAM_TARGET=${stream_target})

set(library_entries "")
foreach(module IN ITEMS
    algorithm/algorithm ascii/ascii atomic/atomic bit/bit build/project
    crypto/primitives crypto/field25519 crypto/field25519.extension crypto/x25519
    collections/vector format/integer format/print intrinsic/intrinsic
    intrinsic/architecture intrinsic/aarch64/aarch64 intrinsic/aarch64/abi
    intrinsic/aarch64/atomic intrinsic/aarch64/cpu_feature intrinsic/aarch64/floating
    intrinsic/aarch64/integer intrinsic/aarch64/memory intrinsic/aarch64/system intrinsic/aarch64/vector
    intrinsic/aarch64/branch
    intrinsic/x86_64/cpu_feature intrinsic/jvm/instructions intrinsic/msil/instructions
    math/integer memory/bytes memory/span memory/resource memory/allocator meta/meta net/tcp net/device numeric/conversion random/random
    runtime/fastfail io/io io/transfer io/scan io/buffer io/file io/file_device
    io/print_buffer io/buffer.extension io/file.extension io/tcp.extension string/view utility/utility
    io/device io/hosted io/posix io/windows io/provider system/streams system/provider
    system/posix/syscall system/posix/darwin_arm64 system/posix/darwin_x86_64 system/posix/linux_arm64 system/posix/linux_x86_64
)
    set(source "${CMAKE_CURRENT_SOURCE_DIR}/../stdlib/${module}.jvav")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${source}")
    file(READ "${source}" contents)
    string(APPEND library_entries "{ \"stdlib/${module}.jvav\", R\"jvav(${contents})jvav\" },\n")
endforeach()
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/stdlib.inc" CONTENT "@library_entries@" @ONLY)
target_include_directories(mamba PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")

add_library(mamba_managed STATIC
    src/code_generation/managed/instructions.cpp
    src/code_generation/managed/jvm_instructions.cpp
    src/code_generation/managed/cil_instructions.cpp
    src/code_generation/managed/lowering.cpp
    src/code_generation/managed/jvm.cpp
    src/code_generation/managed/cil.cpp
    src/code_generation/managed/assembly.cpp
)
target_link_libraries(mamba_managed PUBLIC mamba PRIVATE mamba_messages Boost::charconv Boost::nowide Boost::uuid)

add_library(mamba_machine STATIC
    src/code_generation/machine/lowering.cpp
    src/code_generation/machine/selection.cpp
    src/code_generation/machine/allocation.cpp
    src/code_generation/machine/encoder.cpp
    src/code_generation/machine/instructions.cpp
    src/code_generation/machine/stack.cpp
    src/code_generation/machine/object.cpp
    src/code_generation/machine/calls.cpp
    src/code_generation/machine/data.cpp
    src/code_generation/machine/liveness.cpp
)
target_link_libraries(mamba_machine PUBLIC mamba PRIVATE mamba_messages)

add_executable(project src/main.cpp src/project.cpp src/diagnostic_printer.cpp)
target_link_libraries(project PRIVATE mamba mamba_machine mamba_managed mamba_messages mamba_fast_io Boost::nowide)

option(MAMBA_ENABLE_LLVM "Build the native LLVM backend when LLVM is available" ON)
option(MAMBA_LINK_LLVM_STATIC "Link LLVM components instead of the shared LLVM library" OFF)
if(MAMBA_ENABLE_LLVM)
    find_program(LLVM_CONFIG_EXECUTABLE llvm-config)
    if(LLVM_CONFIG_EXECUTABLE)
        execute_process(COMMAND "${LLVM_CONFIG_EXECUTABLE}" --cmakedir
            OUTPUT_VARIABLE LLVM_CONFIG_HINT OUTPUT_STRIP_TRAILING_WHITESPACE)
    endif()
    find_package(LLVM CONFIG QUIET HINTS "${LLVM_CONFIG_HINT}")
    if(LLVM_FOUND)
        add_library(mamba_llvm STATIC
            src/code_generation/llvm/assembly.cpp
            src/code_generation/llvm/backend.cpp
            src/code_generation/llvm/lock_retention.cpp
            src/code_generation/llvm/constant_time.cpp
            src/code_generation/llvm/module.cpp
            src/code_generation/llvm/function.cpp
            src/code_generation/llvm/expressions.cpp
            src/code_generation/llvm/vector.cpp
            src/code_generation/llvm/text.cpp
            src/code_generation/llvm/x86.cpp
        )
        target_include_directories(mamba_llvm SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS})
        if(NOT LLVM_ENABLE_RTTI)
            # The instruction check derives from LLVM's legacy pass classes.
            if(MSVC)
                set_source_files_properties(src/code_generation/llvm/constant_time.cpp PROPERTIES COMPILE_OPTIONS /GR-)
            else()
                set_source_files_properties(src/code_generation/llvm/constant_time.cpp PROPERTIES COMPILE_OPTIONS -fno-rtti)
            endif()
        endif()
        target_link_libraries(mamba_llvm PUBLIC mamba PRIVATE mamba_messages)
        set(native_components native)
        foreach(backend IN ITEMS AArch64 X86)
            if(backend IN_LIST LLVM_TARGETS_TO_BUILD)
                string(TOUPPER "${backend}" arch)
                target_compile_definitions(mamba_llvm PRIVATE MAMBA_LLVM_${arch}=1)
                list(APPEND native_components "${backend}")
            endif()
        endforeach()
        if(TARGET LLVM AND NOT MAMBA_LINK_LLVM_STATIC)
            target_link_libraries(mamba_llvm PRIVATE LLVM)
        else()
            llvm_map_components_to_libnames(LLVM_LIBRARIES core support ${native_components} codegen passes transformutils linker bitreader bitwriter MC MCParser Object)
            target_link_libraries(mamba_llvm PRIVATE ${LLVM_LIBRARIES})
        endif()
        target_link_libraries(project PRIVATE mamba_llvm)
        target_compile_definitions(project PRIVATE MAMBA_HAS_LLVM=1)
    else()
        message(STATUS "LLVM not found. Set LLVM_DIR to enable -c and --emit-llvm. The machine backend remains available.")
    endif()
endif()

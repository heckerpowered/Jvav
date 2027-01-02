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

# Share the catalog loader without pulling the compiler into the project tools.
add_library(mamba_localization OBJECT src/language_pack.cpp)
target_include_directories(mamba_localization PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(mamba_localization PUBLIC mamba_messages PRIVATE mamba_fast_io)

file(GLOB_RECURSE SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/code_analysis/*.cpp"
)

file(GLOB_RECURSE HEADERS CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/include/*.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/include/*.hpp"
)

add_library(mamba_core STATIC ${SOURCES} ${HEADERS})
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
target_sources(mamba_core PRIVATE "${opcode_index}")
target_include_directories(mamba_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(mamba_core PRIVATE Threads::Threads mamba_localization mamba_fast_io Boost::charconv Boost::multiprecision Boost::nowide)

# Embed ordinary sources so the driver and editor share a relocatable library.
# The AArch64 sources are bundled. Custom machines can supply their own sources.
# The host supplies the default stream implementation. An explicit output
# target selects its own sources. Boards can instead supply the provider ABI.
option(MAMBA_USE_STREAM_PROVIDER "Use the external stream provider instead of native system calls" OFF)
if(NOT MAMBA_USE_STREAM_PROVIDER AND WIN32)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
        set(stream_target windows_arm64)
    else()
        set(stream_target windows)
    endif()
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
target_compile_definitions(mamba_core PRIVATE MAMBA_STREAM_TARGET=${stream_target})

function(jvav_embedded_source source contents output)
    # Store a whole-file condition once alongside the active source. Mamba
    # evaluates the expression before scanning imports. Padding matches the
    # normal conditional pass, including offsets in editor and debug records.
    set(condition "")
    if(contents MATCHES "^#if ([^\r\n]+)\n")
        set(condition "${CMAKE_MATCH_1}")
        if(NOT contents MATCHES "\n#endif\n$")
            message(FATAL_ERROR "Missing closing #endif for the file condition in ${source}")
        endif()
        # Leave compound alternatives to Mamba. The browser doesn't need
        # the large header catalog for individual native platforms.
        if(EMSCRIPTEN AND (condition MATCHES "^target[.](windows|darwin|linux|android|ios|uefi|desktop|mobile|hosted|posix|freestanding|provider)$" OR condition STREQUAL "!target.wasm"))
            set(${output} "" PARENT_SCOPE)
            return()
        endif()
        string(LENGTH "#if ${condition}" width)
        string(REPEAT " " ${width} padding)
        string(REGEX REPLACE "^#if [^\n]+" "${padding}" contents "${contents}")
        string(REGEX REPLACE "\n#endif\n$" "\n      \n" contents "${contents}")
    endif()
    set(${output} "{ \"${source}\", R\"jvav(${contents})jvav\"sv, R\"jvav(${condition})jvav\"sv },\n" PARENT_SCOPE)
endfunction()

include(../stdlib/detail/modules.cmake)
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/stdlib.inc" CONTENT "@library_entries@" @ONLY)

set_property(SOURCE src/code_analysis/standard_library.cpp APPEND PROPERTY OBJECT_DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/stdlib.inc")
target_include_directories(mamba_core PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")

# The managed and native backends share the frame ABI.
block()
    include(cmake/native_runtime.cmake)
endblock()

add_library(mamba_managed STATIC
    src/code_generation/managed/instructions.cpp
    src/code_generation/managed/jvm_instructions.cpp
    src/code_generation/managed/cil_instructions.cpp
    src/code_generation/managed/lowering.cpp
    src/code_generation/managed/wasm.cpp
    src/code_generation/managed/jvm.cpp
    src/code_generation/managed/cil.cpp
    src/code_generation/managed/assembly.cpp
)
target_include_directories(mamba_managed PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(mamba_managed PUBLIC mamba_core PRIVATE mamba_messages Boost::charconv Boost::nowide Boost::uuid)

if(EMSCRIPTEN)
    # The parser transfers control between coroutines for every grammar
    # rule. Without tail calls even a flat source file grows the VM stack.
    set_property(SOURCE src/code_analysis/parser/parser.cpp APPEND PROPERTY COMPILE_OPTIONS -mtail-call)
    add_executable(mamba_web web/compiler.cpp web/language.cpp)
    target_link_libraries(mamba_web PRIVATE mamba_managed mamba_messages)
    set(playground "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/playground")
    configure_file("${Boost_SOURCE_DIR}/LICENSE_1_0.txt" "${playground}/licenses/boost.txt" COPYONLY)
    configure_file("${fast_io_SOURCE_DIR}/license.txt" "${playground}/licenses/fast_io.txt" COPYONLY)
    configure_file("${EMSCRIPTEN_ROOT_PATH}/LICENSE" "${playground}/licenses/emscripten.txt" COPYONLY)
    set_target_properties(mamba_web PROPERTIES OUTPUT_NAME mamba SUFFIX .mjs RUNTIME_OUTPUT_DIRECTORY "${playground}")
    target_link_options(mamba_web PRIVATE
        --no-entry -mtail-call -sMODULARIZE=1 -sEXPORT_ES6=1 -sEXPORT_NAME=createMamba
        -sENVIRONMENT=web,worker,node -sEXPORTED_RUNTIME_METHODS=HEAPU8
        -sALLOW_MEMORY_GROWTH=1 -sMAXIMUM_MEMORY=268435456 -sSTACK_SIZE=8388608)
    # Emscripten writes a separate binary alongside the ES module. Track it
    # so a missing binary causes the build system to relink the compiler.
    add_custom_command(TARGET mamba_web POST_BUILD
        BYPRODUCTS "${playground}/mamba.wasm"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${PROJECT_SOURCE_DIR}/LICENSE" "${playground}/LICENSE.txt"
        VERBATIM)
    find_program(PLAYGROUND_NODE NAMES node nodejs REQUIRED NO_CMAKE_FIND_ROOT_PATH)
    set(editor_assets "${playground}/monaco.mjs" "${playground}/monaco.css" "${playground}/editor.worker.mjs")
    foreach(notice IN ITEMS monaco monaco-notices jetbrains-mono diff dompurify marked)
        list(APPEND editor_assets "${playground}/licenses/${notice}.txt")
    endforeach()
    add_custom_command(OUTPUT ${editor_assets}
        COMMAND "${PLAYGROUND_NODE}" "${CMAKE_CURRENT_SOURCE_DIR}/web/bundle.mjs" "${playground}"
        DEPENDS web/bundle.mjs web/monaco.mjs web/package.json web/package-lock.json
            "${PROJECT_SOURCE_DIR}/src/vscode/language-configuration.json"
            "${PROJECT_SOURCE_DIR}/src/vscode/syntaxes/jvav.tmLanguage.json"
        COMMENT "Bundling Monaco, JetBrains Mono and the Jvav language configuration"
        VERBATIM)
    add_custom_target(playground_editor DEPENDS ${editor_assets})
    add_dependencies(mamba_web playground_editor)
    foreach(asset IN ITEMS index.html style.css editor.mjs compiler.mjs worker.mjs language-worker.mjs runtime.mjs)
        configure_file("web/${asset}" "${playground}/${asset}" COPYONLY)
    endforeach()
    configure_file("${PROJECT_SOURCE_DIR}/examples/webassembly/src/mandelbrot.jvav" "${playground}/mandelbrot.jvav" COPYONLY)
    configure_file(web/server.mjs "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/server.mjs" COPYONLY)
    install(DIRECTORY "${playground}/" DESTINATION playground COMPONENT Playground)
    install(FILES web/server.mjs "${PROJECT_SOURCE_DIR}/LICENSE" DESTINATION . COMPONENT Playground)
    return()
endif()

# The seed must provide the same word ABI before any Jvav compiler exists.
set(word_runtime "${CMAKE_CURRENT_SOURCE_DIR}/../mamba-jvav/src/code_generation/machine/runtime.jvav")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${word_runtime}")
file(STRINGS "${word_runtime}" runtime_lines REGEX "^[ ]+out[.]println")
set(runtime_source "")
foreach(line IN LISTS runtime_lines)
    if(NOT line MATCHES "^ +out[.]println[(]\"([^\"\\]+)\"[)]$")
        message(FATAL_ERROR "Expected a literal instruction in ${word_runtime}: ${line}")
    endif()
    string(APPEND runtime_source "${CMAKE_MATCH_1}\n")
endforeach()
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/word_runtime.inc" CONTENT "R\"asm(@runtime_source@)asm\"" @ONLY)

configure_file(../stdlib/detail/hosted.h hosted.h COPYONLY)
add_library(mamba_machine STATIC
    src/code_generation/machine/lowering.cpp
    src/code_generation/machine/bootstrap.cpp
    src/code_generation/hosted.cpp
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
target_include_directories(mamba_machine PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(mamba_machine PUBLIC mamba_core PRIVATE mamba_messages)

add_executable(mamba src/main.cpp src/codeql.cpp src/test_discovery.cpp src/project.cpp src/diagnostic_printer.cpp src/progress.cpp)
target_include_directories(mamba PRIVATE "${CMAKE_CURRENT_BINARY_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/../toolchain/include")
add_library(mamba_headers STATIC
    src/c_headers.cpp
    src/clang_tools.cpp
    src/cpp_headers.cpp
    src/objc_headers.cpp
    src/cpp_declarations.cpp
    src/cpp_expressions.cpp
    src/cpp_adapter.cpp
)
target_include_directories(mamba_headers PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src" PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(mamba_headers PUBLIC mamba_core PRIVATE mamba_messages Boost::process Boost::json Threads::Threads)
target_link_libraries(mamba PRIVATE mamba_headers mamba_core mamba_machine mamba_managed mamba_messages mamba_fast_io Boost::nowide Boost::json)

option(MAMBA_ENABLE_LLVM "Build the native LLVM backend when LLVM is available" ON)
option(MAMBA_ENABLE_CLANG "Enable mixed Jvav/C++ compilation with matching Clang libraries" ON)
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
            src/code_generation/llvm/async.cpp
            src/code_generation/llvm/assembly.cpp
            src/code_generation/llvm/backend.cpp
            src/code_generation/llvm/crash_dump.cpp
            src/code_generation/llvm/fault_access.cpp
            src/code_generation/llvm/destination.cpp
            src/code_generation/llvm/debug_info.cpp
            src/code_generation/llvm/dynamic_imports.cpp
            src/code_generation/llvm/executable.cpp
            src/code_generation/llvm/local_coroutines.cpp
            src/code_generation/llvm/lock_retention.cpp
            src/code_generation/llvm/record_abi.cpp
            src/code_generation/llvm/exception_abi.cpp
            src/code_generation/llvm/reference_elision.cpp
            src/code_generation/llvm/container_borrows.cpp
            src/code_generation/llvm/class_arrays.cpp
            src/code_generation/llvm/class_placement.cpp
            src/code_generation/llvm/escape.cpp
            src/code_generation/llvm/spirv.cpp
            src/code_generation/llvm/parallel.cpp
            src/code_generation/llvm/posix_executable.cpp
            src/code_generation/llvm/loop_specialization.cpp
            src/code_generation/llvm/checked_fills.cpp
            src/code_generation/llvm/array_layout.cpp
            src/code_generation/llvm/array_layout_cost.cpp
            src/code_generation/llvm/constant_time.cpp
            src/code_generation/llvm/carry_loops.cpp
            src/code_generation/llvm/library_kernels.cpp
            src/code_generation/llvm/module.cpp
            src/code_generation/llvm/function.cpp
            src/code_generation/llvm/expressions.cpp
            src/code_generation/llvm/lifetime.cpp
            src/code_generation/llvm/polymorphism.cpp
            src/code_generation/llvm/type_identity.cpp
            src/code_generation/llvm/conversions.cpp
            src/code_generation/llvm/text.cpp
            src/code_generation/llvm/windows_executable.cpp
            src/code_generation/llvm/x86.cpp
        )
        set(windows_index "${CMAKE_CURRENT_BINARY_DIR}/windows_imports.inc")
        set(windows_compiler "${CMAKE_CURRENT_SOURCE_DIR}/tools/compile_windows_imports.py")
        add_custom_command(OUTPUT "${windows_index}"
            COMMAND Python3::Interpreter "${windows_compiler}" "${windows_index}" "${windows_root}"
            DEPENDS "${windows_compiler}" "${CMAKE_CURRENT_BINARY_DIR}/stdlib.inc" ${windows_sources}
            VERBATIM
        )
        set(system_index "${CMAKE_CURRENT_BINARY_DIR}/system_imports.inc")
        set(system_compiler "${CMAKE_CURRENT_SOURCE_DIR}/tools/compile_system_imports.py")
        add_custom_command(OUTPUT "${system_index}"
            COMMAND Python3::Interpreter "${system_compiler}" "${system_index}" "${system_root}"
            DEPENDS "${system_compiler}" "${CMAKE_CURRENT_BINARY_DIR}/stdlib.inc" ${system_sources} "${system_root}/darwin/frameworks.tsv" "${system_root}/exports.tsv"
            VERBATIM)
        set(kernel_dir "${CMAKE_CURRENT_BINARY_DIR}/kernels")
        set(kernel_source "${CMAKE_CURRENT_SOURCE_DIR}/../stdlib/detail/kernels")
        add_subdirectory("${kernel_source}" "${kernel_dir}")
        configure_file("${kernel_source}/profiles.h" kernel_profiles.h COPYONLY)
        set(kernel_index "${CMAKE_CURRENT_BINARY_DIR}/kernels.inc")
        add_custom_command(OUTPUT "${kernel_index}"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${kernel_dir}"
            COMMAND jvav_kernel_catalog "${kernel_dir}" "${kernel_source}/instructions.ll"
            COMMAND Python3::Interpreter "${kernel_source}/embed.py" "${kernel_dir}" "${kernel_index}"
            DEPENDS jvav_kernel_catalog "${kernel_source}/embed.py" "${kernel_source}/instructions.ll"
            VERBATIM)
        target_sources(mamba_llvm PRIVATE "${windows_index}" "${system_index}" "${kernel_index}")
        set_property(SOURCE src/code_generation/llvm/library_kernels.cpp APPEND PROPERTY OBJECT_DEPENDS "${kernel_index}")
        set_property(SOURCE src/code_generation/llvm/posix_executable.cpp APPEND PROPERTY OBJECT_DEPENDS "${system_index}")
        set_property(SOURCE src/code_generation/llvm/backend.cpp APPEND PROPERTY OBJECT_DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/native.inc" "${CMAKE_CURRENT_BINARY_DIR}/native_exports.inc")
        target_include_directories(mamba_llvm PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
        target_include_directories(mamba_llvm SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS})
        include(cmake/lld.cmake)
        if(NOT LLVM_ENABLE_RTTI)
            # The machine passes derive from LLVM's legacy pass classes.
            if(MSVC)
                set_source_files_properties(src/code_generation/llvm/constant_time.cpp src/code_generation/llvm/carry_loops.cpp PROPERTIES COMPILE_OPTIONS /GR-)
            else()
                set_source_files_properties(src/code_generation/llvm/constant_time.cpp src/code_generation/llvm/carry_loops.cpp PROPERTIES COMPILE_OPTIONS -fno-rtti)
            endif()
        endif()
        target_link_libraries(mamba_llvm PUBLIC mamba_core PRIVATE mamba_messages)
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
            if(LLVM_VERSION_MAJOR GREATER_EQUAL 23)
                list(APPEND native_components lto)
            endif()
            llvm_map_components_to_libnames(LLVM_LIBRARIES core support ${native_components} codegen passes transformutils linker bitreader bitwriter MC MCParser Object InterfaceStub)
            target_link_libraries(mamba_llvm PRIVATE ${LLVM_LIBRARIES})
            if(APPLE AND MAMBA_LINK_LLVM_STATIC)
                # Homebrew's static LLVM still references shared zstd and Z3.
                # Resolve zstd locally and drop unused dylibs from the shipped CLI.
                if(TARGET zstd::libzstd_static)
                    target_link_libraries(mamba PRIVATE zstd::libzstd_static)
                endif()
                target_link_options(mamba PRIVATE "LINKER:-dead_strip,-dead_strip_dylibs")
            endif()
        endif()
        target_link_libraries(mamba PRIVATE mamba_llvm jvav_toolchain Boost::hash2 Boost::process Threads::Threads)
        target_sources(mamba PRIVATE src/crash_debugger.cpp src/cpp.cpp src/build_script.cpp src/build_cache.cpp)
        target_include_directories(mamba SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS})
        target_compile_definitions(mamba PRIVATE MAMBA_HAS_LLVM=1)
        if(APPLE)
            set(mamba_sdk "${CMAKE_OSX_SYSROOT}")
            if(NOT IS_DIRECTORY "${mamba_sdk}")
                execute_process(COMMAND xcrun --sdk macosx --show-sdk-path
                    OUTPUT_VARIABLE mamba_sdk OUTPUT_STRIP_TRAILING_WHITESPACE)
            endif()
            if(IS_DIRECTORY "${mamba_sdk}")
                target_compile_definitions(mamba PRIVATE MAMBA_MACOS_SDK="${mamba_sdk}")
                target_compile_definitions(mamba_llvm PRIVATE MAMBA_MACOS_SDK="${mamba_sdk}")
            endif()
        endif()
        if(MAMBA_ENABLE_CLANG)
            # Clang's C++ API must come from the same installation as LLVM.
            find_package(Clang CONFIG QUIET PATHS "${LLVM_DIR}/../clang" "${LLVM_INSTALL_PREFIX}/lib/cmake/clang" NO_DEFAULT_PATH)
            if(TARGET clangTooling)
                include(cmake/gnu_cpp.cmake)
                target_sources(mamba PRIVATE src/cpp_bindings.cpp src/clang_declarations.cpp)
                target_include_directories(mamba SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS} ${CLANG_INCLUDE_DIRS})
                target_compile_definitions(mamba PRIVATE MAMBA_HAS_CLANG=1
                    MAMBA_CLANG_VERSION="${LLVM_VERSION_MAJOR}"
                    MAMBA_CLANGXX="${LLVM_TOOLS_BINARY_DIR}/clang++${CMAKE_EXECUTABLE_SUFFIX}")
                if(NOT LLVM_ENABLE_RTTI)
                    if(MSVC)
                        set_source_files_properties(src/clang_declarations.cpp PROPERTIES COMPILE_OPTIONS /GR-)
                    else()
                        set_source_files_properties(src/clang_declarations.cpp PROPERTIES COMPILE_OPTIONS -fno-rtti)
                    endif()
                endif()
                if(TARGET clang-cpp AND TARGET LLVM AND NOT MAMBA_LINK_LLVM_STATIC)
                    target_link_libraries(mamba PRIVATE clang-cpp LLVM)
                else()
                    # Some distributions point even the static Clang archives
                    # at libLLVM.so. Never load two LLVMs in the same process.
                    if(TARGET LLVM AND MAMBA_LINK_LLVM_STATIC)
                        set(clang_llvm_components LLVMSupport LLVMOption LLVMProfileData LLVMCore)
                        foreach(component IN ITEMS LLVMFrontendDriver LLVMFrontendOpenMP LLVMFrontendOffloading
                                LLVMFrontendOpenACC LLVMFrontendHLSL LLVMWindowsDriver LLVMWindowsManifest LLVMFrontendAtomic)
                            if(TARGET ${component})
                                list(APPEND clang_llvm_components ${component})
                            endif()
                        endforeach()
                        foreach(component IN LISTS CLANG_EXPORTED_TARGETS)
                            if(TARGET ${component})
                                get_target_property(kind ${component} TYPE)
                                if(kind STREQUAL "STATIC_LIBRARY")
                                    get_target_property(deps ${component} INTERFACE_LINK_LIBRARIES)
                                    if("LLVM" IN_LIST deps)
                                        list(REMOVE_ITEM deps LLVM)
                                        set_property(TARGET ${component} PROPERTY INTERFACE_LINK_LIBRARIES "${deps};${clang_llvm_components}")
                                    endif()
                                endif()
                            endif()
                        endforeach()
                    endif()
                    target_link_libraries(mamba PRIVATE clangTooling)
                endif()
            else()
                message(STATUS "Clang development libraries not found. Mixed C++ compilation is unavailable.")
            endif()
        endif()
    else()
        message(STATUS "LLVM not found. Set LLVM_DIR to enable -c and --emit-llvm. The machine backend remains available.")
    endif()
endif()

# The editor can index Apple headers without linking LLVM into the server.
if(APPLE)
    find_path(MAMBA_CLANG_C_INCLUDE clang-c/Index.h HINTS ${LLVM_INCLUDE_DIRS} /opt/homebrew/opt/llvm/include /usr/local/opt/llvm/include)
    if(MAMBA_CLANG_C_INCLUDE)
        target_include_directories(mamba_headers SYSTEM PRIVATE "${MAMBA_CLANG_C_INCLUDE}")
        target_compile_definitions(mamba_headers PRIVATE MAMBA_OBJC_INDEX=1)
    else()
        message(STATUS "clang-c/Index.h not found. Objective-C header imports are unavailable.")
    endif()
endif()

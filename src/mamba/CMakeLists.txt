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

add_library(mamba STATIC ${SOURCES} ${HEADERS})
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
target_link_libraries(mamba PRIVATE Threads::Threads mamba_localization mamba_fast_io Boost::charconv Boost::multiprecision Boost::nowide)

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

set(MAMBA_FREESTANDING_HEAP_BYTES 1048576 CACHE STRING "Static storage in bytes, zero or a multiple of 4096")
if(NOT MAMBA_FREESTANDING_HEAP_BYTES MATCHES "^(0|[1-9][0-9]*)$")
    message(FATAL_ERROR "Expected a nonnegative integer for MAMBA_FREESTANDING_HEAP_BYTES")
endif()
math(EXPR remainder "${MAMBA_FREESTANDING_HEAP_BYTES} % 4096")
if(remainder)
    message(FATAL_ERROR "MAMBA_FREESTANDING_HEAP_BYTES must be a multiple of 4096")
endif()
set(windows_root "${CMAKE_CURRENT_SOURCE_DIR}/../stdlib/system/windows")
file(GLOB windows_sources CONFIGURE_DEPENDS "${windows_root}/*.jvav" "${windows_root}/headers/*.jvav" "${windows_root}/wdk/*.jvav")
set(windows_modules "")
foreach(source IN LISTS windows_sources)
    file(RELATIVE_PATH header "${windows_root}" "${source}")
    string(REGEX REPLACE "[.]jvav$" "" header "${header}")
    list(APPEND windows_modules "system/windows/${header}")
endforeach()
set(system_root "${CMAKE_CURRENT_SOURCE_DIR}/../stdlib/system")
set(system_modules "")
set(system_sources "")
foreach(platform IN ITEMS linux darwin android ios uefi)
    file(GLOB_RECURSE headers CONFIGURE_DEPENDS "${system_root}/${platform}/headers/*.jvav")
    list(APPEND system_sources ${headers})
    foreach(source IN LISTS headers)
        file(RELATIVE_PATH header "${system_root}" "${source}")
        string(REGEX REPLACE "[.]jvav$" "" header "${header}")
        list(APPEND system_modules "system/${header}")
    endforeach()
endforeach()
set(library_entries "")
# Include the same scheduler and cursor implementation as the LLVM support library.
set(wasm_runtime detail/async detail/coroutine detail/async_executor detail/async_wasm)
foreach(module IN ITEMS
    ${wasm_runtime} time/wasm system/wasm
    algorithm/algorithm algorithm/ordering algorithm/ranges build/project functional/functional
    build/artifacts build/images build/link link/symbols image/buffer image/fat image/iso
    cryptography/primitives/primitives cryptography/primitives/field25519 cryptography/primitives/field25519.extension
    cryptography/primitives/x25519
    cryptography/primitives/aes cryptography/primitives/legacy cryptography/primitives/sha2 cryptography/primitives/sha3
    cryptography/primitives/ed25519 cryptography/primitives/mlkem cryptography/primitives/mldsa
    cryptography/primitives/hmac cryptography/primitives/hkdf cryptography/primitives/tls13
    cryptography/primitives/aes_gcm cryptography/primitives/aes_ccm
    cryptography/primitives/chacha20 cryptography/primitives/poly1305 cryptography/primitives/chacha20_poly1305
    cryptography/primitives/nist cryptography/primitives/rsa cryptography/primitives/hybrid
    cryptography/primitives/x509/der cryptography/primitives/x509/pem cryptography/primitives/x509/keys
    cryptography/primitives/x509/certificate cryptography/primitives/x509/constraints cryptography/primitives/x509/path
    cryptography/primitives/random cryptography/primitives/random_posix cryptography/primitives/random_darwin cryptography/primitives/random_mobile
    cryptography/primitives/random_windows cryptography/primitives/keygen
    cryptography/storage cryptography/bytes cryptography/hash cryptography/mac
    cryptography/random cryptography/aead cryptography/keys cryptography/x25519.extension
    cryptography/ecdh cryptography/verify cryptography/ml_kem cryptography/ml_dsa
    collections/iterable collections/vector collections/maps collections/tree collections/queues collections/list collections/bit_set collections/sequence
    format/integer format/print intrinsic/intrinsic
    intrinsic/architecture intrinsic/aarch64/aarch64 intrinsic/aarch64/abi
    intrinsic/aarch64/atomic intrinsic/aarch64/cpu_feature intrinsic/aarch64/floating
    intrinsic/aarch64/integer intrinsic/aarch64/memory intrinsic/aarch64/system intrinsic/aarch64/vector
    intrinsic/aarch64/branch intrinsic/aarch64/bootstrap
    intrinsic/x86_64/cpu_feature intrinsic/jvm/instructions intrinsic/msil/instructions
    memory/pages_posix memory/pages_mobile memory/pages_windows memory/pages_cache memory/pages_provider
    math/integer math/floating math/hosted math/conversion math/bit math/random math/distribution math/complex
    memory/mapping memory/mapping_posix memory/mapping_darwin memory/mapping_linux memory/mapping_windows
    memory/bytes memory/representation memory/span memory/resource memory/allocator memory/default_terminate memory/default_propagate memory/linear memory/indirect memory/buffer detail/type_traits type_traits/type_traits meta/meta
    network/interface network/interface_detail network/interface_posix network/interface_darwin network/interface_linux network/interface_windows
    network/pipe network/pipe_posix network/pipe_windows network/local network/local_posix network/local_darwin network/local_linux network/local_windows network/local_named_pipe
    network/management network/management_detail network/management_posix network/management_darwin network/management_linux network/management_windows
    network/transport network/reassembly network/fragments
    network/mac network/raw network/raw_socket network/raw_posix network/raw_linux network/raw_darwin network/raw_windows
    network/ip6/headers network/ip6/extensions network/ip6/control network/ip6/messages network/ip6/posix network/ip6/darwin network/ip6/linux network/ip6/windows
    network/tcp_fast_open network/tcp_info network/tcp_info_darwin network/tcp_info_linux network/tcp_info_windows network/tcp_io network/tcp_io_posix network/tcp_io_darwin network/tcp_io_linux network/tcp_io_windows
    network/options network/options_posix network/options_linux network/options_darwin network/options_windows
    network/tcp network/async_posix network/async_windows network/device network/posix network/darwin network/linux network/windows
    network/wire network/hostname network/dns network/dns_hosted network/dns_posix network/dns_windows
    network/host network/host_posix network/host_darwin network/host_linux network/host_windows
    network/https_records network/https_policy network/https_posix network/https_darwin network/https_linux network/https_windows
    network/dial network/http_trace network/quic_api network/dns_records network/dns_secure
    network/ip network/numeric network/url_freestanding network/resolver network/worker network/address network/url network/certificates
    network/stream network/client network/server network/http network/http_pool network/hpack network/http_fields network/http2 network/qpack network/quic_packet network/quic_session network/quic_tls network/quic_stream network/quic_mtu network/quic_ecn network/quic_recovery network/quic_negotiation network/quic_path network/quic network/http3 network/alt_svc network/http_transport network/http_stream network/response network/http_server network/router
    network/tls/record network/tls/handshake network/tls/hello network/tls/retry network/tls/authentication
    network/tls/state network/tls/exchange network/tls/traffic
    network/udp/batch network/udp/batch_posix network/udp/batch_linux network/udp/batch_darwin network/udp/batch_windows
    network/udp/socket network/udp/control network/udp/posix network/udp/darwin network/udp/linux network/udp/windows network/websocket/handshake network/websocket/client
    network/grpc network/protocol_stream network/ftp network/smtp network/mqtt
    concurrency/named_mutex concurrency/named_mutex_posix concurrency/named_mutex_darwin concurrency/named_mutex_linux concurrency/named_mutex_linux_x86_64 concurrency/named_mutex_linux_arm64 concurrency/named_mutex_windows
    concurrency/sync concurrency/sync_scope concurrency/sync_darwin concurrency/sync_linux concurrency/sync_windows concurrency/spin_mutex
    concurrency/thread_pool concurrency/parallel concurrency/pool_posix concurrency/pool_darwin concurrency/pool_linux concurrency/pool_windows
    concurrency/completion concurrency/thread concurrency/current_thread concurrency/thread_device concurrency/thread_posix concurrency/thread_linux concurrency/thread_darwin concurrency/thread_windows
    concurrency/async concurrency/group concurrency/async_sequence concurrency/concurrent concurrency/executor concurrency/scheduler concurrency/coroutine concurrency/atomic concurrency/atomic_word concurrency/cell concurrency/shared testing/testing testing/runner vulkan/shader
    time/duration time/calendar time/instant time/timestamp time/stopwatch time/posix time/windows time/freestanding time/print.extension
    ui/ui ui/run_windows ui/run_darwin ui/windows ui/darwin
    runtime/fastfail io/io io/stdout io/wasm io/wasm_integer.extension io/stream_device io/transfer io/streams io/async.extension io/async_buffer.extension io/async_tcp.extension io/scatter io/vector io/scan io/buffer io/decimal_arm64 io/file io/file_device
    serialization/record serialization/binary serialization/streams serialization/buffer.extension
    serialization/frames serialization/json serialization/print.extension
    io/print_buffer io/strings io/terminal io/terminal_posix io/terminal_darwin io/terminal_linux io/terminal_windows io/terminal.extension
    io/logging io/logging_hosted io/logging.extension io/buffer.extension io/file.extension io/tcp.extension
    io/filesystem/path io/filesystem/path_posix io/filesystem/path_windows io/filesystem/path_freestanding
    io/filesystem/file io/filesystem/device io/filesystem/directory io/filesystem/print.extension
    io/filesystem/posix io/filesystem/darwin io/filesystem/linux io/filesystem/linux_x86_64 io/filesystem/linux_arm64
    io/filesystem/windows io/filesystem/windows_entries
    io/compression/codec io/compression/detail io/compression/deflate io/compression/inflate io/compression/owned io/compression/streams.extension io/compression/transfer.extension io/compression/async.extension
    io/archive/zip io/archive/writer io/archive/aes io/archive/no_encryption io/archive/entropy io/archive/freestanding io/archive/mobile
    io/archive/files io/archive/posix io/archive/darwin io/archive/linux io/archive/windows
    detail/string_storage detail/unicode_index text/ascii_operations text/decimal_input text/view text/utf8 text/unicode/data text/unicode/unicode text/operations text/concatenation text/encoding utility/utility utility/hash
    utility/uuid utility/uuid_random
    system/signal/signal system/signal/posix system/signal/linux system/signal/darwin system/signal/windows
    system/dynamic_library/library system/dynamic_library/posix system/dynamic_library/windows
    system/process/process system/process/inspection system/process/streams system/process/print.extension
    system/process/posix system/process/darwin system/process/linux system/process/windows
    io/device io/hosted io/posix io/mobile io/windows io/provider system/streams system/provider system/stream_imports
    system/x86_64/interrupt system/aarch64/interrupt
    system/environment system/environment_posix system/environment_darwin system/environment_linux system/environment_windows
    system/arguments_posix system/arguments_windows system/android/errno system/ios/errno
    memory/pool memory/virtual memory/virtual_darwin memory/virtual_linux memory/virtual_posix memory/virtual_windows
    collections/ring concurrency/queue
    concurrency/condition concurrency/condition_posix concurrency/condition_windows concurrency/wait concurrency/waiters
    concurrency/thread_info concurrency/thread_info_darwin concurrency/thread_info_linux concurrency/thread_info_posix concurrency/thread_info_windows concurrency/thread_local
    io/filesystem/temporary io/filesystem/temporary_posix io/filesystem/temporary_windows io/queue
    io/filesystem/random io/filesystem/random_darwin io/filesystem/random_linux io/filesystem/random_posix io/filesystem/random_windows
    io/filesystem/watch io/filesystem/watch_posix io/filesystem/watch_windows
    io/filesystem/volume io/filesystem/volume_darwin io/filesystem/volume_linux io/filesystem/volume_windows
    system/hardware/darwin system/hardware/hardware system/hardware/linux system/hardware/proc_linux system/hardware/windows
    system/desktop/graphics system/desktop/graphics_darwin system/desktop/graphics_linux system/desktop/graphics_windows
    system/desktop/clipboard system/desktop/clipboard_darwin system/desktop/clipboard_linux system/desktop/clipboard_windows
    system/desktop/clock_posix system/desktop/darwin system/desktop/desktop system/desktop/linux system/desktop/windows
    device/stream_darwin device/stream_linux device/stream_posix device/stream_windows
    device/darwin device/device device/linux device/media_darwin device/windows
    ${windows_modules} ${system_modules} system/uefi/status
    system/windows/virtualization/real_mode system/windows/virtualization/cpu
    system/windows/virtualization/svm system/windows/virtualization/vmx
    system/posix/syscall system/posix/darwin_arm64 system/posix/darwin_x86_64 system/posix/linux_arm64 system/posix/linux_x86_64
)
    set(source "${CMAKE_CURRENT_SOURCE_DIR}/../stdlib/${module}.jvav")
    if(module STREQUAL "memory/pages_provider" AND MAMBA_FREESTANDING_HEAP_BYTES EQUAL 0)
        set(source "${CMAKE_CURRENT_SOURCE_DIR}/../stdlib/memory/pages_disabled.jvav.in")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${source}")
    file(READ "${source}" contents)
    if(module IN_LIST wasm_runtime)
        if(module STREQUAL "detail/async_executor")
            string(PREPEND contents "namespace std.detail.executor\n")
        endif()
        string(PREPEND contents "// jvav:target wasm\n")
    endif()
    # Mamba in the browser only compiles for WebAssembly. Don't ship
    # platform headers and device implementations for other targets.
    if(EMSCRIPTEN AND NOT module MATCHES "^(time/stopwatch|math/(hosted|complex|distribution)|io/logging([.]extension)?)$" AND contents MATCHES "^// jvav:target " AND NOT contents MATCHES "^// jvav:target (wasm|freestanding|terminate|network_values)[\r\n]")
        continue()
    endif()
    if(module STREQUAL "memory/pages_provider" AND MAMBA_FREESTANDING_HEAP_BYTES)
        math(EXPR arena_words "${MAMBA_FREESTANDING_HEAP_BYTES} / 8")
        math(EXPR arena_pages "${MAMBA_FREESTANDING_HEAP_BYTES} / 4096")
        string(REPLACE "arena: uint64[131072]" "arena: uint64[${arena_words}]" contents "${contents}")
        string(REPLACE "occupied: uint8[256]" "occupied: uint8[${arena_pages}]" contents "${contents}")
    endif()
    string(APPEND library_entries "{ \"stdlib/${module}.jvav\", R\"jvav(${contents})jvav\"sv },\n")
endforeach()
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/stdlib.inc" CONTENT "@library_entries@" @ONLY)

set_property(SOURCE src/code_analysis/standard_library.cpp APPEND PROPERTY OBJECT_DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/stdlib.inc")
target_include_directories(mamba PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")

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
target_link_libraries(mamba_managed PUBLIC mamba PRIVATE mamba_messages Boost::charconv Boost::nowide Boost::uuid)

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
target_link_libraries(mamba_machine PUBLIC mamba PRIVATE mamba_messages)

add_executable(project src/main.cpp src/test_discovery.cpp src/project.cpp src/diagnostic_printer.cpp src/progress.cpp)
target_include_directories(project PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../toolchain/include")
add_library(mamba_headers STATIC
    src/c_headers.cpp
    src/clang_tools.cpp
    src/cpp_headers.cpp
    src/objc_headers.cpp
    src/cpp_declarations.cpp
    src/cpp_expressions.cpp
    src/cpp_adapter.cpp
)
target_include_directories(mamba_headers PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(mamba_headers PUBLIC mamba PRIVATE mamba_messages Boost::process Boost::json Threads::Threads)
target_link_libraries(project PRIVATE mamba_headers mamba mamba_machine mamba_managed mamba_messages mamba_fast_io Boost::nowide Boost::json)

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
            src/code_generation/llvm/vector_storage.cpp
            src/code_generation/llvm/temporary_storage.cpp
            src/code_generation/llvm/selection.cpp
            src/code_generation/llvm/class_arrays.cpp
            src/code_generation/llvm/closed_sequence.cpp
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
            src/code_generation/llvm/big_integer.cpp
            src/code_generation/llvm/crypto.cpp
            src/code_generation/llvm/crypto_integer.cpp
            src/code_generation/llvm/curve25519.cpp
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
            DEPENDS "${system_compiler}" "${CMAKE_CURRENT_BINARY_DIR}/stdlib.inc" ${system_sources} "${system_root}/darwin/frameworks.tsv"
            VERBATIM)
        set(curve_table "${CMAKE_CURRENT_BINARY_DIR}/curve25519_table.inc")
        set(curve_generator "${CMAKE_CURRENT_SOURCE_DIR}/tools/curve25519_table.py")
        add_custom_command(OUTPUT "${curve_table}"
            COMMAND Python3::Interpreter "${curve_generator}" "${curve_table}"
            DEPENDS "${curve_generator}"
            VERBATIM)
        target_sources(mamba_llvm PRIVATE "${windows_index}" "${system_index}" "${curve_table}")
        # Native helpers are ordinary Jvav translation units. Keep their raw
        # ownership interfaces out of the application's namespace.
        set(native_sources "")
        foreach(module IN ITEMS async async_executor async_provider async_process async_reactor async_linux async_linux_arm64 async_linux_x86_64 async_darwin async_windows coroutine thread bytes object settlement object_concurrent object_posix text integer buffer crypto cpp exception file file_posix file_darwin file_linux file_windows)
            set(source "${CMAKE_CURRENT_SOURCE_DIR}/../stdlib/detail/${module}.jvav")
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${source}")
            file(READ "${source}" contents)
            string(APPEND native_sources "{ \"stdlib/detail/${module}.jvav\", R\"jvav(${contents})jvav\" },\n")
        endforeach()
        file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/native.inc" CONTENT "@native_sources@" @ONLY)
        set_property(SOURCE src/code_generation/llvm/backend.cpp APPEND PROPERTY OBJECT_DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/native.inc")
        target_include_directories(mamba_llvm PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
        target_include_directories(mamba_llvm SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS})
        include(cmake/lld.cmake)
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
            if(LLVM_VERSION_MAJOR GREATER_EQUAL 23)
                list(APPEND native_components lto)
            endif()
            llvm_map_components_to_libnames(LLVM_LIBRARIES core support ${native_components} codegen passes transformutils linker bitreader bitwriter MC MCParser Object InterfaceStub)
            target_link_libraries(mamba_llvm PRIVATE ${LLVM_LIBRARIES})
            if(APPLE AND MAMBA_LINK_LLVM_STATIC)
                # Homebrew's static LLVM still references shared zstd and Z3.
                # Resolve zstd locally and drop unused dylibs from the shipped CLI.
                if(TARGET zstd::libzstd_static)
                    target_link_libraries(project PRIVATE zstd::libzstd_static)
                endif()
                target_link_options(project PRIVATE "LINKER:-dead_strip,-dead_strip_dylibs")
            endif()
        endif()
        target_link_libraries(project PRIVATE mamba_llvm jvav_toolchain Boost::hash2 Boost::process Threads::Threads)
        target_sources(project PRIVATE src/crash_debugger.cpp src/cpp.cpp src/build_script.cpp src/build_cache.cpp)
        target_include_directories(project SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS})
        target_compile_definitions(project PRIVATE MAMBA_HAS_LLVM=1)
        if(APPLE)
            set(mamba_sdk "${CMAKE_OSX_SYSROOT}")
            if(NOT IS_DIRECTORY "${mamba_sdk}")
                execute_process(COMMAND xcrun --sdk macosx --show-sdk-path
                    OUTPUT_VARIABLE mamba_sdk OUTPUT_STRIP_TRAILING_WHITESPACE)
            endif()
            if(IS_DIRECTORY "${mamba_sdk}")
                target_compile_definitions(project PRIVATE MAMBA_MACOS_SDK="${mamba_sdk}")
                target_compile_definitions(mamba_llvm PRIVATE MAMBA_MACOS_SDK="${mamba_sdk}")
            endif()
        endif()
        if(MAMBA_ENABLE_CLANG)
            # Clang's C++ API must come from the same installation as LLVM.
            find_package(Clang CONFIG QUIET PATHS "${LLVM_DIR}/../clang" "${LLVM_INSTALL_PREFIX}/lib/cmake/clang" NO_DEFAULT_PATH)
            if(TARGET clangTooling)
                include(cmake/gnu_cpp.cmake)
                target_sources(project PRIVATE src/cpp_bindings.cpp src/clang_declarations.cpp)
                target_include_directories(project SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS} ${CLANG_INCLUDE_DIRS})
                target_compile_definitions(project PRIVATE MAMBA_HAS_CLANG=1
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
                    target_link_libraries(project PRIVATE clang-cpp LLVM)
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
                    target_link_libraries(project PRIVATE clangTooling)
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

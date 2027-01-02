find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(instruction_index "${CMAKE_CURRENT_BINARY_DIR}/instructions.inc")
set(documentation_index "${CMAKE_CURRENT_BINARY_DIR}/documentation.inc")
set(translations "${CMAKE_CURRENT_SOURCE_DIR}/../stdlib/locales/zh-CN.json")
set(instruction_usage "${CMAKE_CURRENT_SOURCE_DIR}/../stdlib/intrinsic/usage.json")
set(index_compiler "${CMAKE_CURRENT_SOURCE_DIR}/tools/compile_instructions.py")
file(GLOB catalogs CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/../stdlib/intrinsic/*/instructions.tsv"
    "${CMAKE_CURRENT_SOURCE_DIR}/../stdlib/intrinsic/*/reserved.tsv")
add_custom_command(OUTPUT "${instruction_index}" "${documentation_index}"
    COMMAND Python3::Interpreter "${index_compiler}" "${instruction_index}" "${documentation_index}" "${translations}" "${instruction_usage}" ${catalogs}
    DEPENDS "${index_compiler}" "${translations}" "${instruction_usage}" ${catalogs}
    VERBATIM
)

set(system_index "${CMAKE_CURRENT_BINARY_DIR}/system_documentation.inc")
set(system_compiler "${CMAKE_CURRENT_SOURCE_DIR}/tools/compile_system_documentation.py")
file(GLOB windows_modules CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/../stdlib/system/windows/*.jvav")
set(windows_reference "stdlib/system/windows/reference")
set(reference_dir "${CMAKE_CURRENT_SOURCE_DIR}/../${windows_reference}")
set(system_notes
    "${CMAKE_CURRENT_SOURCE_DIR}/data/posix.tsv"
    "${reference_dir}/windows.tsv"
    "${reference_dir}/wdk.tsv"
    "${CMAKE_CURRENT_SOURCE_DIR}/data/uefi.tsv")
add_custom_command(OUTPUT "${system_index}"
    COMMAND Python3::Interpreter "${system_compiler}" "${system_index}" "${translations}" ${system_notes}
    DEPENDS "${system_compiler}" "${translations}" ${windows_modules} ${system_notes}
    VERBATIM
)

add_library(lsp_analysis STATIC
    "${instruction_index}"
    "${documentation_index}"
    src/instructions.cpp
    src/assembly.cpp
    src/imports.cpp
    src/source_index.cpp
    src/conditions.cpp
    src/analysis.cpp
    src/diagnostics.cpp
    src/quick_fixes.cpp
    src/syntax_fixes.cpp
    src/syntax_options.cpp
    src/expression_fixes.cpp
    src/call_fixes.cpp
    src/declaration_fixes.cpp
    src/effect_fixes.cpp
    src/recovery_fixes.cpp
    src/template_fixes.cpp
    src/concurrency_fixes.cpp
    src/lifetime_fixes.cpp
    src/contract_fixes.cpp
    src/machine_fixes.cpp
    src/c_imports.cpp
    src/header_index.cpp
    src/proof.cpp
    src/native.cpp
    src/closures.cpp
    src/templates.cpp
    src/expansion.cpp
    src/template_actions.cpp
    src/machine.cpp
    src/hover.cpp
    src/editing.cpp
    src/navigation.cpp
)
target_include_directories(lsp_analysis PUBLIC "${CMAKE_CURRENT_BINARY_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/include" "$<TARGET_PROPERTY:mamba_core,BINARY_DIR>")
target_link_libraries(lsp_analysis PUBLIC mamba_core mamba_messages Boost::json)
if(EMSCRIPTEN)
    # A browser workspace has no host compiler, SDK or system header paths.
    target_include_directories(lsp_analysis PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/../mamba/src")
    target_compile_definitions(lsp_analysis PUBLIC JVAV_LSP_NO_HOST)
    return()
endif()

target_sources(lsp_analysis PRIVATE "${system_index}" src/system_documentation.cpp src/microsoft.cpp)
target_link_libraries(lsp_analysis PUBLIC mamba_headers PRIVATE Boost::beast Boost::dll_std_fs Boost::crc)
add_executable(lsp src/main.cpp)
# KDJ installs the whole stdlib tree. Build-tree servers and the VSIX use
# the same layout directly beside the executable.
add_custom_target(lsp_microsoft_docs
    COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:lsp>/${windows_reference}"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${reference_dir}/microsoft.jvd" "${reference_dir}/Microsoft-NOTICE.txt" "$<TARGET_FILE_DIR:lsp>/${windows_reference}"
    VERBATIM)
add_dependencies(lsp lsp_microsoft_docs)
target_link_libraries(lsp PRIVATE lsp_analysis)
# The generator uses the same binder and signature formatter as completion.
# Without a runnable generator, retain the normal source-based path.
if(NOT CMAKE_CROSSCOMPILING OR CMAKE_CROSSCOMPILING_EMULATOR)
    add_executable(jvav_library_index tools/index_library.cpp)
    target_link_libraries(jvav_library_index PRIVATE lsp_analysis)
    set(library_index "${CMAKE_CURRENT_BINARY_DIR}/library_index.inc")
    add_custom_command(OUTPUT "${library_index}"
        COMMAND jvav_library_index "${library_index}"
        DEPENDS jvav_library_index
        VERBATIM)
    target_sources(lsp PRIVATE "${library_index}")
    target_compile_definitions(lsp PRIVATE JVAV_BUNDLED_INDEX)
endif()
if(APPLE)
    target_link_libraries(lsp PRIVATE Boost::asio)
endif()

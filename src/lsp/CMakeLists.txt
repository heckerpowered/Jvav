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
set(system_notes
    "${CMAKE_CURRENT_SOURCE_DIR}/data/posix.tsv"
    "${CMAKE_CURRENT_SOURCE_DIR}/data/windows.tsv"
    "${CMAKE_CURRENT_SOURCE_DIR}/data/wdk.tsv"
    "${CMAKE_CURRENT_SOURCE_DIR}/data/uefi.tsv")
add_custom_command(OUTPUT "${system_index}"
    COMMAND Python3::Interpreter "${system_compiler}" "${system_index}" "${translations}" ${system_notes}
    DEPENDS "${system_compiler}" "${translations}" ${windows_modules} ${system_notes}
    VERBATIM
)

add_library(lsp_analysis STATIC
    "${system_index}"
    src/system_documentation.cpp
    "${instruction_index}"
    "${documentation_index}"
    src/instructions.cpp
    src/assembly.cpp
    src/imports.cpp
    src/source_index.cpp
    src/conditions.cpp
    src/analysis.cpp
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
target_include_directories(lsp_analysis PUBLIC "${CMAKE_CURRENT_BINARY_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(lsp_analysis PUBLIC mamba_headers mamba mamba_messages Boost::json)

add_executable(lsp src/main.cpp)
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

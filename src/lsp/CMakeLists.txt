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

add_executable(lsp
    "${instruction_index}"
    "${documentation_index}"
    src/instructions.cpp
    src/assembly.cpp
    src/imports.cpp
    src/main.cpp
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
)
target_include_directories(lsp PRIVATE "${CMAKE_CURRENT_BINARY_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(lsp PRIVATE mamba_headers mamba mamba_messages Boost::json)

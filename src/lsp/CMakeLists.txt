find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(instruction_index "${CMAKE_CURRENT_BINARY_DIR}/instructions.inc")
set(index_compiler "${CMAKE_CURRENT_SOURCE_DIR}/tools/compile_instructions.py")
file(GLOB catalogs CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/../stdlib/intrinsic/*/*.tsv")
add_custom_command(OUTPUT "${instruction_index}"
    COMMAND Python3::Interpreter "${index_compiler}" "${instruction_index}" ${catalogs}
    DEPENDS "${index_compiler}" ${catalogs}
    VERBATIM
)

add_executable(lsp
    "${instruction_index}"
    src/instructions.cpp
    src/main.cpp
    src/analysis.cpp
)
target_include_directories(lsp PRIVATE "${CMAKE_CURRENT_BINARY_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(lsp PRIVATE mamba Boost::json)

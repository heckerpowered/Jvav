add_executable(lsp
    src/main.cpp
    src/analysis.cpp
)
target_include_directories(lsp PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(lsp PRIVATE mamba Boost::json)

add_executable(lsp
    src/main.cpp
    src/analysis.cpp
)
target_link_libraries(lsp PRIVATE mamba Boost::json)

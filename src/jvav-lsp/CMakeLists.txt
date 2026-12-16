add_executable(jvav-lsp
    src/main.cpp
    src/analysis.cpp
)
target_link_libraries(jvav-lsp PRIVATE mamba Boost::json)

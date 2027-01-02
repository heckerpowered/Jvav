add_library(jvav_toolchain STATIC src/workspace.cpp src/script_cache.cpp src/process.cpp src/arguments.cpp src/link.cpp)
target_include_directories(jvav_toolchain PUBLIC include)
target_link_libraries(jvav_toolchain PUBLIC mamba_localization Boost::json Boost::nowide PRIVATE Boost::hash2 Boost::process Threads::Threads)

add_executable(jvav src/jvav.cpp)
target_sources(jvav PRIVATE src/shell.cpp ../mamba/src/diagnostic_printer.cpp)
target_include_directories(jvav PRIVATE "$<TARGET_PROPERTY:mamba_core,BINARY_DIR>")
target_link_libraries(jvav PRIVATE jvav_toolchain mamba_core mamba_fast_io)
if(TARGET mamba_llvm)
    target_sources(jvav PRIVATE src/session.cpp)
    target_link_libraries(jvav PRIVATE mamba_llvm ${CMAKE_DL_LIBS})
    target_compile_definitions(jvav PRIVATE JVAV_SHELL_NATIVE=1)
endif()

set(wasm_runner "${CMAKE_CURRENT_SOURCE_DIR}/src/run.mjs" "${CMAKE_CURRENT_SOURCE_DIR}/../mamba/web/runtime.mjs")
add_custom_target(jvav_wasm_runner
    COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:jvav>/jvav-wasm"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different ${wasm_runner} "$<TARGET_FILE_DIR:jvav>/jvav-wasm"
    DEPENDS ${wasm_runner}
    VERBATIM)
add_dependencies(jvav jvav_wasm_runner)
install(FILES ${wasm_runner} DESTINATION bin/jvav-wasm COMPONENT KDJ)

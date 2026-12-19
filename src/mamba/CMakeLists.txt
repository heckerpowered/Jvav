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

file(GLOB_RECURSE SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/code_analysis/*.cpp"
)

file(GLOB_RECURSE HEADERS CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/include/*.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/include/*.hpp"
)

add_library(mamba STATIC ${SOURCES} ${HEADERS} src/language_pack.cpp)
target_include_directories(mamba PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(mamba PRIVATE Threads::Threads mamba_messages mamba_fast_io)

add_library(mamba_managed STATIC
    src/code_generation/managed/lowering.cpp
    src/code_generation/managed/jvm.cpp
    src/code_generation/managed/cil.cpp
    src/code_generation/managed/assembly.cpp
)
target_link_libraries(mamba_managed PUBLIC mamba PRIVATE mamba_messages Boost::nowide Boost::uuid)

add_executable(project src/main.cpp src/diagnostic_printer.cpp)
target_link_libraries(project PRIVATE mamba mamba_managed mamba_messages mamba_fast_io Boost::nowide)

option(MAMBA_ENABLE_LLVM "Build the native LLVM backend when LLVM is available" ON)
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
            src/code_generation/llvm/backend.cpp
            src/code_generation/llvm/module.cpp
            src/code_generation/llvm/function.cpp
            src/code_generation/llvm/expressions.cpp
        )
        target_include_directories(mamba_llvm SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS})
        target_link_libraries(mamba_llvm PUBLIC mamba PRIVATE mamba_messages)
        if(TARGET LLVM AND NOT MAMBA_LINK_LLVM_STATIC)
            target_link_libraries(mamba_llvm PRIVATE LLVM)
        else()
            llvm_map_components_to_libnames(LLVM_LIBRARIES core support native codegen transformutils linker bitreader bitwriter)
            target_link_libraries(mamba_llvm PRIVATE ${LLVM_LIBRARIES})
        endif()
        target_link_libraries(project PRIVATE mamba_llvm)
        target_compile_definitions(project PRIVATE MAMBA_HAS_LLVM=1)
    else()
        message(STATUS "LLVM not found. Set LLVM_DIR to enable native code generation.")
    endif()
endif()

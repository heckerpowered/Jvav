file(GLOB_RECURSE SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/code_analysis/*.cpp"
)

file(GLOB_RECURSE HEADERS CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/include/*.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/include/*.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/code_analysis/*.h"
)

add_library(mamba STATIC ${SOURCES} ${HEADERS})
target_include_directories(mamba PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(mamba PRIVATE Threads::Threads)

add_executable(project src/main.cpp)
target_link_libraries(project PRIVATE mamba Boost::iostreams)

option(MAMBA_ENABLE_LLVM "Build the native LLVM backend when LLVM is available" ON)
if(MAMBA_ENABLE_LLVM)
    find_program(LLVM_CONFIG_EXECUTABLE llvm-config)
    if(LLVM_CONFIG_EXECUTABLE)
        execute_process(COMMAND "${LLVM_CONFIG_EXECUTABLE}" --cmakedir
            OUTPUT_VARIABLE LLVM_CONFIG_HINT OUTPUT_STRIP_TRAILING_WHITESPACE)
    endif()
    find_package(LLVM CONFIG QUIET HINTS "${LLVM_CONFIG_HINT}")
    if(LLVM_FOUND)
        add_library(mamba_llvm STATIC
            src/llvm/backend.cpp
            src/llvm/module.cpp
            src/llvm/function.cpp
            src/llvm/expressions.cpp
        )
        target_include_directories(mamba_llvm SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS})
        target_link_libraries(mamba_llvm PUBLIC mamba)
        if(TARGET LLVM)
            target_link_libraries(mamba_llvm PRIVATE LLVM)
        else()
            llvm_map_components_to_libnames(LLVM_LIBRARIES core support native codegen transformutils linker bitreader bitwriter)
            target_link_libraries(mamba_llvm PRIVATE ${LLVM_LIBRARIES})
        endif()
        target_link_libraries(project PRIVATE mamba_llvm)
        target_compile_definitions(project PRIVATE MAMBA_HAS_LLVM=1)
    else()
        message(STATUS "LLVM not found. Building the front end only. Set LLVM_DIR to enable code generation.")
    endif()
endif()

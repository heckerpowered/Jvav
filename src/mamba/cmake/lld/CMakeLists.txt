# Isolate LLVM's build macros, include paths and compiler flags in this directory.
set(release "https://github.com/llvm/llvm-project/releases/download/llvmorg-${lld_version}")
FetchContent_Declare(lld_src
    URL "${release}/lld-${lld_version}.src.tar.xz"
    URL_HASH SHA256=8281462d62cae67dfe5fdbb4da0d82bc62e0a86d4d4f758b0b601d44f09fd987
    SOURCE_SUBDIR include
)
FetchContent_Declare(unwind_src
    URL "${release}/libunwind-${lld_version}.src.tar.xz"
    URL_HASH SHA256=0bced9d701e300f8fe6599523367e214c1f928ac559afceece58f47018e9c4a7
    SOURCE_SUBDIR include/mach-o
)
FetchContent_MakeAvailable(lld_src unwind_src)
set(LLD_SOURCE_DIR "${lld_src_SOURCE_DIR}")
set(LLD_INCLUDE_DIR "${LLD_SOURCE_DIR}/include")
set(LLD_BINARY_DIR "${CMAKE_CURRENT_BINARY_DIR}")
set(LLD_VERSION "${lld_version}")
set(LLVM_MAIN_SRC_DIR "${LLVM_INSTALL_PREFIX}")
set(LLVM_RUNTIME_OUTPUT_INTDIR "${LLD_BINARY_DIR}/bin")
set(LLVM_LIBRARY_OUTPUT_INTDIR "${LLD_BINARY_DIR}/lib")
set(LLVM_INSTALL_TOOLCHAIN_ONLY ON)
if(MAMBA_LINK_LLVM_STATIC)
    set(LLVM_LINK_LLVM_DYLIB OFF)
    set(LLVM_USE_STATIC_ZSTD ON)
endif()
set(BUILD_SHARED_LIBS OFF)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_INCLUDE_CURRENT_DIR ON)
list(PREPEND CMAKE_MODULE_PATH "${LLVM_CMAKE_DIR}" "${LLD_SOURCE_DIR}/cmake/modules")
find_program(LLVM_TABLEGEN_EXE NAMES llvm-tblgen llvm-tblgen-${LLVM_VERSION_MAJOR} HINTS "${LLVM_TOOLS_BINARY_DIR}" REQUIRED)
include(AddLLVM)
include(TableGen)
include(AddLLD)
configure_file("${LLD_INCLUDE_DIR}/lld/Common/Version.inc.in" include/lld/Common/Version.inc @ONLY)
include_directories("${LLD_INCLUDE_DIR}" "${LLD_BINARY_DIR}/include" ${LLVM_INCLUDE_DIRS})
target_include_directories(mamba_llvm SYSTEM PRIVATE "${LLD_INCLUDE_DIR}")
foreach(driver IN ITEMS Common COFF ELF MachO)
    add_subdirectory("${LLD_SOURCE_DIR}/${driver}" "${driver}")
endforeach()
target_include_directories(lldMachO PRIVATE "${unwind_src_SOURCE_DIR}/include")

# When cross-compiling Mamba, use a host tool built from the same sources
# and LLVM release. Native and emulated builds generate it in this tree.
set(JVAV_HOST_KERNEL_CATALOG "" CACHE FILEPATH "Host jvav_kernel_catalog executable")
if(JVAV_HOST_KERNEL_CATALOG)
    add_executable(jvav_kernel_catalog IMPORTED GLOBAL)
    set_target_properties(jvav_kernel_catalog PROPERTIES IMPORTED_LOCATION "${JVAV_HOST_KERNEL_CATALOG}")
    return()
endif()

set(curve_table "${CMAKE_CURRENT_BINARY_DIR}/curve25519_table.inc")
set(curve_generator "${CMAKE_CURRENT_SOURCE_DIR}/../../../mamba/tools/curve25519_table.py")
add_custom_command(OUTPUT "${curve_table}"
    COMMAND Python3::Interpreter "${curve_generator}" "${curve_table}"
    DEPENDS "${curve_generator}"
    VERBATIM)
# This build tool runs on the build host. Its LLVM emitters never enter the
# compiler executable. Only the selected bitcode is linked into a program.
add_executable(jvav_kernel_catalog catalog.cpp crypto.cpp crypto_integer.cpp curve25519.cpp big_integer.cpp mlkem.cpp sm4.cpp "${curve_table}")
target_include_directories(jvav_kernel_catalog SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS})
target_include_directories(jvav_kernel_catalog PRIVATE "${CMAKE_CURRENT_BINARY_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/../../../mamba/src/code_generation/llvm")
if(TARGET LLVM AND NOT MAMBA_LINK_LLVM_STATIC)
    target_link_libraries(jvav_kernel_catalog PRIVATE LLVM)
else()
    llvm_map_components_to_libnames(kernel_libraries core support asmparser bitwriter)
    target_link_libraries(jvav_kernel_catalog PRIVATE ${kernel_libraries})
endif()

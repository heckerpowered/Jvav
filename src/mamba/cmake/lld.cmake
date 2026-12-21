# A release must carry all three drivers in the compiler itself. Keep object
# and IR generation available for developers with an LLVM-only installation.
option(MAMBA_REQUIRE_LLD "Require embedded ELF, Mach-O and COFF linkers" OFF)
set(lld_version "${LLVM_VERSION_MAJOR}.${LLVM_VERSION_MINOR}.${LLVM_VERSION_PATCH}")
if(MAMBA_LINK_LLVM_STATIC)
    # Avoid accidentally loading a different package manager's shared LLD.
    find_package(LLD ${lld_version} EXACT CONFIG QUIET PATHS "${LLVM_DIR}/../lld" NO_DEFAULT_PATH)
else()
    find_package(LLD ${lld_version} EXACT CONFIG QUIET HINTS "${LLVM_DIR}/../lld")
endif()

if(TARGET lldCOFF AND TARGET lldELF AND TARGET lldMachO)
    target_include_directories(mamba_llvm SYSTEM PRIVATE ${LLD_INCLUDE_DIRS})
    foreach(driver IN ITEMS lldCOFF lldELF lldMachO lldCommon)
        get_target_property(kind ${driver} TYPE)
        if(MAMBA_LINK_LLVM_STATIC AND NOT kind STREQUAL "STATIC_LIBRARY")
            message(FATAL_ERROR "Static LLVM requires matching static LLD libraries. Set LLD_DIR to their CMake package.")
        endif()
        if(MAMBA_LINK_LLVM_STATIC AND TARGET LLVM)
            # Debian's static archives may declare libLLVM.so as their sole
            # LLVM dependency. Use the same component libraries as Mamba.
            get_target_property(deps ${driver} INTERFACE_LINK_LIBRARIES)
            if("LLVM" IN_LIST deps)
                list(REMOVE_ITEM deps LLVM)
                llvm_map_components_to_libnames(lld_components ${LLVM_TARGETS_TO_BUILD}
                    BinaryFormat BitReader BitWriter CodeGen Core DebugInfoCodeView DebugInfoDWARF
                    DebugInfoMSF DebugInfoPDB Demangle LibDriver LTO MC ObjCARCOpts Object Option
                    Passes ProfileData Support Target TargetParser TextAPI TransformUtils
                    WindowsDriver WindowsManifest)
                if(TARGET LLVMCGData)
                    list(APPEND lld_components LLVMCGData)
                endif()
                set_property(TARGET ${driver} PROPERTY INTERFACE_LINK_LIBRARIES "${deps};${lld_components}")
            endif()
        endif()
    endforeach()
elseif(MAMBA_REQUIRE_LLD AND lld_version VERSION_EQUAL "20.1.8")
    # Some LLVM distributions omit the LLD development package.
    # Build the four library targets from the matching upstream sources.
    add_subdirectory(cmake/lld EXCLUDE_FROM_ALL)
elseif(MAMBA_REQUIRE_LLD)
    message(FATAL_ERROR "Install LLD ${lld_version} development files or specify LLD_DIR")
endif()

if(TARGET lldCOFF AND TARGET lldELF AND TARGET lldMachO)
    target_link_libraries(mamba_llvm PRIVATE lldCOFF lldELF lldMachO lldCommon)
    target_compile_definitions(mamba_llvm PRIVATE MAMBA_HAS_LLD=1)
else()
    message(STATUS "LLD ${lld_version} libraries not found. Executable output will use external LLD drivers.")
    find_program(MAMBA_LLD_LINK NAMES lld-link HINTS "${LLVM_TOOLS_BINARY_DIR}")
    if(MAMBA_LLD_LINK)
        set_property(SOURCE src/code_generation/llvm/executable.cpp APPEND PROPERTY COMPILE_DEFINITIONS MAMBA_LLD_LINK="${MAMBA_LLD_LINK}")
    endif()
endif()

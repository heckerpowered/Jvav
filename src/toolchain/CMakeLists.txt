add_library(jvav_toolchain STATIC src/workspace.cpp src/script_cache.cpp src/process.cpp src/arguments.cpp src/link.cpp)
target_include_directories(jvav_toolchain PUBLIC include)
target_link_libraries(jvav_toolchain PUBLIC mamba_localization Boost::json Boost::nowide PRIVATE Boost::hash2 Boost::process Threads::Threads)

add_executable(jvav src/jvav.cpp)
target_link_libraries(jvav PRIVATE jvav_toolchain)

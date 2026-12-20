add_library(jvav_toolchain STATIC src/workspace.cpp src/process.cpp src/arguments.cpp)
target_include_directories(jvav_toolchain PUBLIC include)
target_link_libraries(jvav_toolchain PUBLIC mamba_localization Boost::json Boost::nowide PRIVATE Boost::process Threads::Threads)

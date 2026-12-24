add_library(helicopter STATIC src/packages.cpp src/edit.cpp src/git.cpp src/lock.cpp src/runtimes.cpp src/jpkg.cpp)
target_include_directories(helicopter PUBLIC include)
target_link_libraries(helicopter PUBLIC jvav_toolchain PRIVATE Boost::crc Boost::hash2)

add_executable(heli src/main.cpp)
target_link_libraries(heli PRIVATE helicopter)

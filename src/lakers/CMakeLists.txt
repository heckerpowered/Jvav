add_executable(lakers src/main.cpp src/projects.cpp src/driver_signing.cpp src/launch.cpp src/testing.cpp)
target_link_libraries(lakers PRIVATE helicopter)

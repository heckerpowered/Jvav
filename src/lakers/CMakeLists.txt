add_executable(lakers src/main.cpp src/projects.cpp src/launch.cpp)
target_link_libraries(lakers PRIVATE helicopter)

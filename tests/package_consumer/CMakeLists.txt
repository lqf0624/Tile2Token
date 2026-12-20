cmake_minimum_required(VERSION 3.16)
project(TileSimPackageConsumer LANGUAGES CXX)

find_package(TileSim 0.0.1 CONFIG REQUIRED)
# Keep the original consumer as a source-compatibility check.
add_executable(TileSimPackageConsumer main.cpp)
target_link_libraries(TileSimPackageConsumer PRIVATE TileSim::TileSimLib)

add_executable(simulate simulate.cpp)
target_link_libraries(simulate PRIVATE TileSim::TileSim)

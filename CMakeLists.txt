cmake_minimum_required(VERSION 3.21)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)

# Always use the release C++ runtime, even in Debug builds. Geode and GD use it,
# and mixing runtimes corrupts the heap (memory allocated by one, freed by the other).
set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreadedDLL)

project(steady-frames VERSION 1.0.0)

# Add all source files inside src (recursively)
file(GLOB_RECURSE SOURCES CONFIGURE_DEPENDS src/*.cpp)

# Set up the mod binary
add_library(${PROJECT_NAME} SHARED ${SOURCES})

# Nothing calls $modify hooks directly, so in Release the MSVC linker removes them
# as "unused" and the mod silently does nothing. Tell it to keep them.
if (MSVC)
    target_link_options(${PROJECT_NAME} PRIVATE /OPT:NOREF)
    target_link_libraries(${PROJECT_NAME} Synchronization) # lets threads sleep and wake
endif()

if (NOT DEFINED ENV{GEODE_SDK})
    message(FATAL_ERROR "Unable to find Geode SDK! Please define GEODE_SDK environment variable to point to Geode")
else()
    message(STATUS "Found Geode: $ENV{GEODE_SDK}")
endif()

add_subdirectory($ENV{GEODE_SDK} ${CMAKE_CURRENT_BINARY_DIR}/geode)

# Set up dependencies, resources, and link Geode.
setup_geode_mod(${PROJECT_NAME})

cmake_minimum_required(VERSION 3.21)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
project(LevelSpectrogram VERSION 1.0.0 LANGUAGES C CXX)

add_library(${PROJECT_NAME} SHARED src/main.cpp src/audio.cpp)

if (NOT DEFINED ENV{GEODE_SDK})
    message(FATAL_ERROR "GEODE_SDK is not set")
endif()
add_subdirectory($ENV{GEODE_SDK} ${CMAKE_CURRENT_BINARY_DIR}/geode)

CPMAddPackage(NAME dr_libs GITHUB_REPOSITORY mackron/dr_libs GIT_TAG master DOWNLOAD_ONLY YES)
CPMAddPackage(NAME stb GITHUB_REPOSITORY nothings/stb GIT_TAG master DOWNLOAD_ONLY YES)
target_include_directories(${PROJECT_NAME} PRIVATE ${dr_libs_SOURCE_DIR} ${stb_SOURCE_DIR})

setup_geode_mod(${PROJECT_NAME})

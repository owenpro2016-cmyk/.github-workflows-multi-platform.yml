cmake_minimum_required(VERSION 3.25 FATAL_ERROR)

project(PerfectTimingAssist VERSION 2.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if (NOT DEFINED ENV{GEODE_SDK})
    message(FATAL_ERROR "No se encontró el SDK de Geode.")
endif()

add_subdirectory($ENV{GEODE_SDK} ${CMAKE_CURRENT_BINARY_DIR}/geode)

setup_geode_mod(PerfectTimingAssist
    src/main.cpp
)

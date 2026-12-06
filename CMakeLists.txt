cmake_minimum_required(VERSION 3.25)

project(PerfectTimingAssist VERSION 2.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# 1. Verificar que la variable de entorno GEODE_SDK exista
if (NOT DEFINED ENV{GEODE_SDK})
    message(FATAL_ERROR "No se encontró el SDK de Geode. La variable GEODE_SDK no está definida.")
endif()

# 2. Añadir el SDK como subdirectorio para que CMake conozca sus funciones
add_subdirectory($ENV{GEODE_SDK} ${CMAKE_CURRENT_BINARY_DIR}/geode)

# 3. Ahora sí, llamar a la función setup_geode_mod
setup_geode_mod(PerfectTimingAssist
    src/main.cpp
)

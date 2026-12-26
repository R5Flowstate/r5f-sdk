cmake_minimum_required(VERSION 3.16)
project(flowstate_engine_mod LANGUAGES CXX)

# Builds an engine mod with MSVC. Copy this folder next to src/ and engine.json
# or use tools/engine_mod/build.py. The public headers are the only SDK files.
set(FLOWSTATE_ENGINE_HEADERS "${CMAKE_CURRENT_LIST_DIR}/../headers" CACHE PATH "")

file(GLOB MOD_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/src/*.cpp" "${CMAKE_CURRENT_LIST_DIR}/src/*.c")

add_library(client_mod SHARED ${MOD_SOURCES})
target_include_directories(client_mod PRIVATE "${FLOWSTATE_ENGINE_HEADERS}" "${CMAKE_CURRENT_LIST_DIR}/src")
target_compile_definitions(client_mod PRIVATE FLOWSTATE_ENGINE_TARGET_CLIENT=1)
target_compile_options(client_mod PRIVATE /W4 /permissive- /std:c++17 /EHsc)
set_target_properties(client_mod PROPERTIES OUTPUT_NAME client PREFIX "")

add_library(server_mod SHARED ${MOD_SOURCES})
target_include_directories(server_mod PRIVATE "${FLOWSTATE_ENGINE_HEADERS}" "${CMAKE_CURRENT_LIST_DIR}/src")
target_compile_definitions(server_mod PRIVATE FLOWSTATE_ENGINE_TARGET_SERVER=1)
target_compile_options(server_mod PRIVATE /W4 /permissive- /std:c++17 /EHsc)
set_target_properties(server_mod PROPERTIES OUTPUT_NAME server PREFIX "")

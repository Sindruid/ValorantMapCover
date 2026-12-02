cmake_minimum_required(VERSION 3.28...3.30)

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/common/bootstrap.cmake" NO_POLICY_SCOPE)

project(${_name} VERSION ${_version})

option(ENABLE_FRONTEND_API "Use obs-frontend-api for UI functionality" ON)
# A development build under its own filter id, hotkey and menu names ("(plugin test)"), so it never
# touches the settings of the real filter. tools/package.py refuses to ship one.
option(MAPCOVER_TEST_ID "Register the test filter id (sindruid_minimap_cover_test)" OFF)

include(compilerconfig)
include(defaults)
include(helpers)

add_library(${CMAKE_PROJECT_NAME} MODULE)

find_package(libobs REQUIRED)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE OBS::libobs)

find_package(obs-frontend-api REQUIRED)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE OBS::obs-frontend-api)

# HTTP (the Update card asks sindruid.com for new versions). OBS ships libcurl.
find_package(CURL REQUIRED)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE CURL::libcurl)

target_compile_features(${CMAKE_PROJECT_NAME} PRIVATE cxx_std_17)
target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE NOMINMAX)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE ws2_32 shell32 crypt32 ole32 bcrypt windowscodecs)
if(MAPCOVER_TEST_ID)
  target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE MAPCOVER_TEST_ID)
endif()

target_sources(
  ${CMAKE_PROJECT_NAME}
  PRIVATE
    src/plugin-main.cpp
    src/cover.cpp
    src/maps.cpp
    src/acquire.cpp
    src/util.cpp
    src/net.cpp
    src/server.cpp
    src/picture.cpp
    src/settings.cpp
    src/updater.cpp
)

set_target_properties_plugin(${CMAKE_PROJECT_NAME} PROPERTIES OUTPUT_NAME ${_name})

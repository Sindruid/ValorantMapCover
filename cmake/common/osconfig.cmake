# CMake operating system bootstrap module

include_guard(GLOBAL)

# Valorant Map Cover is Windows only (its installer, the local server and the shell calls are Windows').
if(NOT CMAKE_HOST_SYSTEM_NAME STREQUAL "Windows")
  message(FATAL_ERROR "Valorant Map Cover builds on Windows only.")
endif()

set(CMAKE_C_EXTENSIONS FALSE)
set(CMAKE_CXX_EXTENSIONS FALSE)
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake/windows")
set(OS_WINDOWS TRUE)

cmake_minimum_required(VERSION 3.20)
project(VideoCoverPortable LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Static MSVC runtime: the portable build does not depend on a separately
# installed Visual C++ Redistributable for this project's own C++ runtime.
if(MSVC)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

set(PORTABLE_STAGE "${CMAKE_BINARY_DIR}/stage/VideoCover")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${PORTABLE_STAGE}")
foreach(cfg Debug Release RelWithDebInfo MinSizeRel)
  string(TOUPPER "${cfg}" CFG_UPPER)
  set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_${CFG_UPPER} "${PORTABLE_STAGE}")
endforeach()

set(VIDEOCOVER_LOGO "${CMAKE_CURRENT_SOURCE_DIR}/../UI/logo.png")
if(NOT EXISTS "${VIDEOCOVER_LOGO}")
  message(FATAL_ERROR "Missing UI logo asset: ${VIDEOCOVER_LOGO}")
endif()
set(VIDEOCOVER_ICON "${CMAKE_CURRENT_SOURCE_DIR}/../UI/logo.ico")
if(NOT EXISTS "${VIDEOCOVER_ICON}")
  message(FATAL_ERROR "Missing UI icon asset: ${VIDEOCOVER_ICON}")
endif()
file(TO_CMAKE_PATH "${VIDEOCOVER_LOGO}" VIDEOCOVER_LOGO_RC)
file(TO_CMAKE_PATH "${VIDEOCOVER_ICON}" VIDEOCOVER_ICON_RC)
configure_file(resources.rc.in "${CMAKE_CURRENT_BINARY_DIR}/resources.rc" @ONLY)

add_executable(VideoCover WIN32 main.cpp "${CMAKE_CURRENT_BINARY_DIR}/resources.rc")
target_link_libraries(VideoCover PRIVATE gdiplus comdlg32 shell32 ole32 comctl32 advapi32 uuid)
target_compile_definitions(VideoCover PRIVATE UNICODE _UNICODE)
if(MSVC)
  target_compile_options(VideoCover PRIVATE /utf-8)
endif()

add_subdirectory(shell_extension)

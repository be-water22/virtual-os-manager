cmake_minimum_required(VERSION 3.15)
project(vomp_pro LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_executable(vomp
  src/main.cpp
)

# Include the Web UI header
target_include_directories(vomp PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/third_party)

# Windows-specific settings
if (WIN32)
  # Avoid Windows headers defining min/max and trim windows.h
  target_compile_definitions(vomp PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  # UTF-8 sources
  target_compile_options(vomp PRIVATE /utf-8)
  # Link Winsock
  target_link_libraries(vomp PRIVATE ws2_32)
  # Kill stale process before linking so LNK1168 doesn't happen
  add_custom_command(TARGET vomp PRE_LINK
    COMMAND cmd /c taskkill /F /IM vomp.exe >nul 2>&1 || exit /b 0
    COMMENT "Ensuring no running vomp.exe locks the linker")
else()
  add_compile_options(-Wall -Wextra -Wpedantic)
endif()
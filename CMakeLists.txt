cmake_minimum_required(VERSION 3.16)
project(ModemCore LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(MODEM56K_BUILD_GUI "Build the modem56k visualiser (needs GLFW and OpenGL)" ON)
option(MODEM56K_BUILD_TESTS "Build the unit tests" ON)

find_package(Threads REQUIRED)

# Everything that does not need a window: signal synthesis, DSP helpers and audio playback.
add_library(modemcore STATIC
  src/handshake.cpp
  src/audio_out.cpp
  src/dsp.cpp
)
target_include_directories(modemcore PUBLIC src)
target_compile_options(modemcore PRIVATE -Wall -Wextra)
# Linux audio libraries (PulseAudio / ALSA) are loaded at run time with dlopen; macOS links CoreAudio.
target_link_libraries(modemcore PUBLIC Threads::Threads ${CMAKE_DL_LIBS})
if(APPLE)
  target_link_libraries(modemcore PUBLIC "-framework AudioToolbox" "-framework AudioUnit" "-framework CoreAudio")
endif()

if(MODEM56K_BUILD_GUI)
  set(OpenGL_GL_PREFERENCE GLVND)
  find_package(OpenGL REQUIRED)
  find_package(glfw3 3.3 REQUIRED)

  add_executable(modem56k
    src/main.cpp
    src/gfx.cpp
  )
  target_compile_options(modem56k PRIVATE -Wall -Wextra)
  target_link_libraries(modem56k PRIVATE modemcore glfw OpenGL::GL)
  install(TARGETS modem56k RUNTIME DESTINATION bin)
endif()

if(MODEM56K_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

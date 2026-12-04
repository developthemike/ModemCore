cmake_minimum_required(VERSION 3.16)
project(ModemCore LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

set(OpenGL_GL_PREFERENCE GLVND)
find_package(OpenGL REQUIRED)
find_package(glfw3 3.3 REQUIRED)
find_package(Threads REQUIRED)

add_executable(modem56k
  src/main.cpp
  src/handshake.cpp
  src/audio_out.cpp
  src/gfx.cpp
  src/dsp.cpp
)
target_compile_options(modem56k PRIVATE -Wall -Wextra)
# Linux audio libraries (PulseAudio / ALSA) are loaded at run time with dlopen; macOS links CoreAudio.
target_link_libraries(modem56k PRIVATE glfw OpenGL::GL Threads::Threads ${CMAKE_DL_LIBS})
if(APPLE)
  target_link_libraries(modem56k PRIVATE "-framework AudioToolbox" "-framework AudioUnit" "-framework CoreAudio")
endif()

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

if(MSVC)
  set(MODEM56K_WARNINGS /W3 /D_CRT_SECURE_NO_WARNINGS /utf-8)
else()
  set(MODEM56K_WARNINGS -Wall -Wextra)
endif()

# Everything that does not need a window: signal synthesis, DSP helpers and audio playback.
add_library(modemcore STATIC
  src/handshake.cpp
  src/audio_out.cpp
  src/dsp.cpp
)
target_include_directories(modemcore PUBLIC src)
target_compile_options(modemcore PRIVATE ${MODEM56K_WARNINGS})
# Linux audio libraries (PulseAudio / ALSA) are loaded at run time with dlopen; macOS links
# CoreAudio and Windows links WinMM.
target_link_libraries(modemcore PUBLIC Threads::Threads ${CMAKE_DL_LIBS})
if(APPLE)
  target_link_libraries(modemcore PUBLIC "-framework AudioToolbox" "-framework AudioUnit" "-framework CoreAudio")
elseif(WIN32)
  target_link_libraries(modemcore PUBLIC winmm)
endif()

if(MODEM56K_BUILD_GUI)
  set(OpenGL_GL_PREFERENCE GLVND)
  find_package(OpenGL REQUIRED)
  # GLFW comes from the system by default. Windows has no system package, so there (or with
  # -DMODEM56K_FETCH_GLFW=ON anywhere) it is downloaded and built as part of this project.
  option(MODEM56K_FETCH_GLFW "Download and build GLFW instead of using an installed copy" ${WIN32})
  if(MODEM56K_FETCH_GLFW)
    include(FetchContent)
    set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(GLFW_INSTALL OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(glfw
      GIT_REPOSITORY https://github.com/glfw/glfw.git
      GIT_TAG 7b6aead9fb88b3623e3b3725ebb42670cbe4c579  # 3.4
      GIT_SHALLOW FALSE)
    FetchContent_MakeAvailable(glfw)
  else()
    find_package(glfw3 3.3 REQUIRED)
  endif()

  add_executable(modem56k
    src/main.cpp
    src/gfx.cpp
  )
  target_compile_options(modem56k PRIVATE ${MODEM56K_WARNINGS})
  target_link_libraries(modem56k PRIVATE modemcore glfw OpenGL::GL)
  install(TARGETS modem56k RUNTIME DESTINATION bin)
endif()

if(MODEM56K_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

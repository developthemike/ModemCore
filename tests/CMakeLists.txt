add_executable(modemcore_tests
  check.hpp
  main.cpp
  test_dsp.cpp
  test_handshake.cpp
  test_audio_out.cpp
)
target_compile_options(modemcore_tests PRIVATE ${MODEM56K_WARNINGS})
target_link_libraries(modemcore_tests PRIVATE modemcore)
add_test(NAME modemcore_tests COMMAND modemcore_tests)

# Host-only unit tests.  Included from the root CMakeLists when not
# cross-compiling; run with `ctest --preset host` or the test binary
# directly.

add_executable(ring_frame_test ring_frame_test.cpp)
target_link_libraries(ring_frame_test PRIVATE alchemy::primitives)

add_test(NAME ring_frame COMMAND ring_frame_test)

add_executable(clip_indicator_test clip_indicator_test.cpp)
target_link_libraries(clip_indicator_test PRIVATE alchemy::primitives)

add_test(NAME clip_indicator COMMAND clip_indicator_test)

# CvInput is fully inline, so its transfer math compiles on host from the
# V2 headers alone — no V2 BSP target needed (that one is firmware-only).
# Stubs (daisy_seed.h) arrive through alchemy::primitives' include paths.
add_executable(cv_input_test cv_input_test.cpp)
target_include_directories(cv_input_test PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../hardware/alchemy-lab/v2/include")
target_link_libraries(cv_input_test PRIVATE alchemy::primitives)

add_test(NAME cv_input COMMAND cv_input_test)

# The codec CV transfer is independent of the hardware drivers.
add_executable(v2_codec_cv_test v2_codec_cv_test.cpp)
target_include_directories(v2_codec_cv_test PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../hardware/alchemy-lab/v2/include")

add_test(NAME v2_codec_cv COMMAND v2_codec_cv_test)

add_executable(pulse_synchronizer_test pulse_synchronizer_test.cpp)
target_link_libraries(pulse_synchronizer_test PRIVATE alchemy::primitives)

add_test(NAME pulse_synchronizer COMMAND pulse_synchronizer_test)

add_executable(clock_receiver_test clock_receiver_test.cpp)
target_link_libraries(clock_receiver_test PRIVATE alchemy::midi_clock)
target_compile_options(clock_receiver_test PRIVATE -UNDEBUG -Werror)
target_compile_definitions(clock_receiver_test PRIVATE ALCHEMY_BOARD_V2=1)
target_include_directories(clock_receiver_test PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../hardware/alchemy-lab/v2/include")
add_test(NAME clock_receiver COMMAND clock_receiver_test)

# Exercise the example's actual policy without its board or USB wiring.
add_executable(clock_failover_test clock_failover_test.cpp
    ../examples/clock_failover/source_selection.cpp)
target_link_libraries(clock_failover_test PRIVATE alchemy::midi_clock)
target_compile_options(clock_failover_test PRIVATE -UNDEBUG -Werror)
add_test(NAME clock_failover COMMAND clock_failover_test)

add_executable(clock_transition_test clock_transition_test.cpp)
target_link_libraries(clock_transition_test PRIVATE alchemy::midi_clock)
target_compile_options(clock_transition_test PRIVATE -UNDEBUG -Werror)
foreach(transition cycle batch subscribers cv_recovery)
    add_test(NAME clock_${transition} COMMAND clock_transition_test ${transition})
endforeach()

add_executable(tick_timebase_test tick_timebase_test.cpp)
target_link_libraries(tick_timebase_test PRIVATE alchemy::primitives)
add_test(NAME tick_timebase COMMAND tick_timebase_test)

add_executable(pot_gate_test pot_gate_test.cpp)
target_link_libraries(pot_gate_test PRIVATE alchemy::primitives)

add_test(NAME pot_gate COMMAND pot_gate_test)

add_subdirectory(host)

add_executable(v2_calibration_test v2_calibration_test.cpp
    ../hardware/alchemy-lab/v2/src/v2_factory_cal.cpp
    ../hardware/alchemy-lab/v2/src/v2_calibration.cpp)
target_compile_definitions(v2_calibration_test PRIVATE ALCHEMY_CALIBRATION_HOST_TEST=1)
target_include_directories(v2_calibration_test PRIVATE
    ../hardware/alchemy-lab/v2/include)
add_test(NAME v2_calibration COMMAND v2_calibration_test)

add_subdirectory(midi)

add_subdirectory(usb)

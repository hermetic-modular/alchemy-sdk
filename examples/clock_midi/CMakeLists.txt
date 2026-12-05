# clock_midi — USB MIDI clock with exactly one filtered timeline listener.
# Uses the V2 front-panel USB-C port; no audio processing or CV output.

if(NOT CMAKE_CROSSCOMPILING OR NOT ALCHEMY_BOARD STREQUAL "v2")
    return()
endif()

daisy_executable(
    NAME    clock_midi
    SOURCES clock_midi.cpp
    LIBS    alchemy::surface alchemy::midi_daisy alchemy::midi_clock)

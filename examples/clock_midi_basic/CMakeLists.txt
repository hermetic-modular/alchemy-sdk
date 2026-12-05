# clock_midi_basic — existing MIDI clock adapter, manually polled; no listeners.

if(NOT CMAKE_CROSSCOMPILING OR NOT ALCHEMY_BOARD STREQUAL "v2")
    return()
endif()

daisy_executable(
    NAME    clock_midi_basic
    SOURCES clock_midi_basic.cpp
    LIBS    alchemy::surface alchemy::midi_daisy alchemy::midi_clock)

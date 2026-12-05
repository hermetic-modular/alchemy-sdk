# clock_midi_listeners — one MIDI timeline with three independent listeners.
# V2 button LEDs show quarter notes, eighth notes, and transport state.

if(NOT CMAKE_CROSSCOMPILING OR NOT ALCHEMY_BOARD STREQUAL "v2")
    return()
endif()

daisy_executable(
    NAME    clock_midi_listeners
    SOURCES clock_midi_listeners.cpp
    LIBS    alchemy::surface alchemy::midi_daisy alchemy::midi_clock)

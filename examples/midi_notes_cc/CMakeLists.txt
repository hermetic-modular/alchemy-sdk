# midi_notes_cc — USB MIDI Note On/Off and CC input on Alchemy Lab V2.
# No surface, musical clock, transport adapter, or subscription service.

if(NOT CMAKE_CROSSCOMPILING OR NOT ALCHEMY_BOARD STREQUAL "v2")
    return()
endif()

daisy_executable(
    NAME    midi_notes_cc
    SOURCES midi_notes_cc.cpp
    LIBS    alchemy::board_alchemy_lab_v2 alchemy::midi_daisy)

# clock_failover — example-owned MIDI > CV > internal clock selection.

if(NOT CMAKE_CROSSCOMPILING OR NOT ALCHEMY_BOARD STREQUAL "v2")
    return()
endif()

daisy_executable(
    NAME    clock_failover
    SOURCES clock_failover.cpp source_selection.cpp
    LIBS    alchemy::surface alchemy::midi_daisy alchemy::midi_clock)
target_compile_options(clock_failover PRIVATE -Werror -fno-exceptions -fno-rtti)

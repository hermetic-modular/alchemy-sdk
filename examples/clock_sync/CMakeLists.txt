# clock_sync — low-level CV clock primitives with LED feedback.
#
# Input activity, synchronization state, and musical beats are separate LEDs.
# Audio and USB are not started.

daisy_executable(
    NAME    clock_sync
    SOURCES clock_sync.cpp
    LIBS    alchemy::surface)
target_compile_options(clock_sync PRIVATE -Werror -fno-exceptions -fno-rtti)

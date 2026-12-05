# clock_cv — existing CvGate and ClockDriver, without MIDI, audio or listeners.

if(NOT CMAKE_CROSSCOMPILING OR NOT ALCHEMY_BOARD STREQUAL "v2")
    return()
endif()

daisy_executable(
    NAME    clock_cv
    SOURCES clock_cv.cpp
    LIBS    alchemy::surface)

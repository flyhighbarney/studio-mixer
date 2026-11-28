# Studio Mixer: standalone project for the offline DSP tests (no OBS, no Qt).
#   cmake -S tests/dsp -B <build folder outside the repo> && cmake --build <build folder> --config Release
#   ctest --test-dir <build folder> -C Release
# Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
cmake_minimum_required(VERSION 3.16)
project(studio-mixer-dsp-tests LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(DSP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../src/dsp")
file(GLOB DSP_SOURCES CONFIGURE_DEPENDS "${DSP_DIR}/*.cpp")
# Every test-<name>.cpp joins the build by existing; it registers itself (see registry.hpp).
file(GLOB TEST_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/test-*.cpp")

add_library(dsp-devices STATIC ${DSP_SOURCES})
target_include_directories(dsp-devices PUBLIC "${DSP_DIR}")

add_executable(dsp-test dsp-test.cpp ${TEST_SOURCES})
target_link_libraries(dsp-test PRIVATE dsp-devices)

add_executable(dsp-render dsp-render.cpp)
target_link_libraries(dsp-render PRIVATE dsp-devices)

foreach(target dsp-devices dsp-test dsp-render)
	if(MSVC)
		target_compile_options(${target} PRIVATE /W4 /utf-8)
		target_compile_definitions(${target} PRIVATE _USE_MATH_DEFINES NOMINMAX)
	else()
		target_compile_options(${target} PRIVATE -Wall -Wextra)
	endif()
endforeach()

enable_testing()
add_test(NAME dsp-test COMMAND dsp-test)

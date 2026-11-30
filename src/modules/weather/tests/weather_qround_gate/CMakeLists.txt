# WEATHER-NET-QROUND-UB-01 two-sided CTest gate.
#
# RED arms compile ONLY the three checked-in byte-verbatim pre-fix blocks.
# GREEN arms compile the real product WeatherCodes.h guard helpers plus a
# mirror of the two shaping blocks. No product code is in RED and no gate
# source is added to a product target. Opt in with
# -DBUILD_WEATHER_QROUND_GATE=ON (also needs -DBUILD_TESTS=ON for CTest to
# register anything at all).
#
# -DGATE_UNGUARDED=ON swaps the GREEN helpers for the raw pre-fix conversions;
# the same oracle with --expect-red must then pass and without it must fail.
# That is the local discrimination proof — no scratch path involved.

find_package(Qt6 REQUIRED COMPONENTS Core)
find_package(Python3 COMPONENTS Interpreter REQUIRED)

set(GATE_DIR ${CMAKE_CURRENT_SOURCE_DIR})
set(WEATHER_INC ${CMAKE_SOURCE_DIR}/src/modules/weather)

# Configure-time pin check; the oracle re-checks every block at test time.
file(SHA256 ${GATE_DIR}/pin_current.inc _pin_current)
if(NOT _pin_current STREQUAL "d1868761cdaa1d459d8d11a3a5d081f6ed533b87ac555126f109766d80d66523")
    message(FATAL_ERROR "weather qround gate: current pin mismatch: ${_pin_current}")
endif()
file(SHA256 ${GATE_DIR}/pin_nws.inc _pin_nws)
if(NOT _pin_nws STREQUAL "09f80bbec39a2a01c4abc75224227fe95998a97eaa708c3aa0192a926867d3a6")
    message(FATAL_ERROR "weather qround gate: NWS pin mismatch: ${_pin_nws}")
endif()
file(SHA256 ${GATE_DIR}/pin_cardinal.inc _pin_cardinal)
if(NOT _pin_cardinal STREQUAL "20c441889297fe29845a7e2424c8023fa92c9491d774f5d4decf58c3fb21ae64")
    message(FATAL_ERROR "weather qround gate: cardinal pin mismatch: ${_pin_cardinal}")
endif()

option(GATE_UNGUARDED "Compile the weather gate GREEN arm with the pre-fix conversions" OFF)

if(NOT CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    message(FATAL_ERROR "weather qround gate requires GCC/Clang sanitizer support")
endif()

set(_common -std=c++17 -O0 -g -fno-omit-frame-pointer)
# GCC 15's -fsanitize=undefined bundle emits no float-cast handler; name it.
set(_ubsan -fsanitize=float-cast-overflow -fsanitize=undefined)
set(_asan -fsanitize=address)
set(_release -DQT_NO_DEBUG)

function(weatherq_red_target name extra_flags)
    add_executable(${name} ${GATE_DIR}/red_driver.cpp)
    target_include_directories(${name} PRIVATE ${GATE_DIR})
    target_link_libraries(${name} PRIVATE Qt6::Core)
    target_compile_options(${name} PRIVATE ${_common} ${extra_flags})
    target_link_options(${name} PRIVATE ${extra_flags})
endfunction()

weatherq_red_target(weatherq_red_plain "${_release}")
weatherq_red_target(weatherq_red_ubsan "${_release};${_ubsan}")
# Debug arm keeps asserts enabled, so the pinned qRound aborts on known-bad.
weatherq_red_target(weatherq_red_debug "${_ubsan}")

function(weatherq_green_target name extra_flags)
    add_executable(${name} ${GATE_DIR}/green_driver.cpp)
    target_include_directories(${name} PRIVATE ${GATE_DIR} ${WEATHER_INC})
    target_link_libraries(${name} PRIVATE Qt6::Core)
    target_compile_options(${name} PRIVATE ${_common} ${extra_flags})
    target_link_options(${name} PRIVATE ${extra_flags})
    if(GATE_UNGUARDED)
        target_compile_definitions(${name} PRIVATE GATE_UNGUARDED)
    endif()
endfunction()

weatherq_green_target(weatherq_green_plain "${_release}")
weatherq_green_target(weatherq_green_ubsan "${_release};${_ubsan}")
weatherq_green_target(weatherq_green_asan "${_release};${_asan}")

enable_testing()
foreach(_mode pin plain ubsan debug asan)
    add_test(NAME weather-qround-gate-${_mode}
        COMMAND ${Python3_EXECUTABLE} ${GATE_DIR}/check_gate.py
            --bindir $<TARGET_FILE_DIR:weatherq_red_plain>
            --mode ${_mode})
    set_tests_properties(weather-qround-gate-${_mode} PROPERTIES
        TIMEOUT 240 RUN_SERIAL TRUE
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen;UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=0;ASAN_OPTIONS=detect_leaks=0:halt_on_error=0:abort_on_error=0")
endforeach()

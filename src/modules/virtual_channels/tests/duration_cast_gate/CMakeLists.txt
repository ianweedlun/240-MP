# VC-DURATION-CAST-UB-01 two-sided CTest gate.
#
# RED arms compile only the checked-in byte-verbatim defective body; GREEN arms
# compile the real product translation unit. No product code is in RED and no
# gate source is added to a product target. Opt in at the top level with
# -DBUILD_VC_DURATION_CAST_GATE=ON.

find_package(Qt6 REQUIRED COMPONENTS Core)
find_package(Python3 COMPONENTS Interpreter REQUIRED)

set(GATE_DIR ${CMAKE_CURRENT_SOURCE_DIR})
set(PRODUCT_INC ${CMAKE_SOURCE_DIR}/src/modules/virtual_channels)
# Default to the real product source. The cache override exists only for a
# local pre-fix demonstration; CI and normal builds leave it on the product.
set(GATE_GREEN_SOURCE "${PRODUCT_INC}/MediaServerSource.cpp" CACHE FILEPATH
    "Product source compiled into the GREEN arm")

# Byte-verbatim pin check at configure time (cheap early failure). The checker
# re-checks this hash and the 253-275 prefix hash at test time.
file(SHA256 ${GATE_DIR}/pinned_fragment.inc _pin_full)
if(NOT _pin_full STREQUAL "ec88fee03afe711bdf5c89e542398bd885bb06f9fb3a39ceed6927ee7035cd20")
    message(FATAL_ERROR "VC duration gate full-body pin mismatch: ${_pin_full}")
endif()

# A silent no-op on a compiler without sanitizer support would make this gate
# worthless, so fail configuration loudly instead.
if(NOT CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    message(FATAL_ERROR "VC duration gate requires GCC/Clang sanitizer support")
endif()

set(_common -std=c++17 -O0 -g -fno-omit-frame-pointer)
set(_ubsan -fsanitize=float-cast-overflow -fsanitize=undefined)
set(_asan -fsanitize=address)   # ASan ONLY: no UBSan in these arms

function(gate_target name impl extra_flags)
    add_executable(${name} ${GATE_DIR}/red_driver.cpp ${impl})
    target_include_directories(${name} PRIVATE ${GATE_DIR} ${PRODUCT_INC})
    target_link_libraries(${name} PRIVATE Qt6::Core)
    target_compile_options(${name} PRIVATE ${_common} ${extra_flags})
    target_link_options(${name} PRIVATE ${extra_flags})
endfunction()

# RED: pinned verbatim shipped body; never compiled from product source.
gate_target(red_plain ${GATE_DIR}/red_shipped.cpp "")
gate_target(red_ubsan ${GATE_DIR}/red_shipped.cpp "${_ubsan}")
gate_target(red_asan  ${GATE_DIR}/red_shipped.cpp "${_asan}")

# GREEN: the real product TU plus the product-header driver. AUTOMOC supplies
# the QObject signal bodies; the driver's zero airedAtMs stub keeps the link
# QtCore-only. A fixed product makes these arms diagnostic-free.
foreach(_arm green_ubsan green_asan)
    if(_arm STREQUAL "green_ubsan")
        set(_flags "${_ubsan}")
    else()
        set(_flags "${_asan}")
    endif()
    add_executable(${_arm}
        ${GATE_DIR}/green_driver.cpp
        ${GATE_GREEN_SOURCE}
        ${PRODUCT_INC}/MediaServerSource.h)
    set_target_properties(${_arm} PROPERTIES AUTOMOC ON)
    target_include_directories(${_arm} PRIVATE ${GATE_DIR} ${PRODUCT_INC})
    target_link_libraries(${_arm} PRIVATE Qt6::Core)
    target_compile_options(${_arm} PRIVATE ${_common} ${_flags})
    target_link_options(${_arm} PRIVATE ${_flags})
endforeach()

enable_testing()
foreach(_mode pin ubsan asan plain)
    add_test(NAME vc-duration-cast-gate-${_mode}
        COMMAND ${Python3_EXECUTABLE} ${GATE_DIR}/check_gate.py
            --bindir $<TARGET_FILE_DIR:red_ubsan>
            --pin ${GATE_DIR}/pinned_fragment.inc
            --mode ${_mode})
    set_tests_properties(vc-duration-cast-gate-${_mode} PROPERTIES
        TIMEOUT 120
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen;UBSAN_OPTIONS=print_stacktrace=0:halt_on_error=0;ASAN_OPTIONS=detect_leaks=1:halt_on_error=0:abort_on_error=0")
endforeach()

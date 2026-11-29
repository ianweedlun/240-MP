# YT-AUTH-EXPIRES-CAST-UB-01 two-sided CTest gate.
#
# RED arms compile only the checked-in byte-verbatim defective cast and
# consumer; GREEN arms compile the real product YouTubeBackend.cpp + resolver.
# No product code is in RED and no gate source is added to a product target.
# Opt in with -DBUILD_YT_AUTH_EXPIRES_PRODUCT_GATE=ON (also needs -DBUILD_TESTS=ON
# for CTest to register anything at all).

find_package(Qt6 REQUIRED COMPONENTS Core Network Test)
find_package(Python3 COMPONENTS Interpreter REQUIRED)

set(GATE_DIR ${CMAKE_CURRENT_SOURCE_DIR})
set(PRODUCT_INC ${CMAKE_SOURCE_DIR}/src/modules/youtube)
# Override only for the local discrimination build (pre-fix source). CI and
# normal builds leave this on the real product.
set(GATE_GREEN_SOURCE "${PRODUCT_INC}/YouTubeBackend.cpp" CACHE FILEPATH
    "Product source compiled into the GREEN arm")

# Configure-time pin check; the oracle re-checks each anchor block at test time.
file(SHA256 ${GATE_DIR}/pinned_fragments.inc _pin_full)
if(NOT _pin_full STREQUAL "7d44be309335509f80bdc4dfd10c2c7086f64e68578c615e8b4ded0e0cb56bb3")
    # Keep in sync with PIN_FULL_SHA in check_gate.py whenever the oracle changes.
    message(FATAL_ERROR "YT auth gate pin mismatch: ${_pin_full}")
endif()

if(NOT CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    message(FATAL_ERROR "YT auth gate requires GCC/Clang sanitizer support")
endif()

# Vendored innertube-qt needs C++20; keep RED on the same standard so both
# arms compile under identical language rules.
set(_common -std=c++20 -O0 -g -fno-omit-frame-pointer)
# GCC 15's -fsanitize=undefined bundle emits no float-cast handler; name it.
set(_ubsan -fsanitize=float-cast-overflow -fsanitize=undefined)
set(_asan -fsanitize=address)   # ASan only in these arms

function(auth_gate_red_target name extra_flags)
    add_executable(${name} ${GATE_DIR}/gate_shim.cpp ${GATE_DIR}/red_driver.cpp)
    target_include_directories(${name} PRIVATE ${GATE_DIR} ${CMAKE_SOURCE_DIR}/src)
    target_link_libraries(${name} PRIVATE Qt6::Core)
    target_compile_options(${name} PRIVATE ${_common} ${extra_flags})
    target_link_options(${name} PRIVATE ${extra_flags})
endfunction()

auth_gate_red_target(authprod_red_plain "")
auth_gate_red_target(authprod_red_ubsan "${_ubsan}")
auth_gate_red_target(authprod_red_asan "${_asan}")

foreach(_arm authprod_green_ubsan authprod_green_asan)
    if(_arm STREQUAL "authprod_green_ubsan")
        set(_flags "${_ubsan}")
    else()
        set(_flags "${_asan}")
    endif()
    add_executable(${_arm}
        ${GATE_DIR}/green_driver.cpp
        ${GATE_GREEN_SOURCE}
        ${PRODUCT_INC}/YtInnertubeResolver.cpp
        ${PRODUCT_INC}/YouTubeBackend.h)
    set_target_properties(${_arm} PROPERTIES AUTOMOC ON)
    target_include_directories(${_arm} PRIVATE
        ${GATE_DIR} ${CMAKE_SOURCE_DIR}/src ${PRODUCT_INC})
    target_link_libraries(${_arm} PRIVATE
        Qt6::Core Qt6::Network Qt6::Test innertube-qt)
    target_compile_options(${_arm} PRIVATE ${_common} ${_flags})
    target_link_options(${_arm} PRIVATE ${_flags})
endforeach()

enable_testing()
foreach(_mode pin ubsan asan plain)
    add_test(NAME yt-auth-expires-product-gate-${_mode}
        COMMAND ${Python3_EXECUTABLE} ${GATE_DIR}/check_gate.py
            --bindir $<TARGET_FILE_DIR:authprod_red_ubsan>
            --mode ${_mode})
    set_tests_properties(yt-auth-expires-product-gate-${_mode} PROPERTIES
        TIMEOUT 240 RUN_SERIAL TRUE
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen;UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=0;ASAN_OPTIONS=detect_leaks=1:halt_on_error=0:abort_on_error=0")
endforeach()

# YT-AUTH-EXPIRES-CAST-UB-01 two-sided CTest gate.
#
# RED arms compile only the checked-in, sha256-asserted verbatim pre-fix cast;
# GREEN arms compile the checked-in guarded load. The DISC arms substitute the
# pinned cast into the GREEN source and must reproduce the defect. No product
# source and no scratch path is referenced by any gate target.
#
# Opt in at the top level with -DBUILD_YT_AUTH_EXPIRES_CAST_GATE=ON (requires
# -DBUILD_TESTS=ON so CTest registers anything at all). Local fast path:
#   python3 src/modules/youtube/tests/auth_cast_gate/check_gate.py \
#       --bindir build-yt-auth-cast --build --mode all
find_package(Qt6 REQUIRED COMPONENTS Core)
find_package(Python3 COMPONENTS Interpreter REQUIRED)

set(GATE_DIR ${CMAKE_CURRENT_SOURCE_DIR})

# Configure-time pin checks; the oracle re-checks them at test time.
file(SHA256 ${GATE_DIR}/pin_cast.inc _pin_cast)
file(SHA256 ${GATE_DIR}/pin_access_expired.inc _pin_expired)
file(SHA256 ${GATE_DIR}/YtAuthGate.h _pin_gate)
if(NOT _pin_cast STREQUAL "1b3f4d0a580baa01943e2cd4e19f9941d2da33c6f73ce67d327ec90bc898288d")
    message(FATAL_ERROR "YT auth gate pin_cast.inc mismatch: ${_pin_cast}")
endif()
if(NOT _pin_expired STREQUAL "c9ce4c1e2464e57a3be20b581b44eb62d5a14252460d583f7830a3f12a77d91d")
    message(FATAL_ERROR "YT auth gate pin_access_expired.inc mismatch: ${_pin_expired}")
endif()
if(NOT _pin_gate STREQUAL "0a9e447a72c1a2dadefe100482612c544a37a41b3fd95271670af7759b5cc1de")
    message(FATAL_ERROR "YT auth gate YtAuthGate.h mismatch: ${_pin_gate}")
endif()

# A silent no-op on a compiler without sanitizer support would make this gate
# worthless, so fail configuration loudly instead.
if(NOT CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    message(FATAL_ERROR "YT auth gate requires GCC/Clang sanitizer support")
endif()

set(_common -std=c++17 -O1 -g -fno-omit-frame-pointer)
# GCC's -fsanitize=undefined bundle emits no float-cast handler; name it.
set(_ubsan -fsanitize=float-cast-overflow -fsanitize=signed-integer-overflow -fno-sanitize-recover=all)
set(_asan -fsanitize=address,undefined,float-cast-overflow,signed-integer-overflow -fno-sanitize-recover=all)
set(_disc -DARM_GREEN -DUSE_PINNED_CAST_IN_GREEN)

function(auth_gate_target name defines sanitizer_flags)
    add_executable(${name} ${GATE_DIR}/driver.cpp)
    target_include_directories(${name} PRIVATE ${GATE_DIR})
    target_link_libraries(${name} PRIVATE Qt6::Core)
    target_compile_options(${name} PRIVATE ${_common} ${defines} ${sanitizer_flags})
    target_link_options(${name} PRIVATE ${sanitizer_flags})
endfunction()

auth_gate_target(red_plain "-DARM_RED" "")
auth_gate_target(red_ubsan "-DARM_RED" "${_ubsan}")
auth_gate_target(red_asan "-DARM_RED" "-fsanitize=address")
auth_gate_target(green_plain "" "")
auth_gate_target(green_ubsan "" "${_ubsan}")
auth_gate_target(green_asan "" "${_asan}")
auth_gate_target(discrim_plain "${_disc}" "")
auth_gate_target(discrim_san "${_disc}" "${_ubsan}")

enable_testing()
foreach(_mode pin plain ubsan asan discrim)
    add_test(NAME yt-auth-expires-cast-gate-${_mode}
        COMMAND ${Python3_EXECUTABLE} ${GATE_DIR}/check_gate.py
            --bindir $<TARGET_FILE_DIR:red_ubsan>
            --mode ${_mode})
    set_tests_properties(yt-auth-expires-cast-gate-${_mode} PROPERTIES
        TIMEOUT 180 RUN_SERIAL TRUE
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen;UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=0;ASAN_OPTIONS=detect_leaks=1:halt_on_error=0:abort_on_error=0")
endforeach()

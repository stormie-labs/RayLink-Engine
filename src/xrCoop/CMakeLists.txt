# Standalone macOS build. The Windows solution continues to use xrCoop.vcxproj.
cmake_minimum_required(VERSION 3.28)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(RayLinkCoopCore LANGUAGES C CXX)
    set(XRCOOP_STANDALONE ON)
endif()

set(XRCOOP_ENET_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../3rd party/enet")

add_library(xrCoop_core STATIC
    coop_session.cpp
    coop_transport.cpp
    coop_protocol.cpp
    coop_content_rules.cpp
    coop_wire.cpp
    platform/coop_platform_crypto.cpp
    # Vendored ENet 1.3.18: the unix backend (gettimeofday/select/fcntl, __APPLE__ branches inside),
    # compiled directly into the target as in xrCoop.vcxproj.
    "${XRCOOP_ENET_DIR}/callbacks.c"
    "${XRCOOP_ENET_DIR}/compress.c"
    "${XRCOOP_ENET_DIR}/host.c"
    "${XRCOOP_ENET_DIR}/list.c"
    "${XRCOOP_ENET_DIR}/packet.c"
    "${XRCOOP_ENET_DIR}/peer.c"
    "${XRCOOP_ENET_DIR}/protocol.c"
    "${XRCOOP_ENET_DIR}/unix.c"
)

target_compile_features(xrCoop_core PUBLIC cxx_std_17)
set_target_properties(xrCoop_core PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)

target_include_directories(xrCoop_core
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}"           # coop_session.h & co.
    PRIVATE
        "${XRCOOP_ENET_DIR}/include"            # <enet/enet.h>: only coop_transport.cpp reaches it
)

# SEC-01: SecRandomCopyBytes needs Security.framework; kSecRandomDefault is a CoreFoundation symbol.
# CommonCrypto lives in libSystem and needs no extra link.
find_library(XRCOOP_SECURITY_FW Security REQUIRED)
find_library(XRCOOP_COREFOUNDATION_FW CoreFoundation REQUIRED)
target_link_libraries(xrCoop_core PUBLIC "${XRCOOP_SECURITY_FW}" "${XRCOOP_COREFOUNDATION_FW}")

if(NOT WIN32)
    # Clang ignores #pragma comment(lib, ...) with a warning; the platform links these itself on Windows.
    target_compile_options(xrCoop_core PRIVATE
        $<$<CXX_COMPILER_ID:AppleClang,Clang,GNU>:-Wno-unknown-pragmas>)
endif()

if(XRCOOP_STANDALONE)
    enable_testing()

    add_executable(coop_smoke tests/smoke_main.cpp)
    target_link_libraries(coop_smoke PRIVATE xrCoop_core)
    add_test(NAME coop_smoke COMMAND coop_smoke)

    # M1-B (NET-02): two separate OS processes exchange protocol-37 messages over ENet loopback.
    add_executable(coop_node_pair tests/pair_main.cpp)
    target_link_libraries(coop_node_pair PRIVATE xrCoop_core)
    add_test(NAME coop_m1b_pair
        COMMAND /bin/sh "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_m1b_pair.sh")
    set_tests_properties(coop_m1b_pair PROPERTIES
        ENVIRONMENT "M1B_BIN=$<TARGET_FILE:coop_node_pair>;M1B_PORT=44197")

    # Golden tests check byte-exact message
    # encoding and the NET-01 manifest hash regression. asserts must stay on in Release,
    # so NDEBUG is undefed for these targets only.
    add_executable(coop_test_wire tests/test_wire_serialization.cpp)
    target_link_libraries(coop_test_wire PRIVATE xrCoop_core)
    target_compile_options(coop_test_wire PRIVATE $<$<CXX_COMPILER_ID:AppleClang,Clang,GNU>:-UNDEBUG>)
    add_test(NAME coop_test_wire COMMAND coop_test_wire)

    add_executable(coop_test_manifest tests/test_manifest_hash.cpp)
    target_link_libraries(coop_test_manifest PRIVATE xrCoop_core)
    target_compile_options(coop_test_manifest PRIVATE $<$<CXX_COMPILER_ID:AppleClang,Clang,GNU>:-UNDEBUG>)
    add_test(NAME coop_test_manifest COMMAND coop_test_manifest)
endif()

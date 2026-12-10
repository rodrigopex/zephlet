cmake_minimum_required(VERSION 3.20.0)

# Exercise the real transfer state machine with a controlled clock and
# captured replies. The functional suites exercise Zephyr's UDP server.
find_package(Zephyr COMPONENTS unittest REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(zephlet_coap_replay_unit)

# Like Zephyr's unit_testing syscall stubs, no syscall wrapper is needed
# here; the frontend only uses address types and inline casts from net_ip.h.
if(NOT EXISTS "${APPLICATION_BINARY_DIR}/zephyr/include/generated/zephyr/syscalls/net_ip.h")
        file(TOUCH "${APPLICATION_BINARY_DIR}/zephyr/include/generated/zephyr/syscalls/net_ip.h")
endif()

get_filename_component(ZEPHLET_INFRA_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../.." ABSOLUTE)
if(NOT DEFINED ZEPHYR_NANOPB_MODULE_DIR)
        get_filename_component(ZEPHYR_NANOPB_MODULE_DIR "$ENV{ZEPHYR_BASE}/../modules/lib/nanopb"
                ABSOLUTE)
endif()

target_sources(testbinary PRIVATE
        src/main.c
        ${ZEPHLET_INFRA_ROOT}/frontends/coap/zephlet_coap_block2.c
)
target_include_directories(testbinary PRIVATE
        ${ZEPHLET_INFRA_ROOT}
        ${ZEPHLET_INFRA_ROOT}/frontends/coap/include
        ${ZEPHYR_NANOPB_MODULE_DIR}
)

# Unit builds don't load Zephlet's module Kconfig.
target_compile_definitions(testbinary PRIVATE
        ARCH_STACK_PTR_ALIGN=8
        CONFIG_NET_IPV4=1
        CONFIG_NET_IPV6=1
        CONFIG_NET_NAMESPACE_COMPAT_MODE=1
        CONFIG_COAP_SERVER_MESSAGE_SIZE=256
        CONFIG_COAP_SERVICE_OBSERVERS=1
        CONFIG_COAP_SERVICE_PENDING_MESSAGES=1
        CONFIG_ZEPHLETS_COAP_BLOCK2=1
        CONFIG_ZEPHLETS_COAP_BLOCK2_SIZE=16
        CONFIG_ZEPHLETS_COAP_BLOCK2_MAX_SIZE=32
        CONFIG_ZEPHLETS_COAP_BLOCK2_ENTRIES=1
        CONFIG_ZEPHLETS_COAP_BLOCK2_PEERS=1
        CONFIG_ZEPHLETS_COAP_BLOCK2_READ_GUARDS=4
        CONFIG_ZEPHLETS_COAP_BLOCK2_START_GUARDS=4
        CONFIG_ZEPHLETS_COAP_BLOCK2_LIFETIME_MS=10000
        CONFIG_ZEPHLETS_COAP_BLOCK2_ABSOLUTE_MS=247000
)

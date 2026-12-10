cmake_minimum_required(VERSION 3.20.0)

get_filename_component(infra "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(fixtures "${infra}/tests/coap_functional/zephlets")
set_property(GLOBAL PROPERTY PROTO_FILES_LIST)
list(APPEND EXTRA_ZEPHYR_MODULES "${infra}" "${fixtures}/blob")

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(zephlet_coap_arm_stack)

list(APPEND CMAKE_MODULE_PATH ${ZEPHYR_BASE}/modules/nanopb)
include(nanopb)
set(NANOPB_OPTIONS "--c-style")
get_property(proto_files GLOBAL PROPERTY PROTO_FILES_LIST)
set(saved_source_dir "${CMAKE_CURRENT_SOURCE_DIR}")
set(CMAKE_CURRENT_SOURCE_DIR "${fixtures}")
zephyr_nanopb_sources(app ${proto_files})
set(CMAKE_CURRENT_SOURCE_DIR "${saved_source_dir}")

target_sources(app PRIVATE src/main.c)

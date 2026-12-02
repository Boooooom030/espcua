cmake_minimum_required(VERSION 3.16)

# Default to esp32p4 target for ESP32-P4 IP-KVM
if(NOT IDF_TARGET)
    set(IDF_TARGET esp32p4)
endif()

# Board profile selector: p4-nano-wifi6-db (default) | p4-nano-c6-v1 | p4-nano-c6-v3
if(NOT DEFINED BOARD)
    set(BOARD "p4-nano-wifi6-db")
endif()

# Layer board profile and optional git-ignored sdkconfig.local on top of sdkconfig.defaults
if(NOT DEFINED SDKCONFIG_DEFAULTS)
    set(SDKCONFIG_DEFAULTS "sdkconfig.defaults")
    if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/boards/${BOARD}.defaults")
        list(APPEND SDKCONFIG_DEFAULTS "boards/${BOARD}.defaults")
    else()
        message(FATAL_ERROR "Unknown BOARD='${BOARD}'. Expected: p4-nano-wifi6-db, p4-nano-c6-v1, or p4-nano-c6-v3")
    endif()
    if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.local")
        list(APPEND SDKCONFIG_DEFAULTS "sdkconfig.local")
    endif()
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(espcua)

cmake_minimum_required(VERSION 3.16)

# Default to esp32p4 target for ESP32-P4 IP-KVM
if(NOT IDF_TARGET)
    set(IDF_TARGET esp32p4)
endif()

# Automatically layer git-ignored sdkconfig.local on top of sdkconfig.defaults when present
if(NOT DEFINED SDKCONFIG_DEFAULTS)
    set(SDKCONFIG_DEFAULTS "sdkconfig.defaults")
    if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.local")
        list(APPEND SDKCONFIG_DEFAULTS "sdkconfig.local")
    endif()
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(espcua)

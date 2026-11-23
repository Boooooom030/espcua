cmake_minimum_required(VERSION 3.16)

# Default to esp32p4 target for ESP32-P4 IP-KVM
if(NOT IDF_TARGET)
    set(IDF_TARGET esp32p4)
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(espcua)

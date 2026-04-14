cmake_minimum_required(VERSION 3.16)

# Set target chip before including the IDF toolchain file
set(IDF_TARGET "esp32c6")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

project(phantom_core)

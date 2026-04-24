cmake_minimum_required(VERSION 3.13)

include($ENV{PICO_SDK_PATH}/external/pico_sdk_import.cmake)

project(pico_node C CXX ASM)
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)

set(PICO_BOARD pico_w)
pico_sdk_init()

add_executable(pico_node
        pico_node.c
        )

target_link_libraries(pico_node
        pico_stdlib
        hardware_pwm
        hardware_adc
        pico_cyw43_arch_lwip_threadsafe_background
        )

pico_add_extra_outputs(pico_node)

target_include_directories(pico_node PRIVATE ${CMAKE_CURRENT_LIST_DIR})

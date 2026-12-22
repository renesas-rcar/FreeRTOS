#
# Copyright (c) 2025 Renesas Electronics Corporation
#
# SPDX-License-Identifier: MIT
#

set(app_name "cpp_app")
set(CMAKE_LINKER "arm-none-eabi-g++")
add_executable(${app_name}
    main.cc
)

target_compile_definitions(${app_name}
    PUBLIC
        LIBRARY_LOG_LEVEL=${SAMPLE_APP_LOG_LEVEL}
)

# Essential libraries to link with
target_link_libraries(${app_name}
    freertos_bsp m
)

# Add output program address map file
target_link_options(${app_name}
    PUBLIC
        -Wl,-Map=${CMAKE_CURRENT_BINARY_DIR}/${app_name}.map
)

convert_bin_to_srec(${app_name})

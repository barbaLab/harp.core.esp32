cmake_minimum_required(VERSION 3.16)

set(HARP_SRCS
    src/core_registers.cpp
    src/harp_c_app.cpp
    src/harp_core.cpp
    src/harp_synchronizer.cpp
    src/network_manager.cpp
    src/nvs_reg_storage.cpp
)

set(HARP_REQUIRES
    esp_driver_gpio
    esp_driver_uart
    esp_driver_rmt
    esp_timer
    esp_system
    esp_event
    esp_netif
    esp_wifi
    esp_ringbuf
    lwip
    nvs_flash
    efuse
)

set(HARP_INCLUDE_DIRS "include")

if(CONFIG_BT_ENABLED)
    list(APPEND HARP_SRCS src/bt_log_bridge.c)
endif()

if(CONFIG_HARP_TRANSPORT_USB)
    list(APPEND HARP_SRCS src/transport/usb_descriptors.c)
    list(APPEND HARP_INCLUDE_DIRS "include/transport/usb")
endif()

if(CONFIG_HARP_TRANSPORT_UART)
    list(APPEND HARP_SRCS src/transport/uart_bridge.cpp)
    list(APPEND HARP_INCLUDE_DIRS "include/transport/uart")
endif()

idf_component_register(
    SRCS          ${HARP_SRCS}
    INCLUDE_DIRS  ${HARP_INCLUDE_DIRS}
    REQUIRES      ${HARP_REQUIRES}
)

if (CONFIG_BT_ENABLED)
    idf_component_optional_requires(PUBLIC bt)
endif()

if(CONFIG_HARP_TRANSPORT_USB)
    idf_component_optional_requires(PUBLIC esp_tinyusb)
endif()

# # ESP-IDF adds -Wno-old-style-declaration (C-only) to all compile units including
# # C++, and -fuse-cxa-atexit (C++-only) to all units including C. With -Werror these
# # become fatal. Suppress -Werror per language to work around this.
target_compile_options(${COMPONENT_LIB} PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-Wno-error>
)
set_source_files_properties(
    "src/transport/usb_descriptors.c"
    PROPERTIES
        COMPILE_FLAGS "-Wno-error"
)

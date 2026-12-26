cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(xbox_nano_bridge)

target_sources(app PRIVATE
    src/main.c
    src/bridge_state.c
    src/nano_hid.c
    src/ble_central.c
    src/usb_xinput.c
)

target_sources_ifdef(CONFIG_BRIDGE_DISPLAY app PRIVATE
    src/display_ui.c
)

target_sources_ifdef(CONFIG_SHELL app PRIVATE
    src/shell_cmds.c
)

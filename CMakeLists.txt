# Copyright (c) 2025 FredForte
# SPDX-License-Identifier: MIT

zephyr_include_directories(include)

if(CONFIG_ZMK_BATTERY_NRF_VDDH_NO_OS OR CONFIG_INPUT_ANALOG_AXIS_HIRES)
    zephyr_library()
    zephyr_library_sources_ifdef(CONFIG_ZMK_BATTERY_NRF_VDDH_NO_OS drivers/sensor/battery_nrf_vddh_no_os.c)
    zephyr_library_sources_ifdef(CONFIG_INPUT_ANALOG_AXIS_HIRES drivers/input/input_analog_axis_hires.c)
    zephyr_library_sources_ifdef(CONFIG_INPUT_ANALOG_AXIS_HIRES_SETTINGS drivers/input/input_analog_axis_hires_settings.c)
    zephyr_library_sources_ifdef(CONFIG_INPUT_ANALOG_AXIS_HIRES_SHELL drivers/input/input_analog_axis_hires_shell.c)
endif()

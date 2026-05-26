cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})

project(mcu)

target_sources(app PRIVATE
        src/main.c
        src/imu.c
        src/vfd.c
        src/chart_player.c
        src/monitor_display.c
        src/char_test_display.c
        src/codex_notify_display.c
        src/quasar_chart.c
        src/ble.c
        src/buttons.c
)

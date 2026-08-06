# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(blinky)

target_sources(app PRIVATE
  src/main.c
  src/analog.c
  src/ble_out.c
  src/pwm_groups.c
  src/session.c
  src/temperature.c
)

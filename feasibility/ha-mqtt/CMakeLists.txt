# SPDX-License-Identifier: Apache-2.0
# Feasibility prototype (throwaway): Home Assistant connection (WiFi, MQTT).

cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(feasibility_ha_mqtt)

target_sources(app PRIVATE src/main.cpp)

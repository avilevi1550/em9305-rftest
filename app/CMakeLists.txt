# Copyright (c) 2026 Avi Levi
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)

# Pick up the em9305-rftest module (the parent directory) without a west
# manifest entry.
list(APPEND ZEPHYR_EXTRA_MODULES ${CMAKE_CURRENT_SOURCE_DIR}/..)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(em9305_rftest_app)

target_sources(app PRIVATE src/main.c)

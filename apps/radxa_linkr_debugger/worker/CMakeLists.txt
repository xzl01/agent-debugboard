# SPDX-License-Identifier: LGPL-3.0-or-later
cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(linkr_worker)
target_include_directories(app PRIVATE ../src)
target_sources(app PRIVATE main.c)

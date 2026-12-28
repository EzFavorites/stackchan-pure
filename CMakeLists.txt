cmake_minimum_required(VERSION 3.16)

# C/ESP-IDF replacement firmware for StackChan CoreS3.
#
# Inspired by andymai/stackchan-kai (Rust); this project is a clean-slate
# pure-C ESP-IDF firmware reusing the upstream C/C++ board drivers
# (xiaozhi-esp32 CoreS3 audio path + StackChan hardware HAL). The web
# dashboard lives in ./web and is maintained in this repository.
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(stackchan-pure)

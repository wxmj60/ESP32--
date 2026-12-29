# ESP32-S3 WiFi + Bluetooth 打印桥接器
# 将有线的 USB 打印机转为可通过 WiFi(TCP/9100、Web) 或蓝牙 SPP 接入的无线打印机
cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(esp32_s3_print_bridge)

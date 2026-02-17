# Sistema de Medición de Ciclos - ESP32 WROVER Kit
# Adaptado de ESP32-S3 para compatibilidad con ESP32 clásico

cmake_minimum_required(VERSION 3.16)

set(EXTRA_COMPONENT_DIRS $ENV{IDF_PATH}/examples/common_components/protocol_examples_common)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(machine_cycle_esp32)

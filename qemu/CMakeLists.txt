cmake_minimum_required(VERSION 3.16)
set(IDF_TARGET esp32s3)
set(EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/../main"
    "$ENV{IDF_PATH}/examples/common_components/protocol_examples_common")
set(SDKCONFIG_DEFAULTS "../sdkconfig.defaults;sdkconfig.defaults")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(remotebird_qemu)

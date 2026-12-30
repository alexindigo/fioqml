# SPDX-License-Identifier: LGPL-3.0-or-later
cmake_minimum_required(VERSION 3.24)
project(fio_installed_consumer LANGUAGES CXX)
find_package(Qt6 6.8 REQUIRED COMPONENTS Quick Qml)
qt_standard_project_setup(REQUIRES 6.8)
qt_add_executable(installed-consumer main.cpp)
target_link_libraries(installed-consumer PRIVATE Qt6::Quick Qt6::Qml)
target_compile_options(installed-consumer PRIVATE -Wall -Wextra -Wpedantic)
qt_add_resources(installed-consumer app PREFIX "/" FILES Main.qml)

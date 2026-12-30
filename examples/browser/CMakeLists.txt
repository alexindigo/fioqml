# SPDX-License-Identifier: LGPL-3.0-or-later
qt_add_executable(fioqml-browser main.cpp)
target_link_libraries(fioqml-browser PRIVATE Qt6::Quick Qt6::QuickControls2)
target_compile_options(fioqml-browser PRIVATE -Wall -Wextra -Wpedantic)
qt_add_resources(fioqml-browser browser PREFIX "/browser"
    FILES Main.qml FileList.qml Operations.qml)
add_dependencies(fioqml-browser fioqmlplugin)

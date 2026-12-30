# SPDX-License-Identifier: LGPL-3.0-or-later
cmake_minimum_required(VERSION 3.24)
project(fioqml VERSION 0.1.0 LANGUAGES CXX)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "fioqml requires Linux")
endif()

include(GNUInstallDirs)
include(CTest)
find_package(Qt6 6.8 REQUIRED COMPONENTS Core Qml)
qt_standard_project_setup(REQUIRES 6.8)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(fioqml SHARED)
add_library(fioqml::fioqml ALIAS fioqml)
qt_add_qml_module(fioqml URI Fio VERSION 1.0
    NO_PLUGIN_OPTIONAL
    OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/qml/Fio"
    SOURCES src/core/location.h src/core/location.cpp src/core/entry.h src/core/entry.cpp
    src/core/revision.h src/core/revision.cpp
    src/io/fileoperation.h src/io/fileoperation.cpp
    src/qml/files.h src/qml/files.cpp
    src/directory/directorymodel.h src/directory/directorymodel.cpp
    src/directory/pathwatcher.h src/directory/pathwatcher.cpp)
target_sources(fioqml PRIVATE
    src/core/typerules.h src/core/typerules.cpp src/core/nameorder.h src/core/nameorder.cpp
    src/core/sys.h src/core/sys.cpp src/core/mounttable.h src/core/mounttable.cpp
    src/io/keyedqueue.h src/io/readpool.h src/io/readpool.cpp)
target_sources(fioqml PRIVATE
    src/core/place.h src/core/place.cpp src/core/operationresult.h src/core/operationresult.cpp
    src/io/task.h src/io/task.cpp src/io/facts.h src/io/facts.cpp src/io/query.h src/io/query.cpp
    src/io/reading.h src/io/reading.cpp)
target_sources(fioqml PRIVATE
    src/core/change.h src/core/change.cpp
    src/directory/modelregistry.h src/directory/modelregistry.cpp
    src/operations/makefolder.h src/operations/makefolder.cpp
    src/operations/rename.h src/operations/rename.cpp
    src/io/changepool.h src/io/changepool.cpp src/io/writing.h src/io/writing.cpp
    src/core/reconcile.h src/core/reconcile.cpp
    src/operations/renamenoreplace.h src/operations/renamenoreplace.cpp)
target_sources(fioqml PRIVATE
    src/operations/entrybatch.h src/operations/entrybatch.cpp
    src/operations/kio_trash.h src/operations/kio_trash.cpp
    src/operations/trashfolders.h src/operations/trashfolders.cpp
    src/operations/trashrecord.h src/operations/trashrecord.cpp
    src/operations/trash.h src/operations/trash.cpp)
target_sources(fioqml PRIVATE src/operations/remove.h src/operations/remove.cpp)
target_sources(fioqml PRIVATE src/core/kio_stat.h src/core/kio_stat.cpp
    src/core/kio_readlink.h src/core/kio_readlink.cpp
    src/directory/kio_names.h src/directory/kio_names.cpp
    src/directory/scan.h src/directory/scan.cpp)
target_sources(fioqml PRIVATE src/directory/projection.h src/directory/projection.cpp
    src/directory/listingdiff.h src/directory/listingdiff.cpp)
target_sources(fioqml PRIVATE
    src/directory/kio_modelnotifications.h src/directory/kio_modelnotifications.cpp
    src/directory/projectionworker.h src/directory/projectionworker.cpp
    src/directory/directoryservices.h src/directory/directoryservices.cpp)
target_sources(fioqml PRIVATE
    src/directory/watchhub.h src/directory/watchhub.cpp
    src/directory/folderwatch.h src/directory/folderwatch.cpp
    src/directory/pathchain.h src/directory/pathchain.cpp)
target_sources(fioqml PRIVATE
    src/directory/watchsupport.h src/directory/watchsupport.cpp
    src/directory/pathstamp.h src/directory/pathstamp.cpp)
target_link_libraries(fioqml PUBLIC Qt6::Core Qt6::Qml)
target_include_directories(fioqml PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>"
    PRIVATE src/core src/qml src/directory)
target_compile_options(fioqml PRIVATE -Wall -Wextra -Wpedantic)
set_target_properties(fioqml PROPERTIES VERSION "${PROJECT_VERSION}" SOVERSION 0)

set(FIO_QML_INSTALL_DIR "${CMAKE_INSTALL_LIBDIR}/qt6/qml")
set_target_properties(fioqmlplugin PROPERTIES INSTALL_RPATH "$ORIGIN/../../..")
install(TARGETS fioqml LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}")
install(TARGETS fioqmlplugin LIBRARY DESTINATION "${FIO_QML_INSTALL_DIR}/Fio")
install(FILES "${CMAKE_BINARY_DIR}/qml/Fio/qmldir"
    "${CMAKE_BINARY_DIR}/qml/Fio/fioqml.qmltypes" DESTINATION "${FIO_QML_INSTALL_DIR}/Fio")
install(FILES README.md UPSTREAM.md CHANGELOG.md DESTINATION "${CMAKE_INSTALL_DOCDIR}")
install(FILES COPYING COPYING.LESSER DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/fioqml")

option(FIO_BUILD_EXAMPLES "Build the browser example" OFF)
option(FIO_MOUNT_TESTS "Test operations on prepared guest filesystems" OFF)
if(FIO_BUILD_EXAMPLES OR BUILD_TESTING)
    find_package(Qt6 6.8 REQUIRED COMPONENTS Quick QuickControls2)
endif()
if(FIO_BUILD_EXAMPLES)
    add_subdirectory(examples/browser)
endif()

if(BUILD_TESTING)
    target_compile_definitions(fioqml PRIVATE FIO_TESTING)
    find_package(Qt6 6.8 REQUIRED COMPONENTS Test)
    add_subdirectory(tests)
endif()

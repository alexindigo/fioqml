function(fio_test name)
    qt_add_executable(test_${name} test_${name}.cpp)
    target_link_libraries(test_${name} PRIVATE fioqml Qt6::Test)
    target_compile_options(test_${name} PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME ${name} COMMAND test_${name})
    set_tests_properties(${name} PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QML_IMPORT_PATH=${CMAKE_BINARY_DIR}/qml")
endfunction()

fio_test(module)
fio_test(location)
target_compile_definitions(test_location PRIVATE FIO_SOURCE_DIR="${PROJECT_SOURCE_DIR}/src")
fio_test(mounts)
fio_test(readpool)
target_compile_definitions(test_readpool PRIVATE FIO_TESTING)
fio_test(changepool)
fio_test(scan)
target_compile_definitions(test_scan PRIVATE FIO_TESTING)
fio_test(rules)
fio_test(projection)
fio_test(model)
fio_test(watch)
fio_test(modelwatch)
fio_test(pathwatcher)
fio_test(operation)
target_compile_definitions(test_operation PRIVATE FIO_TESTING)
fio_test(facts)
target_compile_definitions(test_facts PRIVATE FIO_TESTING)
fio_test(reading)
target_compile_definitions(test_reading PRIVATE FIO_TESTING)
set_tests_properties(reading PROPERTIES TIMEOUT 120)
fio_test(writing)
target_compile_definitions(test_writing PRIVATE FIO_TESTING)
fio_test(rename)
target_compile_definitions(test_rename PRIVATE FIO_TESTING)
set_tests_properties(rename PROPERTIES TIMEOUT 1800)
fio_test(trash)
target_compile_definitions(test_trash PRIVATE FIO_TESTING)
set_tests_properties(trash PROPERTIES TIMEOUT 1800)
fio_test(remove)
target_compile_definitions(test_remove PRIVATE FIO_TESTING)
# Mounting needs no root in a private namespace; there only these cases run.
add_test(NAME remove_mounts COMMAND unshare --user --map-root-user --mount
    $<TARGET_FILE:test_remove> refuseMounts)
set_tests_properties(remove_mounts PROPERTIES ENVIRONMENT "FIO_TEST_PRIVATE_MOUNTS=1")
set_tests_properties(remove remove_mounts PROPERTIES TIMEOUT 600)
if(FIO_MOUNT_TESTS)
    target_compile_definitions(test_writing PRIVATE FIO_MOUNT_TESTS)
    target_compile_definitions(test_rename PRIVATE FIO_MOUNT_TESTS)
    target_compile_definitions(test_trash PRIVATE FIO_MOUNT_TESTS)
    target_compile_definitions(test_remove PRIVATE FIO_MOUNT_TESTS)
else()
    # The delete test only works below a workspace; without the mounts it gets its own.
    set(workspace "${CMAKE_BINARY_DIR}/remove-test")
    file(MAKE_DIRECTORY "${workspace}/tmp" "${workspace}/home/data")
    set_property(TEST remove remove_mounts APPEND PROPERTY ENVIRONMENT
        "FIO_TEST_WORKSPACE=${workspace}" "TMPDIR=${workspace}/tmp"
        "HOME=${workspace}/home" "XDG_DATA_HOME=${workspace}/home/data")
endif()
set_tests_properties(changepool PROPERTIES TIMEOUT 120)
set_tests_properties(writing PROPERTIES TIMEOUT 600)
set_tests_properties(operation facts PROPERTIES TIMEOUT 120)
set_tests_properties(pathwatcher PROPERTIES TIMEOUT 120)
set_tests_properties(modelwatch PROPERTIES TIMEOUT 120)
set_tests_properties(watch PROPERTIES TIMEOUT 120)

find_package(PkgConfig REQUIRED)
pkg_check_modules(FUSE3 REQUIRED IMPORTED_TARGET fuse3>=3.12)
add_executable(hangfs hangfs/main.cpp)
target_link_libraries(hangfs PRIVATE PkgConfig::FUSE3)
target_compile_options(hangfs PRIVATE -Wall -Wextra -Wpedantic)
add_executable(nolinksfs nolinksfs/main.cpp)
target_link_libraries(nolinksfs PRIVATE PkgConfig::FUSE3)
target_compile_options(nolinksfs PRIVATE -Wall -Wextra -Wpedantic)
fio_test(hang)
add_dependencies(test_hang hangfs)
target_compile_definitions(test_hang PRIVATE HANGFS_PROGRAM="$<TARGET_FILE:hangfs>")
set_tests_properties(hang PROPERTIES TIMEOUT 120)

fio_test(consumer)
target_link_libraries(test_consumer PRIVATE Qt6::Quick Qt6::QuickControls2)
qt_add_resources(test_consumer consumer PREFIX "/browser"
    BASE "${PROJECT_SOURCE_DIR}/examples/browser"
    FILES "${PROJECT_SOURCE_DIR}/examples/browser/FileList.qml"
    "${PROJECT_SOURCE_DIR}/examples/browser/Main.qml"
    "${PROJECT_SOURCE_DIR}/examples/browser/Operations.qml")
qt_add_resources(test_consumer consumer_window PREFIX "/tests" FILES consumer.qml)
set_tests_properties(consumer PROPERTIES TIMEOUT 120)

fio_test(operations_qml)
target_compile_definitions(test_operations_qml PRIVATE FIO_TESTING)
target_link_libraries(test_operations_qml PRIVATE Qt6::Quick Qt6::QuickControls2)
qt_add_resources(test_operations_qml browser PREFIX "/browser"
    BASE "${PROJECT_SOURCE_DIR}/examples/browser"
    FILES "${PROJECT_SOURCE_DIR}/examples/browser/FileList.qml"
    "${PROJECT_SOURCE_DIR}/examples/browser/Main.qml"
    "${PROJECT_SOURCE_DIR}/examples/browser/Operations.qml")
set_tests_properties(operations_qml PROPERTIES TIMEOUT 120)

qt_add_executable(test_install test_install.cpp)
target_link_libraries(test_install PRIVATE Qt6::Test)
target_compile_options(test_install PRIVATE -Wall -Wextra -Wpedantic)
target_compile_definitions(test_install PRIVATE
    FIO_BUILD_DIR="${CMAKE_BINARY_DIR}" FIO_SOURCE_DIR="${PROJECT_SOURCE_DIR}"
    FIO_QT6_DIR="${Qt6_DIR}" FIO_LIBDIR="${CMAKE_INSTALL_LIBDIR}" FIO_QMLDIR="${FIO_QML_INSTALL_DIR}"
    FIO_DOCDIR="${CMAKE_INSTALL_DOCDIR}" FIO_DATADIR="${CMAKE_INSTALL_DATADIR}")
add_dependencies(test_install fioqmlplugin)
if(FIO_BUILD_EXAMPLES)
    add_dependencies(test_install fioqml-browser)
    target_compile_definitions(test_install PRIVATE FIO_BROWSER_PROGRAM="$<TARGET_FILE:fioqml-browser>")
endif()
add_test(NAME install COMMAND test_install)
# It hides the build tree's module from every other test.
set_tests_properties(install PROPERTIES RUN_SERIAL TRUE TIMEOUT 120 ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

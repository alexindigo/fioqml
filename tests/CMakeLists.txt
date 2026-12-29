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

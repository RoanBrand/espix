cmake_minimum_required(VERSION 3.22)
project(espixBasic LANGUAGES C)

add_executable(basic src/main.c src/terminal.c src/basic.c)
target_compile_features(basic PRIVATE c_std_11)
target_compile_options(basic PRIVATE -Wall -Wextra)
target_link_libraries(basic PRIVATE m)

if(ESPIX_UAPP)
    target_compile_options(basic PRIVATE -Os)
    if(ESPIX_TARGET STREQUAL "esp32s3")
        # A dynamically linked S3 app requires the board's exact libc build ID.
        target_link_options(basic PRIVATE -static)
    endif()
endif()

if(NOT CMAKE_CROSSCOMPILING)
    include(CTest)
    if(BUILD_TESTING)
        find_package(Python3 QUIET COMPONENTS Interpreter)
        if(Python3_Interpreter_FOUND)
            add_test(NAME terminal
                COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/terminal.py" "$<TARGET_FILE:basic>")
            add_test(NAME language
                COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/language.py" "$<TARGET_FILE:basic>")
        endif()
    endif()
endif()

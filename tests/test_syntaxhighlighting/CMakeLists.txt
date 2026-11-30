cmake_minimum_required(VERSION 3.21)

set(CMAKE_INCLUDE_CURRENT_DIR ON)
find_package(Qt6 REQUIRED COMPONENTS Core Gui Test)

add_executable(test_syntaxhighlighting test_syntaxhighlighting.cpp)
target_include_directories(test_syntaxhighlighting PRIVATE ../../src)
target_link_libraries(test_syntaxhighlighting PRIVATE Qt6::Core Qt6::Gui Qt6::Test VTextEdit)
if(WIN32)
    add_custom_command(TARGET test_syntaxhighlighting POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:VTextEdit>
            $<TARGET_FILE_DIR:test_syntaxhighlighting>
    )
endif()
add_test(NAME test_syntaxhighlighting COMMAND test_syntaxhighlighting)

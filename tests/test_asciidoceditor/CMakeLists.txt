cmake_minimum_required(VERSION 3.21)

find_package(Qt6 6.9 REQUIRED COMPONENTS Core Gui Widgets Test)

add_executable(test_asciidoceditor
    test_asciidoceditor.cpp test_asciidoceditor.h
)
target_include_directories(test_asciidoceditor PRIVATE ../../src/include)
target_link_libraries(test_asciidoceditor PRIVATE
    Qt::Core
    Qt::Gui
    Qt::Test
    Qt::Widgets
    VTextEdit
)
if(WIN32)
    # Also refresh the DLL when only the shared library changed.
    add_custom_target(test_asciidoceditor_copy_dll
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:test_asciidoceditor>"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:VTextEdit>" "$<TARGET_FILE_DIR:test_asciidoceditor>"
        DEPENDS VTextEdit
        VERBATIM
    )
    add_dependencies(test_asciidoceditor test_asciidoceditor_copy_dll)
endif()
add_test(NAME test_asciidoceditor COMMAND test_asciidoceditor)

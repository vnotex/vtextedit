cmake_minimum_required(VERSION 3.12)

set(CMAKE_INCLUDE_CURRENT_DIR ON)

set(QT_DEFAULT_MAJOR_VERSION 6 CACHE STRING "Qt version to use (5 or 6), defaults to 6")
find_package(Qt${QT_DEFAULT_MAJOR_VERSION} REQUIRED COMPONENTS Core Gui Widgets Test)

set(SRC_FOLDER ../../src)

# Links the shared library and uses only exported API: the closure needed here
# (VRichTextEditor, VTextEdit, TextEditInputMode, all input mode factories and
# KateVi) is too large to enumerate as sources.
add_executable(test_richtexteditor
    test_richtexteditor.cpp test_richtexteditor.h
)
target_include_directories(test_richtexteditor PRIVATE
    ..
    ${SRC_FOLDER}
    ${SRC_FOLDER}/include
)
target_link_libraries(test_richtexteditor PRIVATE
    Qt::Core
    Qt::Gui
    Qt::Test
    Qt::Widgets
    VTextEdit
)
if(WIN32)
    add_custom_target(test_richtexteditor_copy_dll
        COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:VTextEdit>
            "${CMAKE_CURRENT_BINARY_DIR}"
        DEPENDS VTextEdit
    )
    add_dependencies(test_richtexteditor test_richtexteditor_copy_dll)
endif()
add_test(NAME test_richtexteditor COMMAND test_richtexteditor)

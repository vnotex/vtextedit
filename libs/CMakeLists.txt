add_subdirectory(syntax-highlighting)
add_subdirectory(katevi)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
add_subdirectory(cmark)

# Only the in-memory parser and scanners. Upstream's project builds a CLI and
# enables optional PDF, C++23 highlighting, tests and benchmarks by default.
add_library(VAsciiQuack STATIC asciiquack/parser.cpp asciiquack/block_scanner_hand.c)
set_target_properties(VAsciiQuack PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_include_directories(VAsciiQuack SYSTEM PUBLIC asciiquack)
target_compile_definitions(VAsciiQuack PUBLIC
    ASCIIQUACK_USE_SCANNER ASCIIQUACK_SCANNER_PARSER
    ASCIIQUACK_USE_INLINE_SCANNER ASCIIQUACK_HAND_BLOCK_SCANNER
)
if(MSVC)
    target_compile_options(VAsciiQuack PRIVATE /utf-8)
endif()
install(FILES asciiquack/LICENSE DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/VTextEdit
        RENAME asciiquack-LICENSE)

add_subdirectory(sonnet)

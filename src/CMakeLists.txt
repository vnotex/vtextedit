cmake_minimum_required(VERSION 3.21)
# This nested project() overrides PROJECT_VERSION for this directory scope, so it
# — not the root CMakeLists.txt — is what the SOVERSION at the bottom of this file
# actually reads. The two declarations MUST be bumped together; bumping only the
# root leaves the installed library carrying the previous soname.
project(VTextEdit VERSION 18.0.0 LANGUAGES C CXX)

set(CMAKE_INCLUDE_CURRENT_DIR ON)

find_package(Qt6 6.9 REQUIRED COMPONENTS Core Gui Network Svg Widgets LinguistTools Core5Compat)

# The source-indexed concealment adapter requires version-matched private headers.
if(NOT TARGET Qt6::GuiPrivate)
    find_package(Qt6GuiPrivate QUIET)
endif()
if(NOT TARGET Qt6::GuiPrivate)
    message(FATAL_ERROR "VTextEdit requires matching Qt Gui private development headers for inline concealment.")
endif()

qt_standard_project_setup()

set(LIBS_FOLDER "../libs")

set(TRANS_FILES
    data/translations/vtextedit_zh_CN.ts
    data/translations/vtextedit_ja.ts
    data/translations/vtextedit_ko.ts
)
qt_add_translation(QM_FILES ${TRANS_FILES})

# Explicitly-invoked target to refresh the .ts catalogs from the sources.
# Not part of ALL: run it deliberately with
#   cmake --build <builddir> --target update_translations
if (TARGET Qt6::lupdate)
    add_custom_target(update_translations
        COMMAND Qt6::lupdate
                -locations relative -no-obsolete -I ${CMAKE_CURRENT_SOURCE_DIR}/include
                ${CMAKE_CURRENT_SOURCE_DIR}
                ${CMAKE_CURRENT_SOURCE_DIR}/../demo/main.cpp
                -ts ${TRANS_FILES}
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        COMMENT "Updating .ts translation catalogs"
        VERBATIM)
endif()

add_library(VTextEdit SHARED
    ${QM_FILES}
    data/themes/theme.qrc
    ${LIBS_FOLDER}/sonnet/src/core/trigrams.qrc
    include/vtextedit/asciidocdocument.h
    include/vtextedit/asciidoceditorconfig.h
    include/vtextedit/vasciidoceditor.h
    asciidoceditor/asciidocdocument.cpp
    asciidoceditor/asciidocparser.cpp asciidoceditor/asciidocparser.h
    asciidoceditor/asciidochighlighter.cpp asciidoceditor/asciidochighlighter.h
    asciidoceditor/asciidocfoldingprovider.cpp asciidoceditor/asciidocfoldingprovider.h
    asciidoceditor/asciidocediting.cpp asciidoceditor/asciidocediting.h
    asciidoceditor/asciidocpreview.cpp asciidoceditor/asciidocpreview.h
    asciidoceditor/asciidoctablepreviewadapter.cpp asciidoceditor/asciidoctablepreviewadapter.h
    asciidoceditor/asciidoctableserializer.cpp asciidoceditor/asciidoctableserializer.h
    asciidoceditor/vasciidoceditor.cpp
    include/vtextedit/blocksegment.h
    include/vtextedit/codeblockhighlighter.h
    include/vtextedit/global.h
    include/vtextedit/htmlimgscanner.h
    include/vtextedit/htmltablescanner.h
    include/vtextedit/lrucache.h
    include/vtextedit/markdowneditorconfig.h
    include/vtextedit/markdownutils.h
    include/vtextedit/orderedintset.h
    include/vtextedit/markdowndocument.h
    include/vtextedit/markdowntext.h
    include/vtextedit/markdownhighlighter.h
    include/vtextedit/markdownhighlighterdata.h
    include/vtextedit/preview.h
    include/vtextedit/previewdata.h
    include/vtextedit/previewmgr.h
    include/vtextedit/previewwidget.h
    include/vtextedit/richtexteditorconfig.h
    include/vtextedit/spellchecker.h
    include/vtextedit/syntaxhighlighting.h
    include/vtextedit/textblockdata.h
    include/vtextedit/texteditorconfig.h
    include/vtextedit/texteditutils.h
    include/vtextedit/textrange.h
    include/vtextedit/textutils.h
    include/vtextedit/theme.h
    include/vtextedit/viconfig.h
    include/vtextedit/vmarkdowneditor.h
    include/vtextedit/vrichtexteditor.h
    include/vtextedit/vsyntaxhighlighter.h
    include/vtextedit/vtextedit.h
    include/vtextedit/vtextedit_export.h
    include/vtextedit/vtexteditor.h
    inputmode/abstractinputmode.cpp inputmode/abstractinputmode.h
    inputmode/abstractinputmodefactory.h
    inputmode/inputmodeeditorinterface.h
    inputmode/inputmodemgr.cpp inputmode/inputmodemgr.h
    inputmode/normalinputmode.cpp inputmode/normalinputmode.h
    inputmode/normalinputmodefactory.cpp inputmode/normalinputmodefactory.h
    inputmode/texteditinputmode.cpp inputmode/texteditinputmode.h
    inputmode/viinputmode.cpp inputmode/viinputmode.h
    inputmode/viinputmodefactory.cpp inputmode/viinputmodefactory.h
    inputmode/vscodeinputmode.cpp inputmode/vscodeinputmode.h
    inputmode/vscodeinputmodefactory.cpp inputmode/vscodeinputmodefactory.h
    markdowneditor/codeblockhighlighter.cpp
    markdowneditor/documentresourcemgr.cpp markdowneditor/documentresourcemgr.h
    markdowneditor/editormarkdownhighlighter.cpp markdowneditor/editormarkdownhighlighter.h
    markdowneditor/editorpreviewmgr.cpp markdowneditor/editorpreviewmgr.h
    markdowneditor/headingsourcenumberer.cpp markdowneditor/headingsourcenumberer.h
    markdowneditor/markdownfoldingprovider.cpp markdowneditor/markdownfoldingprovider.h
    markdowneditor/ksyntaxcodeblockhighlighter.cpp markdowneditor/ksyntaxcodeblockhighlighter.h
    markdowneditor/markdowneditorconfig.cpp
    markdowneditor/markdownhighlightblockdata.h
    markdowneditor/markdownhighlighterresult.cpp markdowneditor/markdownhighlighterresult.h
    markdowneditor/markdowndocument.cpp
    markdowneditor/markdownhighlighter.cpp
    markdowneditor/markdownparser.cpp markdowneditor/markdownparser.h
    markdowneditor/cmarkadapter.cpp markdowneditor/cmarkadapter.h
    markdowneditor/markdownastwalker.cpp markdowneditor/markdownastwalker.h
    markdowneditor/hlformatresolver.cpp markdowneditor/hlformatresolver.h
    markdowneditor/interactivepreviewhost.cpp markdowneditor/interactivepreviewhost.h
    markdowneditor/preview.cpp
    markdowneditor/previewbuilder.h
    markdowneditor/previewfromast.cpp markdowneditor/previewfromast.h
    markdowneditor/previewlogging.cpp markdowneditor/previewlogging.h
    markdowneditor/previewdata.cpp
    markdowneditor/previewmgr.cpp
    markdowneditor/previewwidget.cpp
    markdowneditor/markdowntablepreviewadapter.cpp markdowneditor/markdowntablepreviewadapter.h
    markdowneditor/markdowntableserializer.cpp markdowneditor/markdowntableserializer.h
    tablepreview/tablepreviewmodel.h tablepreview/tablepreviewadapter.h
    tablepreview/tablepreviewdocument.cpp tablepreview/tablepreviewdocument.h
    tablepreview/tablepreviewsheet.cpp tablepreview/tablepreviewsheet.h
    tablepreview/tablepreviewwidget.cpp tablepreview/tablepreviewwidget.h
    tablepreview/tablepreviewinputmode.cpp tablepreview/tablepreviewinputmode.h
    markdowneditor/concealcontroller.cpp markdowneditor/concealcontroller.h
    markdowneditor/textdocumentlayout.cpp markdowneditor/textdocumentlayout.h
    markdowneditor/textdocumentlayoutdata.h
    markdowneditor/vmarkdowneditor.cpp
    markdowneditor/mathblockhighlighter.cpp markdowneditor/mathblockhighlighter.h
    richtexteditor/blockfloatingwidgetmgr.cpp richtexteditor/blockfloatingwidgetmgr.h
    richtexteditor/richtextformatops.cpp richtexteditor/richtextformatops.h
    richtexteditor/richtexthighlighter.cpp richtexteditor/richtexthighlighter.h
    richtexteditor/richtexthtmlcodec.cpp richtexteditor/richtexthtmlcodec.h
    richtexteditor/richtextproperties.h
    richtexteditor/vrichtexteditor.cpp
    spellcheck/spellchecker.cpp
    spellcheck/spellcheckhighlighthelper.cpp spellcheck/spellcheckhighlighthelper.h
    textedit/autoindenthelper.cpp textedit/autoindenthelper.h
    textedit/scrollbar.cpp textedit/scrollbar.h
    textedit/textblockdata.cpp
    textedit/theme.cpp
    textedit/vtextedit.cpp
    texteditor/blockspellcheckdata.h
    texteditor/completer.cpp texteditor/completer.h
    texteditor/editorcompleter.cpp texteditor/editorcompleter.h
    texteditor/findreplacehelper.cpp texteditor/findreplacehelper.h
    texteditor/texteditextraselection.cpp texteditor/texteditextraselection.h
    texteditor/editorindicatorsborder.cpp texteditor/editorindicatorsborder.h
    texteditor/editorinputmode.cpp texteditor/editorinputmode.h
    texteditor/extraselectionmgr.cpp texteditor/extraselectionmgr.h
    texteditor/formatcache.cpp texteditor/formatcache.h
    texteditor/indicatorsborder.cpp texteditor/indicatorsborder.h
    texteditor/inputmodestatuswidget.h
    texteditor/ksyntaxhighlighterwrapper.cpp texteditor/ksyntaxhighlighterwrapper.h
    texteditor/plaintexthighlighter.cpp texteditor/plaintexthighlighter.h
    texteditor/statusindicator.cpp texteditor/statusindicator.h
    texteditor/syntaxhighlighter.cpp texteditor/syntaxhighlighter.h
    texteditor/syntaxhighlighting.cpp texteditor/syntaxhighlighting_p.h
    texteditor/texteditorconfig.cpp
    texteditor/textfolding.cpp texteditor/textfolding.h
    texteditor/viconfig.cpp
    texteditor/vsyntaxhighlighter.cpp
    texteditor/vtexteditor.cpp
    utils/editorinittrace.h
    utils/htmlimgscanner.cpp
    utils/htmltablescanner.cpp
    utils/htmltagparse.cpp utils/htmltagparse.h
    utils/markdownutils.cpp
    # networkutils is INTERNAL: the header lives next to the .cpp (not under
    # include/vtextedit) so it is neither installed nor consumable by users of
    # the library. It stays listed here so AUTOMOC still processes NetworkAccess.
    utils/networkutils.cpp utils/networkutils.h
    utils/noncopyable.h
    utils/texteditutils.cpp
    utils/textutils.cpp
    utils/utils.cpp utils/utils.h
)
if(VTEXTEDIT_ENABLE_TYPST)
    find_package(Qt6 REQUIRED COMPONENTS Pdf)
    target_sources(VTextEdit PRIVATE
        include/vtextedit/typstcompiler.h
        include/vtextedit/typsteditorconfig.h
        include/vtextedit/typstfragmentrenderer.h
        include/vtextedit/typstruntime.h
        include/vtextedit/vtypsteditor.h
        typsteditor/typstcompiledsnapshot.h
        typsteditor/typstruntime.cpp typsteditor/typstruntime_p.h
        typsteditor/typstcompiler.cpp
        typsteditor/typstcompilerbridge.cpp typsteditor/typstcompilerbridge.h
        typsteditor/typsthighlighter.cpp typsteditor/typsthighlighter.h
        typsteditor/typstfragmentrenderer.cpp
        typsteditor/typstpreviewhost.cpp typsteditor/typstpreviewhost.h
        typsteditor/typstpreviewpane.cpp typsteditor/typstpreviewpane.h
        typsteditor/typstsourceeditor.cpp typsteditor/typstsourceeditor.h
        typsteditor/vtypsteditor.cpp
    )
    target_compile_definitions(VTextEdit PUBLIC VTEXTEDIT_ENABLE_TYPST)
    target_link_libraries(VTextEdit PRIVATE Qt6::Pdf VTextEditTypst)
    target_include_directories(VTextEdit PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    if(WIN32)
        # Also serves consumers whose test PATH points at the editor DLL directory.
        add_custom_target(VTextEditTypstRuntime
            COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:VTextEdit>"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:VTextEditTypst>" "$<TARGET_FILE_DIR:VTextEdit>"
            DEPENDS VTextEditTypst
            VERBATIM
        )
        add_dependencies(VTextEdit VTextEditTypstRuntime)
    elseif(APPLE)
        set_property(TARGET VTextEdit APPEND PROPERTY BUILD_RPATH "@loader_path")
        set_property(TARGET VTextEdit APPEND PROPERTY INSTALL_RPATH "@loader_path")
    elseif(UNIX)
        set_property(TARGET VTextEdit APPEND PROPERTY INSTALL_RPATH "$ORIGIN")
        set_property(TARGET VTextEdit PROPERTY BUILD_RPATH_USE_ORIGIN TRUE)
    endif()
endif()
# Install the public API for both ordinary and Typst-enabled builds.
install(DIRECTORY include/vtextedit
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    FILES_MATCHING PATTERN "*.h"
)
target_include_directories(VTextEdit PUBLIC
    include
)

target_compile_definitions(VTextEdit PRIVATE
    VTEXTEDIT_LIB
)

target_include_directories(VTextEdit PUBLIC
    ${LIBS_FOLDER}/katevi/src
    ${LIBS_FOLDER}/katevi/src/include
    ${LIBS_FOLDER}/cmark/src
    ${CMAKE_BINARY_DIR}/libs/cmark/src
    ${LIBS_FOLDER}/sonnet/src/core
)
target_link_directories(VTextEdit PUBLIC
    ${LIBS_FOLDER}/katevi
    ${LIBS_FOLDER}/sonnet/src/core
    ${LIBS_FOLDER}/hunspell
)

target_link_libraries(VTextEdit PUBLIC
    Qt::Core
    Qt::Gui
    Qt::Network
    Qt::Svg
    Qt::Widgets
    VSyntaxHighlighting
    KateVi
    cmark
    sonnet-core
    sonnet-hunspell
    Hunspell
)
target_link_libraries(VTextEdit PRIVATE Qt6::GuiPrivate VAsciiQuack)
if(MSVC)
    set_source_files_properties(asciidoceditor/asciidocdocument.cpp PROPERTIES COMPILE_OPTIONS /utf-8)
endif()

target_link_libraries(VTextEdit PUBLIC Qt6::Core5Compat)

# 2.0: VMarkdownEditor::tablePreviewVisibleRows()/setTablePreviewVisibleRows()
# were removed, so an already-linked consumer must not resolve against this
# build. Without a SOVERSION that failure would surface as a missing symbol at
# load time instead of at link time.
#
# 3.0: MarkdownEditorConfig gained m_autoFoldPreviewedBlocksEnabled. Applications
# allocate that struct themselves, so its layout is part of the ABI; and the new
# member defaults to true, which changes what an unmodified application does.
# Both failures are silent without a SOVERSION bump.
#
# 4.0: the image channel changed shape. MarkdownUtils::hasImageLink() and
# fetchImageLinkUrl() were removed (their regular expression could not match an
# `=WxH` size and silently dropped every sized image);
# MarkdownHighlighter::getImageRegions() became getImageLinks() and
# imageLinksUpdated() / PreviewMgr::updateImageLinks() now carry
# md::ImageLinkInfo rather than md::ElementRegion. An already-linked consumer
# would otherwise resolve against a signature that no longer exists.
#
# 6.0: MarkdownEditorConfig gained m_alignTableSourceEnabled. Same reasoning as
# the 3.0 entry: applications allocate that struct themselves, so its layout is
# part of the ABI, and an already-linked consumer would write its other members
# at the wrong offsets.
#
# 7.0: ListItemGuide and ActiveListItem enlarge Theme::m_editorStyles,
# shifting subsequent members of the exported Theme object. Consumers must
# rebuild against the new layout.
#
# 8.0: concealment settings enlarge MarkdownEditorConfig and ConcealedText
# enlarges Theme::m_editorStyles. All consumers must rebuild.
#
# 9.0: the KF6 syntax engine replaces the old exported fork. TextBlockData exposes
# its State type; consumers must rebuild rather than load an ABI-mixed dependency.
#
# 10.0: TypstEditorConfig replaces its executable QString with a non-owning
# TypstRuntime pointer, changing its exported layout; collectImageReferences()
# also takes that runtime instead of an executable path. Rebuild every consumer.
#
# 11.0: typed concealment rules replace the config flags/threshold, and the
# highlighter publishes grouped source spans. Rebuild every consumer.
#
# 12.0: persistent marker rules and projected input hooks change the exported
# rule/Vi interface contract. Rebuild every consumer.
#
# 13.0: native SyntaxHighlighting replaces external code/math APIs; the Markdown
# config layout now contains math-source syntax instead of a backend flag.
# Rebuild every library consumer.
#
# 14.0: folded preview header collapse adds m_collapseFoldedPreviewHeaders to
# MarkdownConcealRules, changing MarkdownEditorConfig layout. Rebuild every
# library consumer.
#
# 15.0: VRichTextEditor and RichTextEditorConfig gain host-integration parity,
# formatting commands/state, code-block highlighting and HTML codec; Format gains
# margin/padding fields, Theme gains m_richTextStyles, and TextBlockData gains
# m_needsRehighlight. Rebuild every library consumer.
#
# 16.0: AsciiDoc text and syntax styles enlarge Theme. Rebuild every consumer.
#
# 17.0: AsciiDocEditorConfig replaces its markup toggle with a concealment preset.
# Rebuild every consumer.
#
# 18.0: TableHeader enlarges Theme::m_editorStyles, shifting subsequent members
# of the exported Theme object. Rebuild every consumer.
set_target_properties(VTextEdit PROPERTIES
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR}
)

install(TARGETS VTextEdit
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    FRAMEWORK DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

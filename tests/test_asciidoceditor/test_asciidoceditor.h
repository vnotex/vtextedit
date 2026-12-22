#ifndef TESTS_TEST_ASCIIDOCEDITOR_H
#define TESTS_TEST_ASCIIDOCEDITOR_H

#include <QtTest>

namespace tests {
class TestAsciiDocEditor : public QObject {
  Q_OBJECT
private slots:
  void testSecureEmbeddedRendering();
  void testViewerHeadings();
  void testDocumentDefaults();
  void testViewerResources();
  void testViewerMath();
  void testViewerListings();
  void testSourceRanges();
  void testIncompleteDocument();
  void testInlineSpans();
  void testListReferencesAndAdmonitionBodies();
  void testSnapshotLifetime();
  void testReferenceActivation();
  void testCtrlClick();
  void testFormatting_data();
  void testFormatting();
  void testBlockActions();
  void testListKeys();
  void testFolding();
  void testViOpenBelowFold();
  void testHighlightAndConcealment();
  void testConcealmentPresets();
  void testConcealmentCleanup();
  void testSemanticTheme();
  void testPreviewResources();
  void testPreviewRetry();
  void testStemDialect();
  void testPreviewFolding();
  void testPreviewCacheNewline();
  void testPreviewCacheDependencies();
  void testInlineCacheContext();
  void testListingCacheRebase();
  void testTableAvailability();
  void testTableLimits_data();
  void testTableLimits();
  void testTableInsertion();
  void testTableEditing();
  void testPendingEdits();
  void testReentrantFlush();
  void testPendingInputMethod();
  void testTableStyledCommit();
  void testTableHistory();
  void testTablePreviewChanges_data();
  void testTablePreviewChanges();
  void testTableRendererChangeDuringCommit();
  void testTableInputModes_data();
  void testTableInputModes();
  void testTableIme();
  void testTableTextInteraction();
  void testTableTextSelection_data();
  void testTableTextSelection();
  void testTableMenuEdits_data();
  void testTableMenuEdits();
  void testTableMenuGuards();
  void testTableMoveRowAndColumn();
  void testTableCopyCutPasteRowsAndColumns();
  void testTableResize();
  void testTallTableTypingDoesNotScrollToFirstBlock();
  void testTableMenuCopy();
  void testTableNestedGuards();
  void testTableHeaderless();
  void testTableHeaderThemeStyle();
  void testTableSpans_data();
  void testTableSpans();
  void testTableAlignment_data();
  void testTableAlignment();
  void testTableFormatting_data();
  void testTableFormatting();
  void testTableInlinePreviews();
  void testTableConcealmentPresets();
  void testTableCellActionTargetMimeRelayCtrlClickAndAutoBrackets();
  void testCommentRuns();
  void testTableSelectedTextHighlightBidirectional();
};
} // namespace tests

#endif

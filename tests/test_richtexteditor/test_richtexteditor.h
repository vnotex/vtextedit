#ifndef TESTS_TEST_RICHTEXTEDITOR_H
#define TESTS_TEST_RICHTEXTEDITOR_H

#include <QtTest>

namespace tests {
class TestRichTextEditor : public QObject {
  Q_OBJECT
private slots:
  void testSearchAcrossParagraphs();
  void testSearchRegexOptions();
  void testSearchRangesAndZeroLengthMatches();
  void testSearchForwardBackwardWrap();

  void testViSearchDirectionsCountsAndRepeat();
  void testViSearchCountedZeroWidthWrap();
  void testViSearchFullSubjectOnDenseMatches();
  void testViSearchCancelAndInvalidPattern();
  void testViSearchRegexBoundaries();
  void testViSearchComposesWithOperatorsAndVisualMode();
  void testViSearchRevealsFoldedSource();
  void testViSearchFeedbackAndWrap();
  void testViSearchDecorationLifetime_data();
  void testViSearchDecorationLifetime();
  void testViSearchClippedDecorations();
  void testViSearchSupersededCounts();
  void testViSearchRestoresViewport();
  void testViSearchCaseEscapes();

  // Base interface defaults through the public widget.
  void testFoldKeysFallThroughWithoutFolding();
  void testCompletionKeysDoNothing();

  // Mode switching.
  void testSetInputModeSwitchesAndIsIdempotent();
  void testLineMappingIsIdentity();
  void testStatusWidgetEmissionsFollowTheTransitions();

  // Lifetime.
  void testDestructionWithAMountedViStatusWidget();

  // Initial state.
  void testConstructedInViMode();

  // Focus.
  void testFocusTransitionsFireOncePerConsumer();
  void testFocusThroughTheViCommandBar();

  // Vi edits over rich text.
  void testViMotionsKeepFormatting();
  void testViEditCommandsKeepFormatting();
  void testViGraphemeEdits_data();
  void testViGraphemeEdits();
  void testViVisualReplacementPreservesParagraphs();
  void testViReadOnlyCommands();
  void testViCountLimits();
  void testViMarksAndVisualObjects();
  void testViJumpMarks();

  // Mime data.
  void testMimeDataOfOverriddenSelectionHasHtmlAndPlain();
  void testMimeDataOfAListSelection();

  // Characterisation of the accepted format-lossy paths.
  void testJoinLinesIsFormatLossy();
  void testVscodeMoveLineIsFormatLossy();
  void testVscodeDuplicateLineIsFormatLossy();
  void testViMotionsTraverseATable();

  // Rich-text formatting ops & state.
  void testInlineFormattingUndoAndReadOnly();
  void testFormatUndoRedoPreservesCursorPosition();
  void testHeadingsH1ToH6PopulatedEmptyAndRoundTrip();
  void testEnterAfterHeading();
  void testOpenLineAtHeading_data();
  void testOpenLineAtHeading();
  void testOpenAboveEmptyHeading_data();
  void testOpenAboveEmptyHeading();
  void testListsIndentAlignmentBlockquoteAndHr();
  void testLinksInsertUpdateRemoveAndActivation();
  void testImagesInsertResizeAndBasePath();
  void testTablesInsertRowsColsMergeSplit();
  void testFormatStateAndCoalescedSignal();

  // HTML codec & semantic persistence.
  void testCodeBlockMultilineAndLanguageRoundTrip();
  void testPreVsNonPreAndHighIndentCollisionPreservation();
  void testBlockquoteTopologyAndNegativeIdentity();
  void testInlineCodeDescendantsFontShorthandAndNegativeIdentity();
  void testZoomAndExplicitFontSizeRoundTrip();

  // Highlighter: multiline code groups, theme switch, deletion-safe pending flush, spell check.
  void testCodeBlockMultilineHighlightingAndThemeSwitch();
  void testCodeBlockPendingRehighlightSurvivesDeletionAndMultiGroupEdits();
  void testSpellCheckNonDestructiveAndSkipsInlineCode();

  // Host parity: find/replace, dynamic setConfig, load-only lineSpacing.
  void testFindReplaceAndRegex();
  void testLineSpacingLoadOnlyPreservesUndoRedo();
  void testImplReviewRegressions();
  void testThemedRichTextStylesAndCodeBlockOuterMargins();
  void testCodeBlockPaddingPaintingAndCollapsedMargins();
  void testBlockFloatingWidgetAndCodeBlockLanguageSelector();
  void testCodeBlockCopyAndExpandCollapse();
  void testTableContextMenuActions();
  void testTableCopyCutPasteRowsAndColumns();
  void testImageMaxWidthClampingAndContextMenu();
  void testCheckedTaskListTransitionsAndSelections();
  void testTaskMarkerPainting();
  void testBorderlessTableGridlinePainting();
  void testFailClosedResourceLoadingAndPrinting();
  void testLiveThemeSwitchUpdatesAllRichTextElements();
  void testContentsChangedEmitsForKeystrokesCodeBlocksAndFormatting();
  void testThemePortableHtmlSerializationAndProvenance();
  void testCodeBlockLineWrapOption();
  void testCodeBlockMultilinePaste();
  void testCodeBlockDisallowsCustomStyling();
  void testPastedTableAndHtmlZoom();
  void testFormatStateSelectionDirection();
  void testDeleteToLineStartRetainsFormat();
  void testTypingAfterLinkDoesNotContinueLink();
  void testCodeBlockSelectionCopyAndPasteIntoProse();
};
} // namespace tests

#endif // TESTS_TEST_RICHTEXTEDITOR_H

#ifndef TESTS_TEST_ASCIIDOCEDITOR_H
#define TESTS_TEST_ASCIIDOCEDITOR_H

#include <QtTest>

namespace tests {
class TestAsciiDocEditor : public QObject {
  Q_OBJECT
private slots:
  void testSecureEmbeddedRendering();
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
  void testPreviewResources();
  void testPreviewFolding();
  void testTableEditing();
  void testTableTextInteraction();
  void testTableTextSelection_data();
  void testTableTextSelection();
  void testTableMenuEdits_data();
  void testTableMenuEdits();
  void testTableMenuGuards();
  void testTableMenuCopy();
};
} // namespace tests

#endif

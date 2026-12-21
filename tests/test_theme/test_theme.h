#ifndef TESTS_TEST_THEME_H
#define TESTS_TEST_THEME_H

#include <QtTest>

namespace tests {
class TestTheme : public QObject {
  Q_OBJECT
private slots:
  void initTestCase();

  void testCreateThemeFromContent_validJson();

  void testCreateThemeFromContent_invalidJson();

  void testCreateThemeFromContent_emptyString();

  void testListItemDecorationStyles();

  void testTableHeaderStyle();

  void testTypstSyntaxStyles();

  void testTypstInvalidReferences();

  void testChooseAvailableFontFallbackAndCaseInsensitive();

  void testRichTextStylesAndMargins();

  void cleanupTestCase();
};
} // namespace tests

#endif

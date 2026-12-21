#include "test_theme.h"

#include <QFontDatabase>
#include <vtextedit/theme.h>

using namespace vte;

namespace tests {
void TestTheme::initTestCase() {
  // Setup for all tests
}

void TestTheme::testCreateThemeFromContent_validJson() {
  // Valid theme JSON with required metadata
  const QString validJson = R"({
            "metadata": {
                "type": "vtextedit",
                "name": "TestTheme",
                "version": "1.0"
            },
            "editor": {
                "background": "#ffffff",
                "foreground": "#000000"
            }
        })";

  auto theme = Theme::createThemeFromContent(validJson);
  qDebug() << "Valid JSON test: theme is null?" << theme.isNull();
  QVERIFY(!theme.isNull());
  qDebug() << "Valid JSON test: theme name =" << theme->name();
  QCOMPARE(theme->name(), QString("TestTheme"));
  qDebug() << "Valid JSON test: PASSED";
}

void TestTheme::testCreateThemeFromContent_invalidJson() {
  // Invalid JSON string
  const QString invalidJson = "{not valid json";

  auto theme = Theme::createThemeFromContent(invalidJson);
  QVERIFY(theme.isNull());
}

void TestTheme::testCreateThemeFromContent_emptyString() {
  // Empty string
  const QString emptyJson = "";

  auto theme = Theme::createThemeFromContent(emptyJson);
  QVERIFY(theme.isNull());
}

void TestTheme::testListItemDecorationStyles() {
  const auto theme = Theme::createThemeFromContent(QStringLiteral(R"({
    "metadata": {"type": "vtextedit"},
    "editor-styles": {
      "ListItemGuide": {"text-color": "#123456"},
      "ActiveListItem": {"background-color": "#abcdef"}
    },
    "markdown-editor-styles": {
      "ListItemGuide": {"text-color": "#654321"},
      "ActiveListItem": {"background-color": "#fedcba"}
    }
  })"));
  QVERIFY(theme);
  QCOMPARE(theme->editorStyle(Theme::ListItemGuide).textColor(), QColor("#123456"));
  QCOMPARE(theme->editorStyle(Theme::ActiveListItem).backgroundColor(), QColor("#abcdef"));
  const auto &overrides = theme->markdownEditorStyles();
  QCOMPARE(overrides.value(Theme::ListItemGuide).textColor(), QColor("#654321"));
  QCOMPARE(overrides.value(Theme::ActiveListItem).backgroundColor(), QColor("#fedcba"));
  QVERIFY(!theme->editorStyle(Theme::ListItemGuide).backgroundColor().isValid());
  QVERIFY(!theme->editorStyle(Theme::ActiveListItem).textColor().isValid());
  QVERIFY(!overrides.value(Theme::ListItemGuide).backgroundColor().isValid());
  QVERIFY(!overrides.value(Theme::ActiveListItem).textColor().isValid());

  const auto omitted =
      Theme::createThemeFromContent(QStringLiteral(R"({"metadata": {"type": "vtextedit"}})"));
  QVERIFY(omitted);
  QVERIFY(!omitted->editorStyle(Theme::ListItemGuide).textColor().isValid());
  QVERIFY(!omitted->editorStyle(Theme::ActiveListItem).backgroundColor().isValid());
}

void TestTheme::testTableHeaderStyle() {
  const auto theme = Theme::createThemeFromContent(QStringLiteral(R"({
    "metadata": {"type": "vtextedit"},
    "editor-styles": {
      "TableHeader": {
        "text-color": "#112233",
        "background-color": "#eef1f6",
        "bold": true
      }
    },
    "markdown-editor-styles": {
      "TableHeader": {
        "text-color": "#445566",
        "background-color": "#ddeeff",
        "bold": false
      }
    }
  })"));
  QVERIFY(theme);
  const auto &base = theme->editorStyle(Theme::TableHeader);
  QCOMPARE(base.textColor(), QColor("#112233"));
  QCOMPARE(base.backgroundColor(), QColor("#eef1f6"));
  QVERIFY(base.m_hasBold);
  QVERIFY(base.m_bold);

  const auto &overrides = theme->markdownEditorStyles();
  QVERIFY(overrides.contains(Theme::TableHeader));
  const auto &md = overrides.value(Theme::TableHeader);
  QCOMPARE(md.textColor(), QColor("#445566"));
  QCOMPARE(md.backgroundColor(), QColor("#ddeeff"));
  QVERIFY(md.m_hasBold);
  QVERIFY(!md.m_bold);

  const auto omitted =
      Theme::createThemeFromContent(QStringLiteral(R"({"metadata": {"type": "vtextedit"}})"));
  QVERIFY(omitted);
  const auto &empty = omitted->editorStyle(Theme::TableHeader);
  QVERIFY(!empty.textColor().isValid());
  QVERIFY(!empty.backgroundColor().isValid());
  QVERIFY(!empty.m_hasBold);
}

void TestTheme::testTypstSyntaxStyles() {
  const auto theme = Theme::createThemeFromContent(QStringLiteral(R"({
    "metadata": {"type": "vtextedit"},
    "typst-syntax-styles": {
      "heading": "@markdown-syntax-styles:H2",
      "strong": "@markdown-syntax-styles:STRONG",
      "string": {"text-color": "#abcdef", "bold": true, "italic": true,
                 "underline": true, "strike-through": true},
      "raw": {}
    },
    "markdown-syntax-styles": {
      "H2": {"text-color": "#123456", "background-color": "#654321", "font-size": 19,
             "font-family": "Consolas"},
      "STRONG": {"bold": false, "italic": false, "underline": false, "strike-through": false}
    }
  })"));
  QVERIFY(theme);
  const auto &styles = theme->typstSyntaxStyles();
  const auto heading = styles.value(QStringLiteral("heading")).toTextCharFormat();
  QCOMPARE(heading.foreground().color(), QColor("#123456"));
  QCOMPARE(heading.background().color(), QColor("#654321"));
  QCOMPARE(heading.fontPointSize(), 19.0);
  QCOMPARE(heading.fontFamily(), QStringLiteral("Consolas"));

  auto decorated = styles.value(QStringLiteral("string")).toTextCharFormat();
  QCOMPARE(decorated.foreground().color(), QColor("#abcdef"));
  QCOMPARE(decorated.fontWeight(), int(QFont::Bold));
  QVERIFY(decorated.fontItalic());
  QVERIFY(decorated.fontUnderline());
  QVERIFY(decorated.fontStrikeOut());
  // Explicit false flags must override existing formatting, not just be absent.
  decorated.merge(styles.value(QStringLiteral("strong")).toTextCharFormat());
  QCOMPARE(decorated.fontWeight(), int(QFont::Normal));
  QVERIFY(!decorated.fontItalic());
  QVERIFY(!decorated.fontUnderline());
  QVERIFY(!decorated.fontStrikeOut());
  QCOMPARE(decorated.foreground().color(), QColor("#abcdef"));
  QVERIFY(styles.contains(QStringLiteral("raw")));
  QVERIFY(styles.value(QStringLiteral("raw")).toTextCharFormat().isEmpty());
  QVERIFY(!styles.contains(QStringLiteral("comment")));
}

void TestTheme::testTypstInvalidReferences() {
  const auto theme = Theme::createThemeFromContent(QStringLiteral(R"({
    "metadata": {"type": "vtextedit"},
    "markdown-syntax-styles": {"H1": {}, "EMPH": false, "NOT_A_STYLE": {}},
    "typst-syntax-styles": {
      "heading": "@markdown-syntax-styles:H1",
      "strong": "@markdown-syntax-styles:STRONG",
      "emph": "@markdown-syntax-styles:EMPH",
      "raw": "@markdown-syntax-styles:NOT_A_STYLE",
      "comment": "@markdown-syntax-styles:MaxMarkdownSyntaxStyle",
      "link": "@markdown-syntax-styles:h1",
      "label": "@markdown-syntax-styles:",
      "ref": "@typst-syntax-styles:heading",
      "keyword": "H1",
      "number": null,
      "string": [],
      "operator": 7,
      "function": false
    }
  })"));
  QVERIFY(theme);
  QCOMPARE(theme->typstSyntaxStyles().keys(), QStringList{QStringLiteral("heading")});
  const auto omitted =
      Theme::createThemeFromContent(QStringLiteral(R"({"metadata": {"type": "vtextedit"}})"));
  QVERIFY(omitted);
  QVERIFY(omitted->typstSyntaxStyles().isEmpty());
  const auto noMarkdown = Theme::createThemeFromContent(QStringLiteral(R"({
    "metadata": {"type": "vtextedit"},
    "typst-syntax-styles": {"strong": "@markdown-syntax-styles:STRONG", "raw": {}}
  })"));
  QVERIFY(noMarkdown);
  QCOMPARE(noMarkdown->typstSyntaxStyles().keys(), QStringList{QStringLiteral("raw")});
}

void TestTheme::testChooseAvailableFontFallbackAndCaseInsensitive() {
  const auto dbFamilies = QFontDatabase::families();
  QString existingFamily;
  for (const auto &family : dbFamilies) {
    if (!family.trimmed().isEmpty() && !family.contains(QLatin1Char(',')) &&
        !family.contains(QLatin1Char('"')) && !family.contains(QLatin1Char('\\')) &&
        !family.contains(QLatin1Char('['))) {
      existingFamily = family;
      break;
    }
  }
  QVERIFY(!existingFamily.isEmpty());

  const QString missingA = QStringLiteral("__VteMissingFontAlpha__");
  const QString missingB = QStringLiteral("__VteMissingFontBeta__");
  const QString mixedCaseExisting = existingFamily.toUpper();

  const QString json = QStringLiteral(R"({
    "metadata": {"type": "vtextedit", "name": "FontTest"},
    "editor-styles": {
      "Text": {"font-family": "%1, , %2, %3"}
    },
    "markdown-editor-styles": {
      "Text": {"font-family": "%1, %2"}
    },
    "markdown-syntax-styles": {
      "CODE": {"font-family": "  %2 , %3 "}
    }
  })")
                           .arg(missingA, missingB, mixedCaseExisting);

  const auto theme = Theme::createThemeFromContent(json);
  QVERIFY(theme);
  // Resolves past missing and blank entries, matching case-insensitively to the DB family name.
  QCOMPARE(theme->editorStyle(Theme::Text).m_fontFamily.toLower(), existingFamily.toLower());
  // When no family matches, falls back to the first entry.
  QCOMPARE(theme->markdownEditorStyles().value(Theme::Text).m_fontFamily, missingA);
  // Subsequent style entries in the same theme share the index and resolve identically.
  QVERIFY(theme->markdownSyntaxStyles());
  QCOMPARE(theme->markdownSyntaxStyles()->at(Theme::CODE).m_fontFamily.toLower(),
           existingFamily.toLower());
}

void TestTheme::testRichTextStylesAndMargins() {
  const QString json = QStringLiteral(R"({
    "metadata": {"type": "vtextedit", "name": "RichTextMargins"},
    "editor-styles": {"Text": {}},
    "richtext-styles": {
      "CodeBlock": {
        "background-color": "#112233",
        "margin": 10,
        "margin-top": 14,
        "margin-bottom": 16,
        "padding": 6,
        "padding-left": 12,
        "padding-right": -3
      },
      "InlineCode": {
        "text-color": "#aa0000",
        "background-color": "#eeeeee"
      },
      "Blockquote": {
        "margin-left": 30,
        "margin-right": -5,
        "margin-top": "invalid",
        "border": "1px solid #111111",
        "border-left": "4px solid #d0d7de",
        "border-top": "none",
        "border-right": "-2px solid #ff0000"
      },
      "Link": {
        "text-color": "#0055aa",
        "underline": false
      }
    }
  })");

  const auto theme = Theme::createThemeFromContent(json);
  QVERIFY(theme);

  const auto &cb = theme->richTextStyle(Theme::CodeBlock);
  QCOMPARE(cb.backgroundColor(), QColor(0x11, 0x22, 0x33));
  QVERIFY(cb.m_hasMarginTop && cb.m_hasMarginBottom && cb.m_hasMarginLeft && cb.m_hasMarginRight);
  QCOMPARE(cb.m_marginTop, 14.0);
  QCOMPARE(cb.m_marginBottom, 16.0);
  QCOMPARE(cb.m_marginLeft, 10.0);
  QCOMPARE(cb.m_marginRight, 10.0);
  QVERIFY(cb.m_hasPaddingTop && cb.m_hasPaddingBottom && cb.m_hasPaddingLeft &&
          cb.m_hasPaddingRight);
  QCOMPARE(cb.m_paddingTop, 6.0);
  QCOMPARE(cb.m_paddingBottom, 6.0);
  QCOMPARE(cb.m_paddingLeft, 12.0);
  // Negative padding-right override rejected -> retains shorthand padding 6.
  QCOMPARE(cb.m_paddingRight, 6.0);
  const auto &ic = theme->richTextStyle(Theme::InlineCode);
  QCOMPARE(ic.textColor(), QColor(0xaa, 0x00, 0x00));
  QCOMPARE(ic.backgroundColor(), QColor(0xee, 0xee, 0xee));
  QVERIFY(!ic.m_hasMarginTop);

  const auto &bq = theme->richTextStyle(Theme::Blockquote);
  QVERIFY(bq.m_hasMarginLeft);
  QCOMPARE(bq.m_marginLeft, 30.0);
  // Negative and non-numeric margins must be rejected.
  QVERIFY(!bq.m_hasMarginRight);
  QVERIFY(!bq.m_hasMarginTop);
  QVERIFY(bq.m_borderLeft.isValid());
  QCOMPARE(bq.m_borderLeft.m_width, 4.0);
  QCOMPARE(bq.m_borderLeft.color(), QColor(0xd0, 0xd7, 0xde));
  QVERIFY(!bq.m_borderTop.isValid());
  // Negative border-right rejected -> retains shorthand border 1px #111111.
  QVERIFY(bq.m_borderRight.isValid());
  QCOMPARE(bq.m_borderRight.m_width, 1.0);
  QCOMPARE(bq.m_borderRight.color(), QColor(0x11, 0x11, 0x11));
  QVERIFY(bq.m_borderBottom.isValid());
  const auto &lnk = theme->richTextStyle(Theme::Link);
  QCOMPARE(lnk.textColor(), QColor(0x00, 0x55, 0xaa));
  QVERIFY(lnk.m_hasUnderline);
  QVERIFY(!lnk.m_underline);

  // Copy constructor and assignment preserve m_richTextStyles including padding.
  Theme copied(*theme);
  QCOMPARE(copied.richTextStyle(Theme::CodeBlock).m_marginTop, 14.0);
  QCOMPARE(copied.richTextStyle(Theme::CodeBlock).m_paddingLeft, 12.0);
  QCOMPARE(copied.richTextStyle(Theme::Blockquote).m_marginLeft, 30.0);
  Theme assigned;
  assigned = *theme;
  QCOMPARE(assigned.richTextStyle(Theme::CodeBlock).m_marginBottom, 16.0);
  QCOMPARE(assigned.richTextStyle(Theme::CodeBlock).m_paddingTop, 6.0);
  QCOMPARE(assigned.richTextStyle(Theme::Link).textColor(), QColor(0x00, 0x55, 0xaa));
}

void TestTheme::cleanupTestCase() {
  // Cleanup after all tests
}
} // namespace tests

QTEST_MAIN(tests::TestTheme)

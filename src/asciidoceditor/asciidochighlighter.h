#ifndef VTE_ASCIIDOCHIGHLIGHTER_H
#define VTE_ASCIIDOCHIGHLIGHTER_H

#include <texteditor/plaintexthighlighter.h>
#include <vtextedit/asciidocdocument.h>
#include <vtextedit/syntaxhighlighting.h>
#include <vtextedit/theme.h>

#include <array>
#include <memory>

namespace vte {
class TextEditorConfig;

namespace adoc {
enum class Style {
  H1,
  H2,
  H3,
  H4,
  H5,
  H6,
  Strong,
  Emph,
  Mark,
  Code,
  Superscript,
  Subscript,
  Link,
  Xref,
  Anchor,
  Attribute,
  Image,
  Stem,
  ListMarker,
  ListNumber,
  Comment,
  BlockTitle,
  BlockAttribute,
  Delimiter,
  Source,
  Literal,
  Passthrough,
  Formula,
  Quote,
  Admonition,
  Table,
  Break,
  Count
};

struct Highlight {
  int m_start;
  int m_end;
  Style m_style;
  int m_maxEnd = 0; // Prefix maximum for overlapping block and inline runs.
};

Style inlineStyle(const InlineSpan &p_span, QStringView p_source);
QTextCharFormat syntaxFormat(const Theme &p_theme, Style p_style, int p_zoom);
} // namespace adoc

class AsciiDocHighlighter final : public PlainTextHighlighter {
  Q_OBJECT
public:
  AsciiDocHighlighter(QTextDocument *p_document, const TextEditorConfig &p_config);

  void sourceChanged(int p_position, int p_removed, int p_added, bool p_reset);
  void setSnapshot(const AsciiDocDocumentPtr &p_document);
  void refreshTheme(const TextEditorConfig &p_config, int p_zoom);
  void updateFormats(const Theme &p_theme, int p_zoom);

protected:
  void highlightBlock(const QString &p_text) override;

private:
  struct SourceBlock {
    int m_start;
    int m_end;
    QString m_language;
    QString m_body;
    bool m_dirty = false;
    QVector<SyntaxHighlighting::Token> m_tokens;
    QVector<SyntaxHighlighting::Style> m_styles;
  };

  void tokenize(SourceBlock &p_block);
  void highlightSource(int p_start, int p_length);

  std::array<QTextCharFormat, size_t(adoc::Style::Count)> m_formats;
  QTextCharFormat m_text;
  QVector<adoc::Highlight> m_highlights;
  QString m_themeSelector;
  std::unique_ptr<SyntaxHighlighting> m_context;
  QVector<SourceBlock> m_sources;
};
} // namespace vte

#endif // VTE_ASCIIDOCHIGHLIGHTER_H

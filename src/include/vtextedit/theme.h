#ifndef VTEXTEDIT_THEME_H
#define VTEXTEDIT_THEME_H

#include "vtextedit_export.h"

#include <QColor>
#include <QMap>
#include <QObject>
#include <QSharedPointer>
#include <QStringList>
#include <QTextCharFormat>
#include <QVector>

class QJsonObject;

namespace vte {
struct VTEXTEDIT_EXPORT Format {
public:
  Format();

  QColor textColor() const {
    if (m_textColor > 0) {
      return QColor(m_textColor);
    } else {
      return QColor();
    }
  }

  QColor backgroundColor() const {
    if (m_backgroundColor > 0) {
      return QColor(m_backgroundColor);
    } else {
      return QColor();
    }
  }

  QColor selectedTextColor() const {
    if (m_selectedTextColor > 0) {
      return QColor(m_selectedTextColor);
    } else {
      return QColor();
    }
  }

  QColor selectedBackgroundColor() const {
    if (m_selectedBackgroundColor > 0) {
      return QColor(m_selectedBackgroundColor);
    } else {
      return QColor();
    }
  }

  struct Border {
    qreal m_width = 0.0;
    QRgb m_color = 0x0;

    QColor color() const { return m_color > 0 ? QColor(m_color) : QColor(); }
    bool isValid() const { return m_width > 0.0 && m_color > 0; }
  };
  QTextCharFormat toTextCharFormat() const;

  int id() const { return m_id; }

  QStringList m_fontFamilies;

  // Usually this is the first available font family form m_fontFamilies.
  // The actual font family to use.
  QString m_fontFamily;

  int m_fontPointSize = 0;

  // 0x0 indicates it is not specified.
  QRgb m_textColor = 0x0;
  QRgb m_backgroundColor = 0x0;
  QRgb m_selectedTextColor = 0x0;
  QRgb m_selectedBackgroundColor = 0x0;
  // Optional non-negative pixel margins and padding (for block-level styles such
  // as rich-text code blocks and blockquotes).
  qreal m_marginTop = 0.0;
  qreal m_marginBottom = 0.0;
  qreal m_marginLeft = 0.0;
  qreal m_marginRight = 0.0;

  qreal m_paddingTop = 0.0;
  qreal m_paddingBottom = 0.0;
  qreal m_paddingLeft = 0.0;
  qreal m_paddingRight = 0.0;

  Border m_borderTop;
  Border m_borderRight;
  Border m_borderBottom;
  Border m_borderLeft;
  bool m_bold : 1;
  bool m_italic : 1;
  bool m_underline : 1;
  bool m_strikeThrough : 1;

  bool m_hasBold : 1;
  bool m_hasItalic : 1;
  bool m_hasUnderline : 1;
  bool m_hasStrikeThrough : 1;

  bool m_hasMarginTop : 1;
  bool m_hasMarginBottom : 1;
  bool m_hasMarginLeft : 1;
  bool m_hasMarginRight : 1;

  bool m_hasPaddingTop : 1;
  bool m_hasPaddingBottom : 1;
  bool m_hasPaddingLeft : 1;
  bool m_hasPaddingRight : 1;

private:
  // Used to identify a format for cache.
  int m_id = -1;

  static int s_nextId;
};

class VTEXTEDIT_EXPORT Theme {
  Q_GADGET
public:
  Theme() = default;

  Theme(const Theme &p_other);

  Theme &operator=(const Theme &p_other);

  enum EditorStyle {
    Text = 0,
    CursorLine,
    TrailingSpace,
    Tab,
    SelectedText,
    IndicatorsBorder,
    CurrentLineNumber,
    Folding,
    FoldedFolding,
    FoldingHighlight,
    FoldedFoldingRangeLine,
    IncrementalSearch,
    Search,
    SearchUnderCursor,
    Preview,
    ContentMargin,
    ListItemGuide,
    ActiveListItem,
    ConcealedText,
    TableHeader,
    MaxEditorStyle
  };
  Q_ENUM(EditorStyle)

  // Used by MarkdownHighlighter.
  // Should be exactly aligned with pmh_element_type defined in
  // pmh_definitions.h.
  enum MarkdownSyntaxStyle {
    LINK = 0,        // Explicit link.
    AUTO_LINK_URL,   // Implicit URL link.
    AUTO_LINK_EMAIL, // Implicit email link.
    IMAGE,           // Image definition.
    CODE,            // Code (inline).
    HTML,            // HTML.
    HTML_ENTITY,     // HTML special entity definition.
    EMPH,            // Emphasized text.
    STRONG,          // Strong text.
    LIST_BULLET,     // Bullet for an unordered list item.
    LIST_ENUMERATOR, // Enumerator for an ordered list item.
    COMMENT,         // (HTML) Comment.
    H1,              // Header, level 1.
    H2,              // Header, level 2.
    H3,              // Header, level 3.
    H4,              // Header, level 4.
    H5,              // Header, level 5.
    H6,              // Header, level 6.
    BLOCKQUOTE,      // Blockquote.
    VERBATIM,        // Verbatim (e.g. block of code).
    HTMLBLOCK,       // Block of HTML.
    HRULE,           // Horizontal rule.
    REFERENCE,       // Reference.
    FENCEDCODEBLOCK, // Fenced code block.
    NOTE,            // Note.
    STRIKE,          // Strike-through.
    FRONTMATTER,     // Front matter.
    DISPLAYFORMULA,  // Math display formula.
    INLINEEQUATION,  // Math inline equation.
    MARK,            // HTML <mark> tag content.
    TABLE,           // GFM table.
    TABLEHEADER,     // GFM table header.
    TABLEBORDER,     // GFM table border |.
    MaxMarkdownSyntaxStyle
  };
  Q_ENUM(MarkdownSyntaxStyle)

  enum RichTextStyle { CodeBlock = 0, InlineCode, Blockquote, Link, MaxRichTextStyle };
  Q_ENUM(RichTextStyle)

  const QString &name() const;

  Format &editorStyle(EditorStyle p_style);

  const Format &editorStyle(EditorStyle p_style) const;

  const QMap<EditorStyle, Format> &markdownEditorStyles() const;

  const QSharedPointer<QVector<Format>> &markdownSyntaxStyles() const;

  // Sparse Text override; omitted properties inherit the source editor style.
  const Format &typstTextStyle() const;

  // Lowercase Typst parser kinds, with Markdown references resolved at load time.
  const QMap<QString, Format> &typstSyntaxStyles() const;

  const Format &asciiDocTextStyle() const;

  const QMap<QString, Format> &asciiDocSyntaxStyles() const;

  Format &richTextStyle(RichTextStyle p_style);

  const Format &richTextStyle(RichTextStyle p_style) const;

  static QSharedPointer<Theme> createThemeFromFile(const QString &p_filePath);

  static QSharedPointer<Theme> createThemeFromContent(const QString &p_jsonContent);

private:
  void load(const QJsonObject &p_obj);

  void loadMetadata(const QJsonObject &p_obj);

  void loadEditorStyles(const QJsonObject &p_obj);

  void loadMarkdownEditorStyles(const QJsonObject &p_obj);

  void loadMarkdownSyntaxStyles(const QJsonObject &p_obj);

  Format loadTextOverride(const QJsonObject &p_styles);

  QMap<QString, Format> loadSyntaxStyles(const QJsonObject &p_styles,
                                         const QJsonObject &p_markdown);

  void loadRichTextStyles(const QJsonObject &p_obj);

  Format loadStyleFormat(const QJsonObject &p_obj);

  QString m_filePath;

  QString m_name;

  int m_revision = 0;

  QString m_type;

  Format m_editorStyles[EditorStyle::MaxEditorStyle];

  // Used to override m_editorStyles.
  QMap<EditorStyle, Format> m_markdownEditorStyles;

  QSharedPointer<QVector<Format>> m_markdownSyntaxStyles;

  Format m_typstTextStyle;

  QMap<QString, Format> m_typstSyntaxStyles;

  Format m_asciiDocTextStyle;

  QMap<QString, Format> m_asciiDocSyntaxStyles;

  Format m_richTextStyles[RichTextStyle::MaxRichTextStyle];
};
} // namespace vte

#endif // THEME_H

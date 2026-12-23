#ifndef RICHTEXTHTMLCODEC_H
#define RICHTEXTHTMLCODEC_H

#include <QSharedPointer>
#include <QString>

class QFont;
class QTextDocument;
class QTextCursor;

namespace vte {
class Theme;
class VTextEdit;
// Lossless HTML import/export codec for VRichTextEditor semantic markers:
//   - Code blocks: <pre class="language-<encoded>"> (multi-line & unlabelled)
//   - Blockquotes: <blockquote> / class="vte-blockquote"
//   - Inline code: <code> / class="vte-inline-code"
//   - Explicit font sizes equal to the document default font size
class RichTextHtmlCodec {
public:
  RichTextHtmlCodec() = delete;

  // Encode/decode an arbitrary syntax language identifier into a single valid
  // CSS class token suffix (after "language-").
  static QString encodeLanguageToken(const QString &p_language);
  static QString decodeLanguageToken(const QString &p_token);

  // Import HTML into @p_textEdit while preserving semantic block/inline markers
  // and explicit font sizes without altering document topology or whitespace.
  static void setHtml(VTextEdit *p_textEdit, const QString &p_html, const Theme *p_theme = nullptr);
  static QSharedPointer<QTextDocument> documentFromHtml(const QString &p_html);
  static QSharedPointer<QTextDocument> documentFromHtmlForEditor(const QString &p_html,
                                                                 const QFont &p_defaultFont,
                                                                 const Theme *p_theme = nullptr);

  // Export @p_doc to standard Qt HTML with semantic classes and explicit sizes
  // preserved. Never mutates @p_doc.
  static QString toHtml(const QTextDocument *p_doc);

  // Export the selection described by @p_cursor (including table cell selections)
  // to canonical HTML without mutating the source document (preserves <pre> for
  // wrapped code blocks and avoids cloning the full document).
  static QString selectionToHtml(const QTextCursor &p_cursor);

  // Normalize pasted HTML before Qt's QTextEdit::insertFromMimeData() imports it:
  // strips <body style="font-size:..."> and pixel font-size declarations so pasted
  // tables/content follow editor zoom while preserving authored point/relative sizes.
  static QString normalizePastedHtml(const QString &p_html);

private:
  static void importHtml(QTextDocument *p_document, VTextEdit *p_textEdit, const QString &p_html,
                         const Theme *p_theme, bool p_trackThemeProvenance);
};
} // namespace vte

#endif // RICHTEXTHTMLCODEC_H

#ifndef VTEXTEDIT_MARKDOWNTEXT_H
#define VTEXTEDIT_MARKDOWNTEXT_H

#include <QString>
#include <cmark.h>
#include <memory>

namespace vte {
// QtCore-only: document models can use this without linking the editor widgets.
class MarkdownText {
public:
  enum class Context {
    Paragraph = CMARK_TEXT_PARAGRAPH,
    Inline = CMARK_TEXT_INLINE,
    AtxHeading = CMARK_TEXT_ATX_HEADING,
    SetextHeading = CMARK_TEXT_SETEXT_HEADING,
    ListItem = CMARK_TEXT_LIST_ITEM,
    TaskItem = CMARK_TEXT_TASK_ITEM,
    LinkLabel = CMARK_TEXT_LINK_LABEL,
    ImageAlt = CMARK_TEXT_IMAGE_ALT,
    TableCell = CMARK_TEXT_TABLE_CELL
  };

  // Encode one complete literal field, not Markdown source. A null result
  // means invalid input or conversion failure; empty text is valid.
  static QString toMarkdown(const QString &p_text, Context p_context,
                            int p_parseOptions = CMARK_OPT_VIEWER | CMARK_OPT_LINKIFY) {
    if (!p_text.isValidUtf16() ||
        (p_context != Context::Paragraph &&
         (p_text.contains(QChar::ParagraphSeparator) || p_text.contains(QChar::LineSeparator)))) {
      return {};
    }
    const auto utf8 = p_text.toUtf8();
    std::unique_ptr<char, void (*)(void *)> result(
        cmark_text_to_markdown(utf8.constData(), size_t(utf8.size()),
                               static_cast<cmark_text_context>(p_context), p_parseOptions),
        cmark_get_default_mem_allocator()->free);
    return QString::fromUtf8(result.get());
  }
};
} // namespace vte

#endif // VTEXTEDIT_MARKDOWNTEXT_H

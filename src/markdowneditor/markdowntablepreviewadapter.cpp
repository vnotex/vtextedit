#include "markdowntablepreviewadapter.h"

#include "hlformatresolver.h"
#include "markdownastwalker.h"
#include "previewlogging.h"
#include <tablepreview/tablepreviewdocument.h>
#include <utils/htmltagparse.h>
#include <vtextedit/htmltablescanner.h>
#include <vtextedit/markdowntext.h>
#include <vtextedit/markdownutils.h>
#include <vtextedit/vmarkdowneditor.h>
#include <vtextedit/vtextedit.h>

#include <cmark.h>

#include <algorithm>
#include <cstdlib>
#include <memory>
#include <utility>

using namespace vte;

int MarkdownTablePreviewAdapter::normalizedColumnCount(const TablePreview &p_table) {
  // A covered trailing column counts towards the layout even if the ragged
  // source matrix doesn't have a cell for it.
  int columns = qMax(p_table.alignments().size(), p_table.gridColumnCount());
  for (const auto &row : p_table.cells()) {
    columns = qMax(columns, row.size());
  }
  return columns;
}

TableGrid MarkdownTablePreviewAdapter::bind(const QSharedPointer<const TablePreview> &p_table) {
  if (!p_table) {
    *this = MarkdownTablePreviewAdapter();
    return {};
  }

  m_syntax = p_table->syntax();
  m_markdownBacked = p_table->isMarkdownBacked();
  m_declaredColumnCount = p_table->columnCount();
  m_rowPrefixes = p_table->rowPrefixes();
  m_delimiterPrefix = p_table->delimiterPrefix();
  m_openTag = p_table->openTag();

  // Pad to the widest row without discarding anything. A body wider than the
  // declared width remains visible but cannot be written back as a pipe table.
  TableGrid grid;
  const int rows = qMax(p_table->cells().size(), p_table->gridRowCount());
  const int columns = normalizedColumnCount(*p_table);
  grid.m_headerRows = p_table->hasHeaderRow() ? 1 : 0;
  grid.m_cells = p_table->cells();
  grid.m_cells.resize(rows);
  grid.m_alignments = p_table->alignments();
  grid.m_alignments.resize(columns, PreviewTableAlignment::None);
  grid.m_tags.resize(rows);
  grid.m_spans.resize(rows);
  m_rowTags.resize(rows);
  for (int r = 0; r < rows; ++r) {
    if (grid.m_cells.at(r).size() < columns) {
      grid.m_cells[r].resize(columns);
    }
    m_rowTags[r] = p_table->rowTag(r);
    auto &tags = grid.m_tags[r];
    auto &spans = grid.m_spans[r];
    tags.resize(columns);
    spans.resize(columns, QPoint(1, 1));
    if (r >= p_table->gridRowCount()) {
      continue;
    }
    for (int c = 0; c < p_table->gridColumnCount(); ++c) {
      if (p_table->isOrigin(r, c)) {
        spans[c] = QPoint(p_table->colSpan(r, c), p_table->rowSpan(r, c));
        tags[c] = p_table->cellTag(r, c);
      } else {
        spans[c] = QPoint();
      }
    }
  }
  grid.m_editable = grid.m_structural = grid.m_alignment = grid.m_deletable = true;
  return grid;
}

bool MarkdownTablePreviewAdapter::canChangeSpans() const {
  // Converting a prefixed table would lose its blockquote or list wrapper:
  // HTML tables are only recognized at top level.
  return m_syntax == PreviewTableSyntax::Html ||
         (m_delimiterPrefix.isEmpty() &&
          std::all_of(m_rowPrefixes.cbegin(), m_rowPrefixes.cend(),
                      [](const QString &p_prefix) { return p_prefix.isEmpty(); }));
}

bool MarkdownTablePreviewAdapter::isRoundTrippable(const TablePreviewDocument &p_document) const {
  if (p_document.rowCount() <= 0 || m_declaredColumnCount <= 0) {
    qCDebug(previewTableLog) << "not round-trippable: rows" << p_document.rowCount()
                             << "declared columns" << m_declaredColumnCount;
    return false;
  }
  if (m_syntax == PreviewTableSyntax::Html || p_document.hasMergedCells()) {
    return p_document.hasValidGrid();
  }
  if (p_document.columnCount() != m_declaredColumnCount) {
    qCDebug(previewTableLog) << "not round-trippable: a row is wider than the header declares -"
                             << p_document.columnCount() << "vs" << m_declaredColumnCount;
    return false;
  }
  if (!TablePreviewSerializer::arePrefixesSafe(m_rowPrefixes, m_delimiterPrefix)) {
    qCDebug(previewTableLog) << "not round-trippable: the block container prefixes cannot be"
                             << "reproduced - rows" << m_rowPrefixes << "delimiter"
                             << m_delimiterPrefix;
    return false;
  }
  return true;
}

void MarkdownTablePreviewAdapter::insertRow(int p_row, const QString &p_rowTag) {
  // Only the first row may carry a list marker. Body rows use the delimiter's
  // continuation prefix; inserted HTML rows use the supplied or generated opening tag.
  m_rowPrefixes.insert(p_row, m_delimiterPrefix);
  m_rowTags.insert(p_row, p_rowTag);
}

void MarkdownTablePreviewAdapter::removeRow(int p_row) {
  m_rowPrefixes.remove(p_row);
  m_rowTags.remove(p_row);
}

void MarkdownTablePreviewAdapter::swapRows(int p_rowA, int p_rowB) {
  if (p_rowA >= 0 && p_rowA < m_rowTags.size() && p_rowB >= 0 && p_rowB < m_rowTags.size() &&
      p_rowA != p_rowB) {
    std::swap(m_rowTags[p_rowA], m_rowTags[p_rowB]);
  }
}

void MarkdownTablePreviewAdapter::merged() {
  // GFM has no spans. Conversion to HTML is sticky even after splitting.
  if (m_syntax != PreviewTableSyntax::Html) {
    m_syntax = PreviewTableSyntax::Html;
    m_markdownBacked = true;
  }
}

QString MarkdownTablePreviewAdapter::serializeHtml(const TableGrid &p_grid,
                                                   int p_parseOptions) const {
  return TablePreviewHtmlSerializer::serialize(
      p_grid.m_cells, p_grid.m_spans, p_grid.m_tags, m_rowTags, m_openTag, p_grid.m_alignments,
      p_grid.m_headerRows > 0, m_markdownBacked, p_parseOptions);
}

bool MarkdownTablePreviewAdapter::canSerializeHtmlGrid(
    const TableGrid &p_grid, int p_parseOptions,
    const QVector<QString> &p_prospectiveRowTags) const {
  const int rows = p_grid.m_cells.size();
  if (rows <= 0 || p_grid.m_cells.first().isEmpty()) {
    return false;
  }
  QVector<QString> rowTags(rows);
  const QVector<QString> &srcTags =
      p_prospectiveRowTags.isEmpty() ? m_rowTags : p_prospectiveRowTags;
  const int copyTags = qMin(rows, srcTags.size());
  for (int r = 0; r < copyTags; ++r) {
    rowTags[r] = srcTags[r];
  }
  return !TablePreviewHtmlSerializer::serialize(
              p_grid.m_cells, p_grid.m_spans, p_grid.m_tags, rowTags, m_openTag,
              p_grid.m_alignments, p_grid.m_headerRows > 0, m_markdownBacked, p_parseOptions)
              .isEmpty();
}

QString MarkdownTablePreviewAdapter::serialize(const TablePreviewDocument &p_document, bool p_align,
                                               int p_parseOptions) const {
  if (!isRoundTrippable(p_document)) {
    return {};
  }
  if (m_syntax == PreviewTableSyntax::Html || p_document.hasMergedCells()) {
    return serializeHtml(p_document.grid(), p_parseOptions);
  }
  return TablePreviewSerializer::serialize(p_document.cells(), p_document.columnAlignments(),
                                           m_rowPrefixes, m_delimiterPrefix, p_align);
}

QString MarkdownTablePreviewAdapter::copySource(const TablePreviewDocument &p_document,
                                                bool p_align, int p_parseOptions) const {
  auto matrix = p_document.cells();
  if (m_syntax == PreviewTableSyntax::Html && !m_markdownBacked) {
    // Only the standalone pipe-table copy needs literal conversion. The
    // HTML write-back and Markdown-backed cells retain their source.
    for (auto &row : matrix) {
      for (auto &cell : row) {
        cell = MarkdownText::toMarkdown(cell, MarkdownText::Context::TableCell,
                                        (p_parseOptions & ~CMARK_OPT_NO_EXTENSIONS) |
                                            CMARK_OPT_VIEWER | CMARK_OPT_LINKIFY);
        if (cell.isNull()) {
          return {};
        }
      }
    }
  }
  // The copy stands on its own outside any list or blockquote, and can
  // safely include the wider body rows a source replacement would refuse.
  return TablePreviewSerializer::serialize(matrix, p_document.columnAlignments(),
                                           QVector<QString>(matrix.size()), QString(), p_align);
}

TableCellSyntax
MarkdownTablePreviewAdapter::Highlights::parse(const QString &p_source, int p_parseOptions,
                                               const QVector<QTextCharFormat> &p_styles,
                                               bool p_collectConcealSyntax) {
  auto parsed = md::parseInlineSnippet(p_source, p_parseOptions, p_collectConcealSyntax);
  if (!parsed.blocksHighlights.isEmpty()) {
    m_units = std::move(parsed.blocksHighlights.first());
  }
  m_overlays = parsed.blockOverlays.take(0);
  TableCellSyntax result;
  result.m_formats = resolve(p_styles);
  result.imageElements.reserve(parsed.imageElements.size());
  for (auto &element : parsed.imageElements) {
    result.imageElements.append(
        {element.m_startPos, element.m_endPos, std::move(element.m_destination)});
  }
  result.mathElements.reserve(parsed.mathElements.size());
  for (const auto &element : std::as_const(parsed.mathElements)) {
    result.mathElements.append({element.m_startPos, element.m_endPos, {}});
  }
  result.m_concealRanges = std::move(parsed.concealRanges);
  result.m_lineBreaks.reserve(parsed.inlineLineBreaks.size());
  for (const auto &br : std::as_const(parsed.inlineLineBreaks)) {
    result.m_lineBreaks.append({br.m_startPos, br.m_endPos});
  }
  return result;
}

QVector<PreviewFormatRun>
MarkdownTablePreviewAdapter::Highlights::resolve(const QVector<QTextCharFormat> &p_styles) const {
  return md::resolveFormatRuns(m_units, p_styles, m_overlays);
}

void MarkdownTablePreviewAdapter::format(VTextEdit *p_edit, TypeAction p_action) {
  // Markdown selects both markers so a repeated action unwraps the same span.
  // Other languages restore their own selection inside the shared edit guard.
  const auto before = p_edit->textCursor();
  QTextCursor start(p_edit->document());
  QTextCursor end(p_edit->document());
  const bool selected = before.hasSelection();
  if (selected) {
    start.setPosition(before.selectionStart());
    start.setKeepPositionOnInsert(true);
    end.setPosition(before.selectionEnd());
  }
  switch (p_action) {
  case TypeAction::TypeBold:
    MarkdownUtils::typeBold(p_edit);
    break;
  case TypeAction::TypeItalic:
    MarkdownUtils::typeItalic(p_edit);
    break;
  case TypeAction::TypeStrikethrough:
    MarkdownUtils::typeStrikethrough(p_edit);
    break;
  case TypeAction::TypeMark:
    MarkdownUtils::typeMark(p_edit);
    break;
  case TypeAction::TypeCode:
    MarkdownUtils::typeCode(p_edit);
    break;
  case TypeAction::TypeMath:
    MarkdownUtils::typeMath(p_edit);
    break;
  default:
    Q_UNREACHABLE();
  }
  if (selected) {
    // Qt's insertion affinity holds the position, not the selection anchor.
    QTextCursor selection(p_edit->document());
    selection.setPosition(start.position());
    selection.setPosition(end.position(), QTextCursor::KeepAnchor);
    p_edit->setTextCursor(selection);
  }
}

namespace {

QString stripCssCommentsAndWhitespace(const QString &p_text) {
  QString out;
  out.reserve(p_text.size());
  int i = 0;
  const int len = p_text.size();
  while (i < len) {
    if (i + 1 < len && p_text.at(i) == QLatin1Char('/') && p_text.at(i + 1) == QLatin1Char('*')) {
      const int close = p_text.indexOf(QStringLiteral("*/"), i + 2);
      if (close < 0) {
        break;
      }
      i = close + 2;
      continue;
    }
    if (!p_text.at(i).isSpace()) {
      out.append(p_text.at(i));
    }
    ++i;
  }
  return out;
}

QStringList splitCssDeclarations(const QString &p_style) {
  QStringList parts;
  int start = 0;
  int parenDepth = 0;
  QChar quote;
  const int len = p_style.size();
  for (int i = 0; i < len; ++i) {
    const QChar ch = p_style.at(i);
    if (!quote.isNull()) {
      if (ch == QLatin1Char('\\') && i + 1 < len) {
        ++i;
        continue;
      }
      if (ch == quote) {
        quote = QChar();
      }
      continue;
    }
    if (ch == QLatin1Char('/') && i + 1 < len && p_style.at(i + 1) == QLatin1Char('*')) {
      const int close = p_style.indexOf(QStringLiteral("*/"), i + 2);
      if (close < 0) {
        break;
      }
      i = close + 1;
      continue;
    }
    if (ch == QLatin1Char('\'') || ch == QLatin1Char('"')) {
      quote = ch;
      continue;
    }
    if (ch == QLatin1Char('\\') && i + 1 < len) {
      ++i;
      continue;
    }
    if (ch == QLatin1Char('(')) {
      ++parenDepth;
      continue;
    }
    if (ch == QLatin1Char(')') && parenDepth > 0) {
      --parenDepth;
      continue;
    }
    if (ch == QLatin1Char(';') && parenDepth == 0) {
      parts.append(p_style.mid(start, i - start));
      start = i + 1;
    }
  }
  if (start < len) {
    parts.append(p_style.mid(start));
  }
  return parts;
}

int findCssColon(const QString &p_decl) {
  QChar quote;
  const int len = p_decl.size();
  for (int i = 0; i < len; ++i) {
    const QChar ch = p_decl.at(i);
    if (!quote.isNull()) {
      if (ch == QLatin1Char('\\') && i + 1 < len) {
        ++i;
        continue;
      }
      if (ch == quote) {
        quote = QChar();
      }
      continue;
    }
    if (ch == QLatin1Char('/') && i + 1 < len && p_decl.at(i + 1) == QLatin1Char('*')) {
      const int close = p_decl.indexOf(QStringLiteral("*/"), i + 2);
      if (close < 0) {
        return -1;
      }
      i = close + 1;
      continue;
    }
    if (ch == QLatin1Char('\'') || ch == QLatin1Char('"')) {
      quote = ch;
      continue;
    }
    if (ch == QLatin1Char('\\') && i + 1 < len) {
      ++i;
      continue;
    }
    if (ch == QLatin1Char(':')) {
      return i;
    }
  }
  return -1;
}

QString mergeClipboardStyle(const QString &p_existingStyle, const QString &p_property,
                            const QString &p_value) {
  const QString target = p_property.toLower();
  const QStringList parts = splitCssDeclarations(p_existingStyle);
  QStringList kept;
  kept.reserve(parts.size() + 1);
  for (const QString &rawPart : parts) {
    const QString part = rawPart.trimmed();
    if (part.isEmpty()) {
      continue;
    }
    const int colon = findCssColon(part);
    if (colon > 0) {
      const QString prop = stripCssCommentsAndWhitespace(part.left(colon)).toLower();
      if (prop == target ||
          (target == QLatin1String("border") && prop.startsWith(QLatin1String("border-")) &&
           prop != QLatin1String("border-collapse") && prop != QLatin1String("border-spacing"))) {
        continue;
      }
    }
    kept.append(part);
  }
  kept.append(QStringLiteral("%1: %2").arg(p_property, p_value));
  return kept.join(QStringLiteral("; ")) + QLatin1Char(';');
}

QString applyClipboardTableBorders(const QString &p_html) {
  if (p_html.isEmpty()) {
    return p_html;
  }

  QString out;
  out.reserve(p_html.size() + 256);

  const QStringView htmlView(p_html);
  int pos = 0;
  const int len = p_html.size();
  while (pos < len) {
    const int lt = p_html.indexOf(QLatin1Char('<'), pos);
    if (lt < 0) {
      out.append(htmlView.mid(pos));
      break;
    }
    if (lt > pos) {
      out.append(htmlView.mid(pos, lt - pos));
    }

    // Preserve HTML comments (including `<!--vte-md:...-->` payloads) verbatim.
    if (htmlView.mid(lt, 4) == QLatin1String("<!--")) {
      const int closeComment = p_html.indexOf(QStringLiteral("-->"), lt + 4);
      const int end = closeComment < 0 ? len : closeComment + 3;
      out.append(htmlView.mid(lt, end - lt));
      pos = end;
      continue;
    }

    int i = lt + 1;
    if (i < len && p_html.at(i) == QLatin1Char('/')) {
      const int tagEnd = htmltag::skipTag(p_html, lt);
      const int end = tagEnd < 0 ? lt + 1 : tagEnd;
      out.append(htmlView.mid(lt, end - lt));
      pos = end;
      continue;
    }

    if (i >= len || !htmltag::isNameStart(p_html.at(i))) {
      out.append(QLatin1Char('<'));
      pos = lt + 1;
      continue;
    }

    const int nameStart = i;
    ++i;
    while (i < len && htmltag::isNameChar(p_html.at(i))) {
      ++i;
    }
    const QString tagName = p_html.mid(nameStart, i - nameStart).toLower();
    const int tagEnd = htmltag::skipTag(p_html, lt);
    if (tagEnd < 0) {
      out.append(htmlView.mid(lt));
      break;
    }

    const QString tag = p_html.mid(lt, tagEnd - lt);
    const bool isTable = tagName == QLatin1String("table");
    const bool isCell = tagName == QLatin1String("th") || tagName == QLatin1String("td");
    if (isTable || isCell) {
      QVector<HtmlAttr> attrs;
      int parsedEnd = -1;
      if (htmltag::parseAttrs(tag, i - lt, tag.size(), 0, attrs, parsedEnd)) {
        const HtmlAttr *styleAttr = htmltag::findAttr(attrs, "style");
        const QString existingStyle = styleAttr ? styleAttr->m_value : QString();
        const QString merged =
            isTable ? mergeClipboardStyle(existingStyle, QStringLiteral("border-collapse"),
                                          QStringLiteral("collapse"))
                    : mergeClipboardStyle(existingStyle, QStringLiteral("border"),
                                          QStringLiteral("1px solid #888888"));
        out.append(rewriteHtmlTagAttr(tag, QStringLiteral("style"), merged));
      } else {
        out.append(tag);
      }
    } else {
      out.append(tag);
    }
    pos = tagEnd;
  }

  return out;
}

} // namespace

QString MarkdownTablePreviewAdapter::copyHtml(const TablePreviewDocument &p_document,
                                              int p_parseOptions) const {
  // An HTML-backed or merged table keeps its spans and verbatim tags. Both
  // paths add inline borders for paste into rich text targets.
  if (m_syntax == PreviewTableSyntax::Html || p_document.hasMergedCells()) {
    return applyClipboardTableBorders(serializeHtml(p_document.grid(), p_parseOptions));
  }

  // Never padded: alignment padding would add whitespace to cell payloads.
  const QString markdown = copySource(p_document, false, p_parseOptions);
  if (markdown.isEmpty()) {
    return {};
  }

  const QByteArray utf8 = markdown.toUtf8();
  std::unique_ptr<char, decltype(&std::free)> rendered(
      cmark_markdown_to_html(utf8.constData(), static_cast<size_t>(utf8.size()),
                             p_parseOptions & ~CMARK_OPT_UNSAFE),
      &std::free);
  if (!rendered) {
    return {};
  }

  QString html = QString::fromUtf8(rendered.get());
  // Drop only cmark's final newline, preserving whitespace inside preformatted cells.
  if (html.endsWith(QLatin1Char('\n'))) {
    html.chop(1);
  }
  return applyClipboardTableBorders(html);
}

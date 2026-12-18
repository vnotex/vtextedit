#include "markdowntableserializer.h"

#include <tablepreview/tablepreviewmodel.h>
#include <utils/htmltagparse.h>
#include <vtextedit/htmltablescanner.h>

#include <cmark.h>

#include <algorithm>
#include <cstdlib>
#include <memory>

using namespace vte;
using namespace vte::table;

// ---------------------------------------------------------------------------
// TablePreviewSerializer
// ---------------------------------------------------------------------------

QString TablePreviewSerializer::escapeCell(const QString &p_cell, QVector<int> *p_sourceOffsets) {
  QString result;
  result.reserve(p_cell.size());
  if (p_sourceOffsets) {
    p_sourceOffsets->clear();
    p_sourceOffsets->reserve(p_cell.size() + 1);
    p_sourceOffsets->append(0);
  }

  int backslashes = 0;
  for (int i = 0; i < p_cell.size(); ++i) {
    const QChar ch = p_cell.at(i);
    if (ch == QLatin1Char('|') && (backslashes % 2) == 0) {
      result.append(QLatin1Char('\\'));
      if (p_sourceOffsets) {
        p_sourceOffsets->append(i);
      }
    }

    result.append(ch);
    if (p_sourceOffsets) {
      p_sourceOffsets->append(i + 1);
    }

    if (ch == QLatin1Char('\\')) {
      ++backslashes;
    } else {
      backslashes = 0;
    }
  }

  return result;
}

static bool isContinuationPrefix(const QString &p_prefix) {
  for (int i = 0; i < p_prefix.size(); ++i) {
    const QChar ch = p_prefix.at(i);
    if (ch != QLatin1Char(' ') && ch != QLatin1Char('\t') && ch != QLatin1Char('>')) {
      return false;
    }
  }

  return true;
}

bool TablePreviewSerializer::arePrefixesSafe(const QVector<QString> &p_rowPrefixes,
                                             const QString &p_delimiterPrefix) {
  if (p_rowPrefixes.isEmpty()) {
    return false;
  }

  // Every row after the header shares the delimiter row's prefix, which must
  // not contain a list marker: repeating a marker would create new list items.
  if (!isContinuationPrefix(p_delimiterPrefix)) {
    return false;
  }

  for (int i = 1; i < p_rowPrefixes.size(); ++i) {
    if (p_rowPrefixes[i] != p_delimiterPrefix) {
      return false;
    }
  }

  return true;
}

// Ceiling on a padded column's display width. Above it the aligned form is
// abandoned for the whole table.
static const int c_maxAlignedColumnWidth = 200;

// Every East Asian Width `W` (Wide) and `F` (Fullwidth) range of Unicode 15.1,
// taken from EastAsianWidth.txt of that version, with adjacent ranges merged
// and kept sorted so it can be binary searched. Regenerate wholesale against a
// named version if it is ever refreshed - hand editing it is how a wrong
// classification gets in.
//
// The ad-hoc "CJK blocks" approximation is deliberately not used: it misses
// U+231A-U+231B, the U+1F300 emoji planes and everything above the BMP, all of
// which a user can paste into a cell.
struct EastAsianWideRange {
  uint m_first;
  uint m_last;
};

static const EastAsianWideRange c_eastAsianWideRanges[] = {
    {0x1100, 0x115F},   {0x231A, 0x231B},   {0x2329, 0x232A},   {0x23E9, 0x23EC},
    {0x23F0, 0x23F0},   {0x23F3, 0x23F3},   {0x25FD, 0x25FE},   {0x2614, 0x2615},
    {0x2648, 0x2653},   {0x267F, 0x267F},   {0x2693, 0x2693},   {0x26A1, 0x26A1},
    {0x26AA, 0x26AB},   {0x26BD, 0x26BE},   {0x26C4, 0x26C5},   {0x26CE, 0x26CE},
    {0x26D4, 0x26D4},   {0x26EA, 0x26EA},   {0x26F2, 0x26F3},   {0x26F5, 0x26F5},
    {0x26FA, 0x26FA},   {0x26FD, 0x26FD},   {0x2705, 0x2705},   {0x270A, 0x270B},
    {0x2728, 0x2728},   {0x274C, 0x274C},   {0x274E, 0x274E},   {0x2753, 0x2755},
    {0x2757, 0x2757},   {0x2795, 0x2797},   {0x27B0, 0x27B0},   {0x27BF, 0x27BF},
    {0x2B1B, 0x2B1C},   {0x2B50, 0x2B50},   {0x2B55, 0x2B55},   {0x2E80, 0x2E99},
    {0x2E9B, 0x2EF3},   {0x2F00, 0x2FD5},   {0x2FF0, 0x303E},   {0x3041, 0x3096},
    {0x3099, 0x30FF},   {0x3105, 0x312F},   {0x3131, 0x318E},   {0x3190, 0x31E3},
    {0x31EF, 0x321E},   {0x3220, 0x3247},   {0x3250, 0x4DBF},   {0x4E00, 0xA48C},
    {0xA490, 0xA4C6},   {0xA960, 0xA97C},   {0xAC00, 0xD7A3},   {0xF900, 0xFAFF},
    {0xFE10, 0xFE19},   {0xFE30, 0xFE52},   {0xFE54, 0xFE66},   {0xFE68, 0xFE6B},
    {0xFF01, 0xFF60},   {0xFFE0, 0xFFE6},   {0x16FE0, 0x16FE4}, {0x16FF0, 0x16FF1},
    {0x17000, 0x187F7}, {0x18800, 0x18CD5}, {0x18D00, 0x18D08}, {0x1AFF0, 0x1AFF3},
    {0x1AFF5, 0x1AFFB}, {0x1AFFD, 0x1AFFE}, {0x1B000, 0x1B122}, {0x1B132, 0x1B132},
    {0x1B150, 0x1B152}, {0x1B155, 0x1B155}, {0x1B164, 0x1B167}, {0x1B170, 0x1B2FB},
    {0x1F004, 0x1F004}, {0x1F0CF, 0x1F0CF}, {0x1F18E, 0x1F18E}, {0x1F191, 0x1F19A},
    {0x1F200, 0x1F202}, {0x1F210, 0x1F23B}, {0x1F240, 0x1F248}, {0x1F250, 0x1F251},
    {0x1F260, 0x1F265}, {0x1F300, 0x1F320}, {0x1F32D, 0x1F335}, {0x1F337, 0x1F37C},
    {0x1F37E, 0x1F393}, {0x1F3A0, 0x1F3CA}, {0x1F3CF, 0x1F3D3}, {0x1F3E0, 0x1F3F0},
    {0x1F3F4, 0x1F3F4}, {0x1F3F8, 0x1F43E}, {0x1F440, 0x1F440}, {0x1F442, 0x1F4FC},
    {0x1F4FF, 0x1F53D}, {0x1F54B, 0x1F54E}, {0x1F550, 0x1F567}, {0x1F57A, 0x1F57A},
    {0x1F595, 0x1F596}, {0x1F5A4, 0x1F5A4}, {0x1F5FB, 0x1F64F}, {0x1F680, 0x1F6C5},
    {0x1F6CC, 0x1F6CC}, {0x1F6D0, 0x1F6D2}, {0x1F6D5, 0x1F6D7}, {0x1F6DC, 0x1F6DF},
    {0x1F6EB, 0x1F6EC}, {0x1F6F4, 0x1F6FC}, {0x1F7E0, 0x1F7EB}, {0x1F7F0, 0x1F7F0},
    {0x1F90C, 0x1F93A}, {0x1F93C, 0x1F945}, {0x1F947, 0x1F9FF}, {0x1FA70, 0x1FA7C},
    {0x1FA80, 0x1FA88}, {0x1FA90, 0x1FABD}, {0x1FABF, 0x1FAC5}, {0x1FACE, 0x1FADB},
    {0x1FAE0, 0x1FAE8}, {0x1FAF0, 0x1FAF8}, {0x20000, 0x2FFFD}, {0x30000, 0x3FFFD}};

static bool isEastAsianWide(uint p_code) {
  int low = 0;
  int high = static_cast<int>(sizeof(c_eastAsianWideRanges) / sizeof(c_eastAsianWideRanges[0])) - 1;
  while (low <= high) {
    const int mid = low + (high - low) / 2;
    if (p_code < c_eastAsianWideRanges[mid].m_first) {
      high = mid - 1;
    } else if (p_code > c_eastAsianWideRanges[mid].m_last) {
      low = mid + 1;
    } else {
      return true;
    }
  }

  return false;
}

// Display width of @p_text in terminal-style columns: an East Asian `W`/`F`
// code point counts 2, a combining mark counts 0, everything else counts 1.
//
// Measured over UCS-4 CODE POINTS - surrogate pairs are combined first - so an
// astral wide character scores 2 rather than 4, and an astral combining mark
// scores 0 rather than 2.
//
// The scan SATURATES at @p_ceiling: it returns as soon as the accumulated
// width passes it. No int can overflow, and a pathologically long cell is not
// scanned to its end just to be rejected.
static int displayWidth(const QString &p_text, int p_ceiling) {
  int width = 0;
  for (int i = 0; i < p_text.size(); ++i) {
    const QChar ch = p_text.at(i);
    uint code = ch.unicode();
    if (ch.isHighSurrogate() && i + 1 < p_text.size() && p_text.at(i + 1).isLowSurrogate()) {
      code = QChar::surrogateToUcs4(ch, p_text.at(i + 1));
      ++i;
    }

    const auto category = QChar::category(code);
    if (category == QChar::Mark_NonSpacing || category == QChar::Mark_Enclosing) {
      continue;
    }

    width += isEastAsianWide(code) ? 2 : 1;
    if (width > p_ceiling) {
      return width;
    }
  }

  return width;
}

// The delimiter markers are emitted at @p_width dashes, or at their minimum
// readable length when the column is narrower than that: the compact form the
// serializer writes by default is the case where @p_width is the minimum, and
// the opt-in aligned form is the case where it is the column's display width.
// The `:` markers always stay at the edges.
static QString alignmentMarker(PreviewTableAlignment p_alignment, int p_width) {
  switch (p_alignment) {
  case PreviewTableAlignment::Left:
    return QLatin1String(":") + QString(qMax(3, p_width - 1), QLatin1Char('-'));
  case PreviewTableAlignment::Right:
    return QString(qMax(3, p_width - 1), QLatin1Char('-')) + QLatin1String(":");
  case PreviewTableAlignment::Center:
    return QLatin1String(":") + QString(qMax(3, p_width - 2), QLatin1Char('-')) +
           QLatin1String(":");
  default:
    return QString(qMax(3, p_width), QLatin1Char('-'));
  }
}

// The width the delimiter marker of @p_alignment occupies at its minimum
// readable length: 3 for None, 4 for Left/Right, 5 for Center. A column is
// never padded below this, because the marker itself cannot shrink.
static int minimumMarkerWidth(PreviewTableAlignment p_alignment) {
  switch (p_alignment) {
  case PreviewTableAlignment::Left:
  case PreviewTableAlignment::Right:
    return 4;
  case PreviewTableAlignment::Center:
    return 5;
  default:
    return 3;
  }
}

// Place @p_cell inside a field of @p_width display columns, per the column's
// alignment: None/Left pad on the right, Right pads on the left, Center splits
// with the odd column going to the right.
static QString padCell(const QString &p_cell, int p_width, PreviewTableAlignment p_alignment) {
  const int pad = p_width - displayWidth(p_cell, p_width);
  if (pad <= 0) {
    return p_cell;
  }

  switch (p_alignment) {
  case PreviewTableAlignment::Right:
    return QString(pad, QLatin1Char(' ')) + p_cell;
  case PreviewTableAlignment::Center: {
    const int left = pad / 2;
    return QString(left, QLatin1Char(' ')) + p_cell + QString(pad - left, QLatin1Char(' '));
  }
  default:
    return p_cell + QString(pad, QLatin1Char(' '));
  }
}

QString TablePreviewSerializer::serialize(const QVector<QVector<QString>> &p_cells,
                                          const QVector<PreviewTableAlignment> &p_alignments,
                                          const QVector<QString> &p_rowPrefixes,
                                          const QString &p_delimiterPrefix, bool p_align) {
  if (p_cells.isEmpty() || p_cells.size() != p_rowPrefixes.size()) {
    return QString();
  }

  if (!arePrefixesSafe(p_rowPrefixes, p_delimiterPrefix)) {
    return QString();
  }

  // The model width is the maximum of the header, the alignment row and every
  // body row: nothing is ever discarded.
  int columns = p_alignments.size();
  for (const auto &row : p_cells) {
    columns = qMax(columns, row.size());
  }

  if (columns <= 0) {
    return QString();
  }

  QVector<QString> escaped;
  escaped.reserve(p_cells.size() * columns);
  for (const auto &row : p_cells) {
    for (int c = 0; c < columns; ++c) {
      const QString raw = c < row.size() ? row[c] : QString();
      if (hasLineSeparator(raw)) {
        return QString();
      }

      escaped.append(escapeCell(raw));
    }
  }

  auto columnAlignment = [&](int p_column) {
    return p_column < p_alignments.size() ? p_alignments[p_column] : PreviewTableAlignment::None;
  };

  // Per column display widths, empty when the table is emitted compact. The
  // ceiling is checked per TABLE, not per column: a mixed table would
  // otherwise produce output the user cannot predict. Beyond it, one long cell
  // would amplify the source by the row count - the very thing the compact
  // contract exists to prevent - so the whole table falls back to compact.
  // This is NOT a failure path: it emits, it does not reject.
  QVector<int> widths;
  if (p_align) {
    widths.resize(columns);
    bool oversized = false;
    for (int c = 0; c < columns && !oversized; ++c) {
      int width = minimumMarkerWidth(columnAlignment(c));
      for (int r = 0; r < p_cells.size(); ++r) {
        width = qMax(width, displayWidth(escaped[r * columns + c], c_maxAlignedColumnWidth));
        if (width > c_maxAlignedColumnWidth) {
          oversized = true;
          break;
        }
      }

      widths[c] = width;
    }

    if (oversized) {
      widths.clear();
    }
  }

  auto emitRow = [&](const QString &p_prefix, int p_rowIdx) {
    QString line = p_prefix;
    line.append(QLatin1Char('|'));
    for (int c = 0; c < columns; ++c) {
      const QString &cell = escaped[p_rowIdx * columns + c];
      line.append(QLatin1Char(' '));
      line.append(widths.isEmpty() ? cell : padCell(cell, widths[c], columnAlignment(c)));
      line.append(QLatin1String(" |"));
    }
    return line;
  };

  QStringList lines;
  lines.append(emitRow(p_rowPrefixes[0], 0));

  {
    QString line = p_delimiterPrefix;
    line.append(QLatin1Char('|'));
    for (int c = 0; c < columns; ++c) {
      const auto alignment = columnAlignment(c);
      line.append(QLatin1Char(' '));
      line.append(
          alignmentMarker(alignment, widths.isEmpty() ? minimumMarkerWidth(alignment) : widths[c]));
      line.append(QLatin1String(" |"));
    }
    lines.append(line);
  }

  for (int r = 1; r < p_cells.size(); ++r) {
    lines.append(emitRow(p_rowPrefixes[r], r));
  }

  return lines.join(QLatin1Char('\n'));
}

// ---------------------------------------------------------------------------
// TablePreviewHtmlSerializer
// ---------------------------------------------------------------------------

namespace {
// The name of the alignment attribute, and the one place its values are
// spelled, so the serializer and the scanner cannot disagree on the vocabulary
// the canonical subset admits.
QString alignmentAttrValue(PreviewTableAlignment p_alignment) {
  switch (p_alignment) {
  case PreviewTableAlignment::Left:
    return QStringLiteral("left");
  case PreviewTableAlignment::Center:
    return QStringLiteral("center");
  case PreviewTableAlignment::Right:
    return QStringLiteral("right");
  default:
    return QString();
  }
}
} // namespace

QString TablePreviewHtmlSerializer::renderCellHtml(const QString &p_markdown, int p_parseOptions) {
  if (p_markdown.isEmpty()) {
    return QString();
  }

  const QByteArray utf8 = p_markdown.toUtf8();
  // Parsing follows the editor profile; output remains safe generic HTML.
  std::unique_ptr<char, decltype(&std::free)> rendered(
      cmark_markdown_to_html(utf8.constData(), static_cast<size_t>(utf8.size()),
                             p_parseOptions & ~CMARK_OPT_UNSAFE),
      &std::free);
  if (!rendered) {
    return QString();
  }

  QString html = QString::fromUtf8(rendered.get());
  while (html.endsWith(QLatin1Char('\n'))) {
    html.chop(1);
  }

  // A single wrapping paragraph is unwrapped, so ordinary prose round-trips as
  // inline content rather than as a block inside a cell.
  if (html.startsWith(QLatin1String("<p>")) && html.endsWith(QLatin1String("</p>")) &&
      html.indexOf(QLatin1String("<p>"), 3) < 0) {
    html = html.mid(3, html.size() - 7);
  }

  // Everything that is still a line break becomes `&#10;`. See the header for
  // why a space would be wrong inside a `<pre>`.
  QString single;
  single.reserve(html.size());
  for (int i = 0; i < html.size(); ++i) {
    const QChar ch = html.at(i);
    if (ch == QLatin1Char('\r')) {
      // A CRLF collapses to one reference rather than two.
      if (i + 1 < html.size() && html.at(i + 1) == QLatin1Char('\n')) {
        continue;
      }
      single += QLatin1String("&#10;");
      continue;
    }
    if (isLineSeparator(ch.unicode())) {
      single += QLatin1String("&#10;");
      continue;
    }
    single += ch;
  }

  // Belt and braces: the loop above cannot leave one behind, but emitting a
  // multi-line cell is exactly the failure that leaves the user with raw HTML
  // and no sheet, so it is verified rather than assumed.
  if (hasLineSeparator(single)) {
    return QString();
  }

  return single;
}

QString TablePreviewHtmlSerializer::payloadComment(const QString &p_text) {
  return QString::fromLatin1(c_vteMarkdownPayloadPrefix) + escapePayload(p_text) +
         QStringLiteral("-->");
}

QString TablePreviewHtmlSerializer::serialize(
    const QVector<QVector<QString>> &p_cells, const QVector<QVector<QPoint>> &p_spans,
    const QVector<QVector<QString>> &p_cellTags, const QVector<QString> &p_rowTags,
    const QString &p_openTag, const QVector<PreviewTableAlignment> &p_alignments,
    bool p_hasHeaderRow, bool p_markdownBacked, int p_parseOptions) {
  const int rows = p_cells.size();
  if (rows <= 0 || p_spans.size() != rows) {
    return QString();
  }

  int columns = 0;
  for (const auto &row : p_cells) {
    columns = qMax(columns, row.size());
  }
  if (columns <= 0) {
    return QString();
  }

  QStringList lines;
  // GENERATING an open tag, not matching one. The drift gate in
  // test_markdownparser forbids pattern-matching a table tag outside the single
  // scanner; spelling a fresh one is the serializer's job.
  lines.append(p_openTag.isEmpty() ? QStringLiteral("<table>") : p_openTag); // html-table-allow:

  for (int r = 0; r < rows; ++r) {
    if (p_spans.at(r).size() < columns) {
      return QString();
    }

    lines.append(p_rowTags.value(r).isEmpty() ? QStringLiteral("<tr>") : p_rowTags.value(r));

    for (int c = 0; c < columns; ++c) {
      const QPoint span = p_spans.at(r).at(c);
      if (span.x() <= 0 || span.y() <= 0) {
        // A covered slot emits nothing at all: it belongs to an origin above or
        // to the left, which has already carried it in its `colspan`/`rowspan`.
        continue;
      }

      const QString text = p_cells.at(r).value(c);
      if (hasLineSeparator(text)) {
        // Exactly what the Markdown serializer refuses, and for the same
        // reason: a cell's inner source must lie on one line (D-i).
        return QString();
      }

      const bool header = p_hasHeaderRow && r == 0;
      QString tag = p_cellTags.value(r).value(c);
      if (tag.isEmpty()) {
        // Generated by an insert or a split: a fresh tag is the only case in
        // which one is spelled from scratch (decision D-g).
        tag = header ? QStringLiteral("<th>") : QStringLiteral("<td>");
      }

      // Attribute-LOCAL rewrites, never a regenerated tag: `class`, `style`,
      // `data-*` and anything else the author wrote survive.
      tag = rewriteHtmlTagAttr(tag, QStringLiteral("colspan"),
                               span.x() > 1 ? QString::number(span.x()) : QString());
      tag = rewriteHtmlTagAttr(tag, QStringLiteral("rowspan"),
                               span.y() > 1 ? QString::number(span.y()) : QString());
      tag = rewriteHtmlTagAttr(tag, QStringLiteral("align"),
                               alignmentAttrValue(p_alignments.value(c)));

      QString inner;
      if (p_markdownBacked) {
        // Decision D-b/D-c: the comment carries the source and always wins. A
        // hand edit to the rendered half is destroyed at the next commit.
        const QString renderedHtml =
            TablePreviewHtmlSerializer::renderCellHtml(text, p_parseOptions);
        if (!text.isEmpty() && renderedHtml.isEmpty()) {
          // The payload could not be rendered to a single line. Fail closed.
          return QString();
        }
        inner = TablePreviewHtmlSerializer::payloadComment(text) + renderedHtml;
      } else {
        // Decision D-d: an HTML-only table's cells are literal text both ways,
        // and no comment is EVER synthesized for one.
        inner = text;
      }

      const QString closing = header ? QStringLiteral("</th>") : QStringLiteral("</td>");
      lines.append(tag + inner + closing);
    }

    lines.append(QStringLiteral("</tr>"));
  }

  lines.append(QStringLiteral("</table>"));
  const QString source = lines.join(QLatin1Char('\n'));

  // SELF-VERIFICATION, and the whole reason every path above may fail closed.
  //
  // A commit whose output the scanner then refuses is unrecoverable in place:
  // the source is replaced, the re-parse finds no table, and the user is left
  // with raw HTML and no sheet. Emitting text that merely LOOKS right is not
  // enough - an HTML-only table's cells are written verbatim, so a cell edited
  // to hold `</td>` or an unbalanced raw-text tag would reshape the table, and
  // a duplicate structural attribute in an authored tag would change its
  // geometry. So the finished string is handed to the very scanner that will
  // read it back, and anything but an exact match is a refusal.
  RawTextState state;
  const auto rescanned = scanHtmlTables(source, 0, &state);
  if (rescanned.size() != 1 || !state.m_element.isEmpty()) {
    return QString();
  }

  const auto &check = rescanned.first();
  // The classification is recomputed EXACTLY as the walker computes it, never
  // tested piecemeal: an HTML-only table is legitimately allowed to carry a
  // malformed payload comment in its verbatim cell text (D-n), and rejecting
  // that outright would make such a table unwritable rather than merely
  // literal.
  const bool rescannedMarkdownBacked = check.m_anyPayloadPresent && !check.m_anyPayloadMalformed;
  if (check.m_tableStart != 0 || check.m_tableEnd != source.size() || check.m_rowCount != rows ||
      check.m_columnCount != columns || check.m_hasHeaderRow != p_hasHeaderRow ||
      rescannedMarkdownBacked != p_markdownBacked) {
    return QString();
  }

  for (int r = 0; r < rows; ++r) {
    for (int c = 0; c < columns; ++c) {
      const QPoint span = p_spans.at(r).at(c);
      const QPoint origin = check.originAt(r, c);
      if (span.x() > 0 && span.y() > 0) {
        // An origin must come back as one, with the very same box.
        const auto *cell = check.cellAt(r, c);
        if (origin != QPoint(c, r) || !cell || cell->m_colSpan != span.x() ||
            cell->m_rowSpan != span.y()) {
          return QString();
        }
      } else if (origin == QPoint(c, r)) {
        // A covered slot must not come back as an origin.
        return QString();
      }
    }
  }

  return source;
}

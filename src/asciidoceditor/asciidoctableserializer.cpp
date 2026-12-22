#include "asciidoctableserializer.h"

#include <attr_list.h>
#include <parser.hpp>

#include <QRegularExpression>
#include <QStringTokenizer>

#include <array>

namespace vte {
namespace {
namespace aq = asciiquack;
using Alignment = PreviewTableAlignment;

// Native rows contain origins only, including an empty row for a completely
// covered band. Never allocate based on an unchecked user-supplied span.
bool project(const adoc::Block &p_block, TableGrid &p_grid) {
  const auto rows = p_block.m_rows.size();
  if (rows == 0 || rows > TableGrid::c_maxCells || p_block.m_headerRows < 0 ||
      p_block.m_headerRows > rows) {
    return false;
  }
  int columns = 0;
  for (const auto &cell : p_block.m_rows.first()) {
    if (cell.m_colSpan < 1 || cell.m_colSpan > TableGrid::c_maxColumns - columns) {
      return false;
    }
    columns += cell.m_colSpan;
  }
  if (columns == 0 || rows * columns > TableGrid::c_maxCells) {
    return false;
  }

  p_grid.m_headerRows = p_block.m_headerRows;
  p_grid.m_alignments.fill(Alignment::None, columns);
  p_grid.m_columnTags.resize(columns);
  p_grid.m_cells.reserve(rows);
  p_grid.m_spans.reserve(rows);
  p_grid.m_tags.reserve(rows);
  std::array<int, TableGrid::c_maxColumns> occupiedUntil{};
  for (int r = 0; r < rows; ++r) {
    auto &cells = p_grid.m_cells.emplaceBack(columns);
    auto &spans = p_grid.m_spans.emplaceBack(columns);
    p_grid.m_tags.emplaceBack(columns);
    int c = 0;
    for (const auto &cell : p_block.m_rows.at(r)) {
      while (c < columns && occupiedUntil[c] > r) {
        ++c;
      }
      if (cell.m_colSpan < 1 || cell.m_colSpan > columns - c || cell.m_rowSpan < 1 ||
          cell.m_rowSpan > rows - r) {
        return false;
      }
      cells[c] = cell.m_text;
      spans[c] = QPoint(cell.m_colSpan, cell.m_rowSpan);
      for (int i = 0; i < cell.m_colSpan; ++i, ++c) {
        if (occupiedUntil[c] > r) {
          return false;
        }
        occupiedUntil[c] = r + cell.m_rowSpan;
      }
    }
    for (; c < columns; ++c) {
      if (occupiedUntil[c] <= r) {
        return false;
      }
    }
  }
  return true;
}

// Use the native attribute tokenizer: a comma (or even "cols=") inside an
// unrelated quoted value is not a boundary. Its value points into the UTF-8
// input, so only convert the offset of an actual cols value to UTF-16.
struct Attributes {
  int m_context = 0;
  int m_colsLine = -1;
  int m_colsStart = -1;
  int m_colsLength = 0;
  bool m_standalone = true;
  bool m_decorated = false;
  bool m_quoted = false;

  void scan(QStringView p_line, int p_start) {
    const auto bytes = p_line.sliced(1, p_line.size() - 2).toUtf8();
    struct Scan {
      Attributes &m_attributes;
      const char *m_data;
      int m_start;
    } scan{*this, bytes.constData(), p_start};
    aq_parse_attr_list(
        bytes.constData(), bytes.size(),
        [](void *p_scan, const char *p_key, size_t p_keySize, const char *p_value, size_t p_size) {
          const auto &input = *static_cast<Scan *>(p_scan);
          auto &attrs = input.m_attributes;
          const QByteArrayView key(p_key, qsizetype(p_keySize));
          if (key == "format" || key == "separator") {
            attrs.m_standalone = false;
          }
          if (key != "cols") {
            return;
          }
          if (attrs.m_colsStart >= 0) {
            attrs.m_standalone = false;
            return;
          }
          attrs.m_colsLine = input.m_start;
          attrs.m_colsStart = input.m_start + 1 +
                              int(QString::fromUtf8(input.m_data, p_value - input.m_data).size());
          attrs.m_colsLength = int(QString::fromUtf8(p_value, qsizetype(p_size)).size());
          attrs.m_quoted = p_value > input.m_data && p_value[-1] == '"';
        },
        &scan);
  }
};

Attributes attributes(const AsciiDocDocument &p_document, const adoc::Block &p_block) {
  const QStringView source(p_document.source());
  Attributes attrs;
  attrs.m_context = p_block.m_start;
  bool gap = false;
  bool decoration = false;
  for (int pos = p_block.m_start; pos > 0;) {
    const int end = pos - 1;
    pos = int(source.first(end).lastIndexOf('\n')) + 1;
    const auto line = source.sliced(pos, end - pos);
    const auto trimmed = line.trimmed();
    if (trimmed.isEmpty()) {
      gap = true;
      continue;
    }
    const bool attribute = line.startsWith('[') && line.endsWith(']');
    const bool title =
        line.size() > 1 && line.startsWith('.') && line.at(1) != '.' && line.at(1) != ' ';
    if (!attribute && !title) {
      if (!gap || trimmed == u"+" || trimmed.startsWith('.') || trimmed.startsWith('[')) {
        attrs.m_standalone = false;
      }
      break;
    }
    // Pending decorations can survive blank lines. They must not be orphaned
    // by Delete Table or silently taken into a structural replacement.
    attrs.m_decorated = true;
    if (gap) {
      attrs.m_standalone = false;
    }
    if (title || line.startsWith(u"[[")) {
      decoration = true;
    } else {
      attrs.m_context = pos;
      attrs.scan(line, pos);
      if (decoration && attrs.m_colsLine == pos) {
        attrs.m_standalone = false;
      }
    }
  }
  if (p_block.m_end < source.size()) {
    auto next = source.sliced(p_block.m_end + 1);
    const auto newline = next.indexOf('\n');
    if (newline >= 0) {
      next = next.first(newline);
    }
    if (!next.trimmed().isEmpty()) {
      attrs.m_standalone = false;
    }
  }
  for (const auto &block : p_document.blocks()) {
    if (block.m_start >= p_block.m_start) {
      break;
    }
    if (block.m_end >= p_block.m_end && block.m_kind != adoc::BlockKind::Section) {
      attrs.m_standalone = false;
      break;
    }
  }
  return attrs;
}

Alignment alignment(QStringView p_spec) {
  if (p_spec.startsWith('<')) {
    return Alignment::Left;
  }
  if (p_spec.startsWith('^')) {
    return Alignment::Center;
  }
  if (p_spec.startsWith('>')) {
    return Alignment::Right;
  }
  return Alignment::None;
}

bool readColumns(QStringView p_value, TableGrid &p_grid) {
  static const QRegularExpression spec(
      QStringLiteral(R"(^(?:([0-9]+)\*)?([<^>]?(?:\.[<^>])?(?:[0-9]+%?|~)?[adehlms]?)$)"));
  int column = 0;
  for (const auto part : p_value.tokenize(QLatin1Char(','))) {
    const auto token = part.trimmed();
    const auto match = spec.matchView(token);
    if (token.isEmpty() || !match.hasMatch()) {
      return false;
    }
    const int repeat = match.hasCaptured(1) ? match.capturedView(1).toInt() : 1;
    if (repeat <= 0 || repeat > p_grid.m_columnTags.size() - column) {
      return false;
    }
    const auto single = match.capturedView(2);
    QString tag = part.toString();
    if (match.hasCaptured(1)) {
      tag.replace(token.data() - part.data(), token.size(),
                  single.isEmpty() ? QStringLiteral("1") : single.toString());
    }
    for (int i = 0; i < repeat; ++i, ++column) {
      p_grid.m_columnTags[column] = tag;
      p_grid.m_alignments[column] = alignment(single);
    }
  }
  return column == p_grid.m_columnTags.size();
}

QString columnSpec(const QString &p_tag, Alignment p_alignment) {
  QString result = p_tag.isEmpty() ? QStringLiteral("1") : p_tag;
  const auto token = QStringView(result).trimmed();
  const auto old = alignment(token);
  if (old != p_alignment) {
    const auto pos = token.data() - result.constData();
    if (old != Alignment::None) {
      result.remove(pos, 1);
    }
    if (p_alignment != Alignment::None) {
      result.insert(pos, p_alignment == Alignment::Left     ? '<'
                         : p_alignment == Alignment::Center ? '^'
                                                            : '>');
    } else if (result.trimmed().isEmpty()) {
      result.insert(pos, '1');
    }
  }
  return result;
}

bool validShape(const TableGrid &p_grid) {
  const auto rows = p_grid.m_cells.size();
  const auto columns = p_grid.m_alignments.size();
  if (rows == 0 || rows > TableGrid::c_maxCells || columns == 0 ||
      columns > TableGrid::c_maxColumns || rows * columns > TableGrid::c_maxCells ||
      p_grid.m_headerRows < 0 || p_grid.m_headerRows > rows || p_grid.m_spans.size() != rows ||
      p_grid.m_tags.size() != rows || p_grid.m_columnTags.size() != columns) {
    return false;
  }
  std::array<int, TableGrid::c_maxColumns> occupiedUntil{};
  for (int r = 0; r < rows; ++r) {
    if (p_grid.m_cells.at(r).size() != columns || p_grid.m_spans.at(r).size() != columns ||
        p_grid.m_tags.at(r).size() != columns) {
      return false;
    }
    for (int c = 0; c < columns; ++c) {
      const auto span = p_grid.m_spans.at(r).at(c);
      if (occupiedUntil[c] > r) {
        if (!span.isNull() || !p_grid.m_cells.at(r).at(c).isEmpty()) {
          return false;
        }
        continue;
      }
      if (span.x() < 1 || span.x() > columns - c || span.y() < 1 || span.y() > rows - r) {
        return false;
      }
      for (int i = c; i < c + span.x(); ++i) {
        if (occupiedUntil[i] > r) {
          return false;
        }
        occupiedUntil[i] = r + span.y();
      }
    }
  }
  return true;
}

// Check the actual secure parser, not just the spelling we intended to emit.
// In particular a suffix before a pipe can become the *next* cell's spec.
bool roundTrips(const QString &p_source, const TableGrid &p_grid) {
  aq::ParseOptions options;
  options.safe_mode = aq::SafeMode::Secure;
  options.sourcemap = true;
  aq::DocumentPtr document;
  try {
    document = aq::Parser::parse_string(p_source.toStdString(), options);
  } catch (const std::exception &) {
    return false;
  }
  if (!document || document->blocks().size() != 1) {
    return false;
  }
  const auto *table = dynamic_cast<const aq::Table *>(document->blocks().front().get());
  if (!table || int(table->head_rows().size()) != p_grid.m_headerRows ||
      !table->foot_rows().empty() ||
      int(table->body_rows().size()) != p_grid.m_cells.size() - p_grid.m_headerRows) {
    return false;
  }
  const auto &specs = table->column_specs();
  if (!specs.empty() && int(specs.size()) != p_grid.m_alignments.size()) {
    return false;
  }
  for (int c = 0; c < p_grid.m_alignments.size(); ++c) {
    Alignment actual = Alignment::None;
    if (!specs.empty()) {
      const auto &align = specs[c].halign;
      actual = align == "left"     ? Alignment::Left
               : align == "center" ? Alignment::Center
               : align == "right"  ? Alignment::Right
                                   : Alignment::None;
    }
    if (actual != p_grid.m_alignments.at(c)) {
      return false;
    }
  }
  for (int r = 0; r < p_grid.m_cells.size(); ++r) {
    const auto &row = r < p_grid.m_headerRows ? table->head_rows()[r]
                                              : table->body_rows()[r - p_grid.m_headerRows];
    auto cell = row.cells().begin();
    for (int c = 0; c < p_grid.m_alignments.size(); ++c) {
      const auto span = p_grid.m_spans.at(r).at(c);
      if (span.isNull()) {
        continue;
      }
      if (cell == row.cells().end() || (*cell)->colspan() != span.x() ||
          (*cell)->rowspan() != span.y() ||
          QUtf8StringView((*cell)->source()) != p_grid.m_cells.at(r).at(c)) {
        return false;
      }
      ++cell;
    }
    if (cell != row.cells().end()) {
      return false;
    }
  }
  return true;
}

bool safeText(const QString &p_text) {
  return p_text == QStringView(p_text).trimmed() && !p_text.startsWith(u"===") &&
         !p_text.contains('|') && !table::hasLineSeparator(p_text);
}
} // namespace

AsciiDocTableSerializer::AsciiDocTableSerializer(const AsciiDocDocumentPtr &p_document,
                                                 const adoc::Block &p_block) {
  if (!p_document || p_block.m_kind != adoc::BlockKind::Table || p_block.m_start < 0 ||
      p_block.m_end > p_document->source().size() || p_block.m_start > p_block.m_bodyStart ||
      p_block.m_bodyStart > p_block.m_bodyEnd || p_block.m_bodyEnd > p_block.m_end ||
      !project(p_block, m_grid)) {
    m_grid = {};
    return;
  }
  const auto attrs = attributes(*p_document, p_block);
  m_standalone = attrs.m_standalone;
  m_decorated = attrs.m_decorated;
  const QStringView source(p_document->source());
  m_start = p_block.m_start;
  bool schema = attrs.m_standalone;
  if (attrs.m_colsStart >= 0) {
    const auto value = source.sliced(attrs.m_colsStart, attrs.m_colsLength);
    if (!readColumns(value, m_grid)) {
      schema = false;
    }
    if (schema) {
      m_start = attrs.m_colsLine;
      m_colsStart = attrs.m_colsStart - m_start;
      m_colsLength = attrs.m_colsLength;
      m_quotedColumns = attrs.m_quoted;
    }
  }
  m_context = source.sliced(attrs.m_context, m_start - attrs.m_context).toString();
  m_source = source.sliced(m_start, p_block.m_end - m_start).toString();
  m_bodyStart = p_block.m_bodyStart - m_start;
  m_bodyEnd = p_block.m_bodyEnd - m_start;
  const auto table = source.sliced(p_block.m_start, p_block.m_end - p_block.m_start);
  if (!table.startsWith(u"|===\n") || !table.endsWith(u"\n|===")) {
    return;
  }
  m_grid.m_structural = schema;
  m_grid.m_editable = mapFields();
  m_grid.m_structural &= m_grid.m_editable;
  m_grid.m_alignment = schema && m_grid.m_editable;
  m_grid.m_deletable = m_grid.m_structural && !attrs.m_decorated;
}

bool AsciiDocTableSerializer::matches(const AsciiDocDocument &p_document,
                                      const adoc::Block &p_block) const {
  // Offsets in the field map are relative. A shift alone needs no new map,
  // but a changed cols declaration or enclosing list can alter write authority.
  const int start = p_block.m_end - int(m_source.size());
  if (start < 0 || p_block.m_bodyStart - start != m_bodyStart ||
      p_block.m_bodyEnd - start != m_bodyEnd || p_block.m_headerRows != m_grid.m_headerRows) {
    return false;
  }
  const auto attrs = attributes(p_document, p_block);
  const auto source = QStringView(p_document.source());
  return attrs.m_standalone == m_standalone && attrs.m_decorated == m_decorated &&
         start - attrs.m_context == m_context.size() &&
         source.sliced(attrs.m_context, m_context.size()) == m_context &&
         source.sliced(start, m_source.size()) == m_source;
}

bool AsciiDocTableSerializer::mapFields() {
  // Consume the parser's fields in order (never search by value). This also
  // distinguishes escaped pipes in cell text from actual cell boundaries.
  static const QRegularExpression spec(
      QStringLiteral(R"(^(?:(?:[0-9]+(?:\.[0-9]+)?|\.[0-9]+)\+)?[<^>]?(?:\.[<^>])?[adehlms]?$)"));
  const auto source = QStringView(m_source).first(m_bodyEnd);
  int pos = m_bodyStart;
  for (int r = 0; r < m_grid.m_cells.size(); ++r) {
    bool first = true;
    for (int c = 0; c < m_grid.m_alignments.size(); ++c) {
      const auto span = m_grid.m_spans.at(r).at(c);
      if (span.isNull()) {
        continue;
      }
      const int previous = pos;
      while (pos < m_bodyEnd && source.at(pos).isSpace()) {
        ++pos;
      }
      const auto gap = source.sliced(previous, pos - previous);
      if (first && r > 0 && r == m_grid.m_headerRows && gap == u"\n\n") {
        m_headerSeparator = true;
      } else if (first && r > 0 ? gap != u"\n" : !gap.isEmpty()) {
        // Wrapped rows and extra blank lines are safe to patch, not reshape.
        m_grid.m_structural = false;
      }
      first = false;
      const int pipe = int(source.indexOf('|', pos));
      if (pipe < 0 || (pos != pipe && !spec.matchView(source.sliced(pos, pipe - pos)).hasMatch())) {
        return false;
      }
      const int startSpec = pos;
      pos = pipe + 1;
      auto skipPadding = [&]() {
        while (pos < m_bodyEnd && (source.at(pos) == ' ' || source.at(pos) == '\t')) {
          ++pos;
        }
      };
      skipPadding();
      const int start = pos;
      const auto &text = m_grid.m_cells.at(r).at(c);
      if (!source.sliced(pos).startsWith(text) || table::hasLineSeparator(text)) {
        return false;
      }
      pos += int(text.size());
      const int end = pos;
      skipPadding();
      m_grid.m_tags[r][c] = QString::number(m_fields.size());
      m_fields.append({startSpec, pipe, start, end, pos, span});
      if (r < m_grid.m_headerRows && r + span.y() > m_grid.m_headerRows) {
        m_grid.m_structural = false;
      }
    }
  }
  if (pos != m_bodyEnd) {
    m_grid.m_structural = false;
  }
  return source.sliced(pos).trimmed().isEmpty();
}

QString AsciiDocTableSerializer::editedSource(const TableGrid &p_grid) const {
  if (p_grid.m_cells == m_grid.m_cells) {
    return m_source;
  }
  const QStringView source(m_source);
  QString result;
  result.reserve(m_source.size());
  int pos = 0;
  int index = 0;
  for (int r = 0; r < p_grid.m_cells.size(); ++r) {
    for (int c = 0; c < p_grid.m_alignments.size(); ++c) {
      if (p_grid.m_spans.at(r).at(c).isNull()) {
        continue;
      }
      const auto &field = m_fields.at(index++);
      const auto &text = p_grid.m_cells.at(r).at(c);
      if (text == m_grid.m_cells.at(r).at(c)) {
        continue;
      }
      if (!safeText(text)) {
        return {};
      }
      result += source.sliced(pos, field.m_start - pos);
      result += text;
      pos = field.m_end;
    }
  }
  result += source.sliced(pos);
  return result;
}

QString AsciiDocTableSerializer::reshapedSource(const TableGrid &p_grid) const {
  const QStringView source(m_source);
  QString result;
  result.reserve(m_source.size());
  result += source.first(m_bodyStart);
  for (int r = 0; r < p_grid.m_cells.size(); ++r) {
    bool first = true;
    for (int c = 0; c < p_grid.m_alignments.size(); ++c) {
      const auto span = p_grid.m_spans.at(r).at(c);
      if (span.isNull()) {
        continue;
      }
      if (first && r > 0) {
        result += '\n';
        if (m_headerSeparator && r == m_grid.m_headerRows) {
          result += '\n';
        }
      }
      const auto &tag = p_grid.m_tags.at(r).at(c);
      const Field *field = nullptr;
      if (!tag.isEmpty()) {
        bool ok = false;
        const int index = tag.toInt(&ok);
        if (!ok || index < 0 || index >= m_fields.size()) {
          return {};
        }
        field = &m_fields.at(index);
      }
      const auto &text = p_grid.m_cells.at(r).at(c);
      if ((!field || text != source.sliced(field->m_start, field->m_end - field->m_start)) &&
          !safeText(text)) {
        return {};
      }
      auto spec =
          field ? source.sliced(field->m_spec, field->m_pipe - field->m_spec) : QStringView();
      const bool resize = !field || span != field->m_span;
      if (resize) {
        spec = spec.sliced(spec.indexOf('+') + 1); // retain alignment and style
      }
      const bool addSpan = resize && span != QPoint(1, 1);
      if (!first && !result.back().isSpace()) {
        result += ' ';
      }
      first = false;
      if (addSpan) {
        if (span.x() > 1) {
          result += QString::number(span.x());
        }
        if (span.y() > 1) {
          result += '.';
          result += QString::number(span.y());
        }
        result += '+';
      }
      result += spec;
      if (field) {
        result += source.sliced(field->m_pipe, field->m_start - field->m_pipe);
        result += text;
        result += source.sliced(field->m_end, field->m_limit - field->m_end);
      } else {
        result += u"| ";
        result += text;
      }
    }
  }
  result += source.sliced(m_bodyEnd);
  return result;
}

void AsciiDocTableSerializer::writeColumns(QString &p_source, const TableGrid &p_grid) const {
  const bool hasColumnTag = std::any_of(p_grid.m_columnTags.cbegin(), p_grid.m_columnTags.cend(),
                                        [](const QString &p_tag) { return !p_tag.isEmpty(); });
  if (m_colsStart < 0 && !hasColumnTag && !p_grid.m_alignments.contains(Alignment::Left) &&
      !p_grid.m_alignments.contains(Alignment::Center) &&
      !p_grid.m_alignments.contains(Alignment::Right)) {
    return;
  }
  QString value;
  for (int c = 0; c < p_grid.m_alignments.size(); ++c) {
    if (c > 0) {
      value += ',';
    }
    value += columnSpec(p_grid.m_columnTags.at(c), p_grid.m_alignments.at(c));
  }
  if (m_colsStart < 0) {
    p_source.prepend(QStringLiteral("[cols=\"") + value + QStringLiteral("\"]\n"));
  } else {
    if (!m_quotedColumns && value.contains(',')) {
      value.prepend('"').append('"');
    }
    p_source.replace(m_colsStart, m_colsLength, value);
  }
}

QString AsciiDocTableSerializer::serialize(const TableGrid &p_grid) const {
  if (!validShape(p_grid) || p_grid.m_headerRows != m_grid.m_headerRows) {
    return {};
  }
  const bool reshape = p_grid.m_spans != m_grid.m_spans || p_grid.m_tags != m_grid.m_tags ||
                       p_grid.m_columnTags != m_grid.m_columnTags;
  const bool columns =
      p_grid.m_alignments != m_grid.m_alignments || p_grid.m_columnTags != m_grid.m_columnTags;
  if (!reshape && !columns && p_grid.m_cells == m_grid.m_cells) {
    return m_source;
  }
  if (!m_grid.m_editable || (reshape && !m_grid.m_structural) || (columns && !m_grid.m_alignment)) {
    return {};
  }
  QString result = reshape ? reshapedSource(p_grid) : editedSource(p_grid);
  if (result.isEmpty()) {
    return {};
  }
  if (columns) {
    writeColumns(result, p_grid);
  }
  if (!roundTrips(m_context.isEmpty() ? result : m_context + result, p_grid)) {
    return {};
  }
  return result;
}

QString AsciiDocTableSerializer::copySource(const TableGrid &p_grid) const {
  auto result = serialize(p_grid);
  if (result.isEmpty() || m_context.isEmpty()) {
    return result;
  }
  // Standalone copies need the header/column options even when their lines
  // are outside the editable range. Do not duplicate a title or block anchor.
  QString attributes;
  for (const auto line : QStringView(m_context).tokenize(QLatin1Char('\n'))) {
    if (line.startsWith('[') && !line.startsWith(u"[[")) {
      attributes += line;
      attributes += '\n';
    }
  }
  return attributes + result;
}

QString AsciiDocTableSerializer::copyHtml(const TableGrid &p_grid) const {
  if (!validShape(p_grid)) {
    return {};
  }
  QString html = QStringLiteral("<table>"); // html-table-allow: clipboard generator
  for (int r = 0; r < p_grid.m_cells.size(); ++r) {
    html += u"<tr>";
    const bool heading = r < p_grid.m_headerRows;
    for (int c = 0; c < p_grid.m_alignments.size(); ++c) {
      const auto span = p_grid.m_spans.at(r).at(c);
      if (span.isNull()) {
        continue;
      }
      html += heading ? u"<th" : u"<td";
      if (span.x() > 1) {
        html += QStringLiteral(" colspan=\"%1\"").arg(span.x());
      }
      if (span.y() > 1) {
        html += QStringLiteral(" rowspan=\"%1\"").arg(span.y());
      }
      html += '>';
      html += p_grid.m_cells.at(r).at(c).toHtmlEscaped();
      html += heading ? u"</th>" : u"</td>";
    }
    html += u"</tr>";
  }
  html += QStringLiteral("</table>"); // html-table-allow: clipboard generator
  return html;
}
} // namespace vte

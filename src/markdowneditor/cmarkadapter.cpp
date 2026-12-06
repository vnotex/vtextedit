#include "cmarkadapter.h"

#include "markdownsyntaxstyles.h"

#include <node.h>

#include <algorithm>
#include <cstring>

#ifdef VTE_DEBUG_HIGHLIGHT
#include <QDebug>
#endif

// ---------------------------------------------------------------------------
// LineOffsetTable
// ---------------------------------------------------------------------------

// Return the number of bytes in a UTF-8 lead byte's sequence.
static int utf8SeqLen(unsigned char p_byte) {
  if (p_byte < 0x80)
    return 1;
  if ((p_byte & 0xE0) == 0xC0)
    return 2;
  if ((p_byte & 0xF0) == 0xE0)
    return 3;
  if ((p_byte & 0xF8) == 0xF0)
    return 4;
  return 1; // Fallback for continuation/invalid bytes.
}

LineOffsetTable::LineOffsetTable(const QByteArray &p_utf8Text) {
  const unsigned char *data = reinterpret_cast<const unsigned char *>(p_utf8Text.constData());
  const int len = p_utf8Text.size();
  m_data = data;
  m_dataLen = len;

  // First pass: find line starts (byte offsets).
  m_lineByteOffsets.append(0); // Line 0 starts at byte 0.
  for (int i = 0; i < len; ++i) {
    if (data[i] == '\n' && i + 1 <= len) {
      m_lineByteOffsets.append(i + 1);
    }
  }

  const int lineCount = m_lineByteOffsets.size();
  m_lineQCharOffsets.resize(lineCount);
  m_byteToQChar.resize(lineCount);

  int cumulativeQChars = 0;

  for (int lineIdx = 0; lineIdx < lineCount; ++lineIdx) {
    int lineStart = m_lineByteOffsets[lineIdx];
    int lineEnd = (lineIdx + 1 < lineCount) ? m_lineByteOffsets[lineIdx + 1] : len;

    m_lineQCharOffsets[lineIdx] = cumulativeQChars;

    int lineLen = lineEnd - lineStart;
    // Build byte→QChar mapping for this line.
    // Index = byte offset within line, value = cumulative QChar count at that byte.
    QVector<int> byteMap(lineLen + 1, 0);

    int qcharCount = 0;
    int pos = 0;
    while (pos < lineLen) {
      int seqLen = utf8SeqLen(data[lineStart + pos]);
      // Clamp to line boundary.
      if (pos + seqLen > lineLen) {
        seqLen = lineLen - pos;
      }
      int qchars = (seqLen == 4) ? 2 : 1; // 4-byte UTF-8 = surrogate pair = 2 QChars.
      for (int j = 1; j < seqLen; ++j) {
        if (pos + j <= lineLen) {
          byteMap[pos + j] = qcharCount;
        }
      }
      qcharCount += qchars;
      pos += seqLen;
      if (pos <= lineLen) {
        byteMap[pos] = qcharCount;
      }
    }

    m_byteToQChar[lineIdx] = byteMap;
    cumulativeQChars += qcharCount;
  }
}

int LineOffsetTable::toDocPosition(int p_line, int p_col) const {
  // cmark uses 1-indexed lines and columns.
  int lineIdx = p_line - 1;
  int byteCol = p_col - 1; // Convert to 0-indexed byte offset within line.

  if (lineIdx < 0 || lineIdx >= m_lineQCharOffsets.size()) {
    return 0;
  }

  int lineStartQChar = m_lineQCharOffsets[lineIdx];

  if (byteCol <= 0) {
    return lineStartQChar;
  }

  const QVector<int> &byteMap = m_byteToQChar[lineIdx];
  if (byteCol >= byteMap.size()) {
    // Past end of line — return end of line.
    return lineStartQChar + (byteMap.isEmpty() ? 0 : byteMap.last());
  }

  int result = lineStartQChar + byteMap[byteCol];
#ifdef VTE_DEBUG_HIGHLIGHT
  qDebug() << "toDocPosition: line=" << p_line << "col=" << p_col << "result=" << result;
#endif
  return result;
}

int LineOffsetTable::qcharWidthAtEndColumn(int p_line, int p_col) const {
  // cmark end_column is 1-indexed and points at the LAST byte of the last
  // character. m_byteToQChar maps a byte offset to the cumulative QChar count at
  // the START of the character containing that byte, and the entry one past the
  // character's last byte holds the next character's start. The difference is the
  // character's QChar width (2 for a surrogate pair, 1 otherwise).
  int lineIdx = p_line - 1;
  if (lineIdx < 0 || lineIdx >= m_byteToQChar.size()) {
    return 1;
  }

  const QVector<int> &byteMap = m_byteToQChar[lineIdx];
  int byteCol = p_col - 1; // 0-indexed last byte of the character.
  // Need both this byte and the following boundary to be within the line.
  if (byteCol < 0 || byteCol + 1 >= byteMap.size()) {
    return 1; // Past line content (e.g. end_column == lineLen + 1): keep +1.
  }

  int width = byteMap[byteCol + 1] - byteMap[byteCol];
  return width > 0 ? width : 1;
}

int LineOffsetTable::lineStartQCharOffset(int p_lineIdx) const {
  if (p_lineIdx < 0 || p_lineIdx >= m_lineQCharOffsets.size()) {
    return 0;
  }
  return m_lineQCharOffsets[p_lineIdx];
}

int LineOffsetTable::lineCount() const { return m_lineQCharOffsets.size(); }

bool LineOffsetTable::lineByteRange(int p_lineIdx, int &p_start, int &p_length) const {
  if (!m_data || p_lineIdx < 0 || p_lineIdx >= m_lineByteOffsets.size()) {
    return false;
  }

  const int lineStart = m_lineByteOffsets[p_lineIdx];
  int lineEnd =
      (p_lineIdx + 1 < m_lineByteOffsets.size()) ? m_lineByteOffsets[p_lineIdx + 1] : m_dataLen;
  // Drop the line terminator.
  while (lineEnd > lineStart && (m_data[lineEnd - 1] == '\n' || m_data[lineEnd - 1] == '\r')) {
    --lineEnd;
  }

  p_start = lineStart;
  p_length = lineEnd - lineStart;
  return true;
}

int LineOffsetTable::lineEndQCharOffset(int p_lineIdx) const {
  int byteStart = 0;
  int byteLength = 0;
  if (!lineByteRange(p_lineIdx, byteStart, byteLength)) {
    return 0;
  }

  const QVector<int> &byteMap = m_byteToQChar[p_lineIdx];
  if (byteMap.isEmpty()) {
    return m_lineQCharOffsets[p_lineIdx];
  }

  const int idx = qMin(byteLength, byteMap.size() - 1);
  return m_lineQCharOffsets[p_lineIdx] + byteMap[idx];
}

int LineOffsetTable::lineLeadingSpaces(int p_lineIdx) const {
  if (!m_data || p_lineIdx < 0 || p_lineIdx >= m_lineByteOffsets.size()) {
    return 0;
  }
  int lineStart = m_lineByteOffsets[p_lineIdx];
  int lineEnd =
      (p_lineIdx + 1 < m_lineByteOffsets.size()) ? m_lineByteOffsets[p_lineIdx + 1] : m_dataLen;
  int count = 0;
  for (int i = lineStart; i < lineEnd; ++i) {
    if (m_data[i] == 0x20) {
      ++count;
    } else {
      break;
    }
  }
  return count;
}

int LineOffsetTable::lineStrippedPrefixWidth(int p_lineIdx, int p_blockOffset,
                                             int *p_markerWidth) const {
  if (p_markerWidth) {
    *p_markerWidth = 0;
  }
  if (!m_data || p_lineIdx < 0 || p_lineIdx >= m_lineByteOffsets.size()) {
    return 0;
  }
  int lineStart = m_lineByteOffsets[p_lineIdx];
  int lineEnd =
      (p_lineIdx + 1 < m_lineByteOffsets.size()) ? m_lineByteOffsets[p_lineIdx + 1] : m_dataLen;
  int i = lineStart;
  // Leading indentation: list-continuation padding and/or block-quote indent.
  // These are always stripped or skipped by cmark before the first content
  // column. A tab counts as the single BYTE it is: these widths are compared
  // against, and added to, cmark's byte columns, not against display columns.
  while (i < lineEnd && (m_data[i] == 0x20 || m_data[i] == '\t')) {
    ++i;
  }
  // Block-quote '>' markers, but only while a marker BEGINS no further than
  // block_offset columns into the line. A '>' that begins beyond block_offset is
  // content (e.g. an over-indented ">" inside a list item, which cmark keeps as
  // literal text), not a stripped marker. A '>' beginning exactly at block_offset
  // is always a real marker (relative indent 0), so the bound is inclusive. Each
  // counted '>' also absorbs the spaces cmark skips after it -- spaces only: a
  // TAB after a marker is expanded to a tab stop and may be consumed only in
  // part (blocks.c partially_consumed_tab), which no byte count can describe, so
  // it is left to the caller's `- blockOffset` term as before.
  while (i < lineEnd && m_data[i] == '>' && (i - lineStart) <= p_blockOffset) {
    ++i;
    while (i < lineEnd && m_data[i] == 0x20) {
      ++i;
    }
    if (p_markerWidth) {
      // Everything up to here is prefix cmark MATCHED and removed, whatever the
      // line does about the containers nested inside this block quote.
      *p_markerWidth = i - lineStart;
    }
  }
  return i - lineStart;
}

// ---------------------------------------------------------------------------
// mapCmarkNodeToStyle
// ---------------------------------------------------------------------------

int mapCmarkNodeToStyle(cmark_node_type p_type, cmark_node *p_node) {
  switch (p_type) {
  case CMARK_NODE_HEADING: {
    int level = cmark_node_get_heading_level(p_node);
    if (level >= 1 && level <= 6) {
      return STYLE_H1 + (level - 1); // H1=12 .. H6=17
    }
    return -1;
  }
  case CMARK_NODE_EMPH:
    return STYLE_EMPH;
  case CMARK_NODE_STRONG:
    return STYLE_STRONG;
  case CMARK_NODE_CODE:
    return STYLE_CODE;
  case CMARK_NODE_CODE_BLOCK:
    // Use internal fenced flag to distinguish fenced vs indented.
    if (p_node->as.code.fenced) {
      return STYLE_FENCEDCODEBLOCK;
    }
    return STYLE_VERBATIM;
  case CMARK_NODE_LINK: {
    const char *url = cmark_node_get_url(p_node);
    if (url) {
      if (strncmp(url, "mailto:", 7) == 0) {
        return STYLE_AUTO_LINK_EMAIL;
      }
    }
    return STYLE_LINK;
  }
  case CMARK_NODE_IMAGE:
    return STYLE_IMAGE;
  case CMARK_NODE_HTML_INLINE:
    return STYLE_HTML;
  case CMARK_NODE_HTML_BLOCK:
    return STYLE_HTMLBLOCK;
  case CMARK_NODE_BLOCK_QUOTE:
    return STYLE_BLOCKQUOTE;
  case CMARK_NODE_THEMATIC_BREAK:
    return STYLE_HRULE;
  case CMARK_NODE_STRIKETHROUGH:
    return STYLE_STRIKE;
  case CMARK_NODE_MARK:
    return STYLE_MARK;
  case CMARK_NODE_FORMULA_INLINE:
    return STYLE_INLINEEQUATION;
  case CMARK_NODE_FORMULA_BLOCK:
    return STYLE_DISPLAYFORMULA;
  case CMARK_NODE_FRONTMATTER:
    return STYLE_FRONTMATTER;
  case CMARK_NODE_TABLE:
    return STYLE_TABLE;
  case CMARK_NODE_TABLE_ROW:
    // Header row → TABLEHEADER; delimiter/data rows → skip.
    if (p_node->as.table_row.type == CMARK_TABLE_ROW_TYPE_HEADER) {
      return STYLE_TABLEHEADER;
    }
    return -1;
  case CMARK_NODE_TABLE_CELL:
    return -1;
  case CMARK_NODE_FOOTNOTE_DEFINITION:
  case CMARK_NODE_FOOTNOTE_REFERENCE:
  case CMARK_NODE_INLINE_FOOTNOTE:
    return STYLE_NOTE;
  case CMARK_NODE_LIST:
    return -1; // Handled specially in walker (synthetic bullet/enumerator).
  case CMARK_NODE_ITEM:
    return -1;
  default:
    return -1;
  }
}

// ---------------------------------------------------------------------------
// Source-position mapping
// ---------------------------------------------------------------------------

static cmark_node *findAncestorParagraph(cmark_node *p_node) {
  cmark_node *cur = cmark_node_parent(p_node);
  while (cur) {
    cmark_node_type t = cmark_node_get_type(cur);
    if (t == CMARK_NODE_PARAGRAPH || t == CMARK_NODE_HEADING) {
      return cur;
    }
    cur = cmark_node_parent(cur);
  }
  return nullptr;
}

// Return whether cmark's `CMARK_NODE_LINK` / `CMARK_NODE_IMAGE` coordinates are
// already exact original-source columns from `cmark_node_source_position()`
// rather than legacy `block_offset`-based inline columns.
//
// Linkified bare URLs copy both their node span and their URL span directly
// from the underlying `CMARK_NODE_TEXT` node (`inlines.c:linkify_run`), so all
// four coordinates are identical and still use legacy `block_offset` accounting.
// Explicit links, images, and angle autolinks populate start/end/url positions
// via `cmark_node_source_position()` / `subj_line_column_at()`, where the URL
// span is strictly narrower than the node span (or absent for reference/empty
// destinations).
static bool hasExactSourceMappedCoords(cmark_node *p_node) {
  const cmark_node_type type = cmark_node_get_type(p_node);
  if (type == CMARK_NODE_IMAGE) {
    return true;
  }
  if (type != CMARK_NODE_LINK) {
    return false;
  }
  const int urlStartLine = cmark_node_get_url_start_line(p_node);
  if (urlStartLine == 0) {
    return true;
  }
  const bool linkified =
      urlStartLine == cmark_node_get_start_line(p_node) &&
      cmark_node_get_url_start_column(p_node) == cmark_node_get_start_column(p_node) &&
      cmark_node_get_url_end_line(p_node) == cmark_node_get_end_line(p_node) &&
      cmark_node_get_url_end_column(p_node) == cmark_node_get_end_column(p_node);
  return !linkified;
}

// Shared body of cmarkNodeSpan()/cmarkNodeUrlSpan(): both take cmark's 1-indexed
// line / byte-column pairs (the end column being INCLUSIVE of the last byte) and
// apply continuation-line correction for endpoints whose columns still use
// cmark's legacy `block_offset` accounting.
static bool cmarkSpanFromCoords(cmark_node *p_node, const LineOffsetTable &p_offsets, int p_sl,
                                int p_sc, int p_el, int p_ec, bool p_adjustStart, bool p_adjustEnd,
                                int &p_startQChar, int &p_endQChar) {
  if (p_sl == 0 && p_sc == 0 && p_el == 0 && p_ec == 0) {
    return false;
  }

  int sl = p_sl;
  int sc = p_sc;
  int el = p_el;
  int ec = p_ec;

  // Correct for cmark's block_offset accounting on continuation lines.
  // cmark adds the paragraph's first-line prefix width (block_offset =
  // start_column - 1) to ALL inline columns, but on any later line only the
  // container prefix actually present on THAT line was stripped/skipped from
  // the content. The true column is therefore
  //   cmark_col - blockOffset + strippedPrefixWidth(line).
  // strippedPrefixWidth counts the leading run of spaces and block-quote '>'
  // markers (markers only while they begin within blockOffset columns). For a
  // pure-space line it equals the leading-space count, so list lazy / aligned /
  // over-indented continuations behave exactly as before; block-quote '>'
  // markers (invisible to a space-only count) are what was missing, which
  // shifted inline highlights inside block quotes.
  //
  // This runs for blockOffset == 0 too. A top-level paragraph strips no
  // container prefix, but the block parser still skips a continuation line's
  // leading whitespace before inline parsing, so an INDENTED continuation line
  // reports columns short by exactly that indent -- e.g. a code span closing on
  // "  src=...>" was reported two columns early. For an unindented continuation
  // strippedPrefixWidth() is 0 and nothing changes.
  cmark_node *para = (p_adjustStart || p_adjustEnd) ? findAncestorParagraph(p_node) : nullptr;
  if (para) {
    int blockOffset = cmark_node_get_start_column(para) - 1;
    int paraStartLine = cmark_node_get_start_line(para);
    // Width of the prefix cmark actually removed from the given continuation
    // line. A LAZY continuation -- one that does not carry the whole container
    // prefix -- is appended raw from the point the match failed, so only the
    // part that DID match may be credited: the block-quote markers, never a
    // partial run of list-item padding. Crediting that partial indentation
    // pushed the span one column per space too far right. A line carrying the
    // full prefix has it (plus any extra indentation) removed, so the whole
    // counted width applies.
    auto strippedWidth = [&p_offsets, blockOffset](int p_line) {
      int markerWidth = 0;
      const int width = p_offsets.lineStrippedPrefixWidth(p_line - 1, blockOffset, &markerWidth);
      return width < blockOffset ? markerWidth : width;
    };
    int stripSc = -1;
    if (p_adjustStart && sl > paraStartLine) {
      stripSc = strippedWidth(sl);
      sc += stripSc - blockOffset;
#ifdef VTE_DEBUG_HIGHLIGHT
      qDebug() << "  CONT FIX sc: line=" << sl << "blockOffset=" << blockOffset
               << "strip=" << stripSc << "corrected sc=" << sc;
#endif
    }
    if (p_adjustEnd && el > paraStartLine) {
      // Most inline spans are single-line (el == sl); reuse the start-line
      // prefix width instead of rescanning the identical line for the end.
      int strip = (el == sl && stripSc >= 0) ? stripSc : strippedWidth(el);
      ec += strip - blockOffset;
#ifdef VTE_DEBUG_HIGHLIGHT
      qDebug() << "  CONT FIX ec: line=" << el << "blockOffset=" << blockOffset << "strip=" << strip
               << "corrected ec=" << ec;
#endif
    }
    // Guard against negative/invalid columns. The end column may only be
    // clamped to the start column when both ends are on the SAME line: on a
    // later line the two columns are unrelated, and a multiline span whose end
    // column is legitimately smaller than its start column (the common case --
    // the construct closes near the start of a continuation line) would
    // otherwise be stretched to the start column of its FIRST line, spilling
    // the highlight far past the closing marker.
    sc = qMax(1, sc);
    ec = qMax(el == sl ? sc : 1, ec);
  }

  p_startQChar = p_offsets.toDocPosition(sl, sc);
  // cmark's end_column is the (1-indexed, byte-based) column of the LAST BYTE of
  // the last character (inclusive). Convert to an exclusive QChar end by adding
  // that character's QChar width. A blind "+ 1" under-counts by 1 for 4-byte
  // UTF-8 chars (e.g. emoji), landing in the MIDDLE of a surrogate pair and
  // splitting it into two lone surrogates that render as tofu. For BMP chars
  // (incl. CJK) and past-content end columns the width is 1, so behavior there
  // is unchanged.
  p_endQChar = p_offsets.toDocPosition(el, ec) + p_offsets.qcharWidthAtEndColumn(el, ec);
  return true;
}

bool cmarkNodeSpan(cmark_node *p_node, const LineOffsetTable &p_offsets, int &p_startQChar,
                   int &p_endQChar) {
  const bool exactCoords = hasExactSourceMappedCoords(p_node);
  // Viewer inline formulas keep legacy start coordinates from make_literal()
  // while overwriting end coordinates via subj_line_column_at() (source-mapped).
  const bool exactViewerFormulaEnd =
      cmark_node_get_type(p_node) == CMARK_NODE_FORMULA_INLINE && p_node->as.formula.viewer;
  const bool adjustStart = !exactCoords;
  const bool adjustEnd = !exactCoords && !exactViewerFormulaEnd;
  return cmarkSpanFromCoords(p_node, p_offsets, cmark_node_get_start_line(p_node),
                             cmark_node_get_start_column(p_node), cmark_node_get_end_line(p_node),
                             cmark_node_get_end_column(p_node), adjustStart, adjustEnd,
                             p_startQChar, p_endQChar);
}

bool cmarkNodeUrlSpan(cmark_node *p_node, const LineOffsetTable &p_offsets, int &p_startQChar,
                      int &p_endQChar) {
  int sl = cmark_node_get_url_start_line(p_node);
  if (sl == 0) {
    // Reference-style, or an empty destination: no source bytes to point at.
    return false;
  }

  const bool adjust = !hasExactSourceMappedCoords(p_node);
  return cmarkSpanFromCoords(p_node, p_offsets, sl, cmark_node_get_url_start_column(p_node),
                             cmark_node_get_url_end_line(p_node),
                             cmark_node_get_url_end_column(p_node), adjust, adjust, p_startQChar,
                             p_endQChar);
}

bool cmarkNodeSyntaxExtent(cmark_node *p_node, const LineOffsetTable &p_offsets, int &p_startQChar,
                           int &p_endQChar) {
  int sl = 0, sc = 0, el = 0, ec = 0;
  int rawStart = 0, startLength = 0, rawEnd = 0, endLength = 0;
  if (!cmark_node_get_syntax_extent(p_node, &sl, &sc, &el, &ec) ||
      !p_offsets.lineByteRange(sl - 1, rawStart, startLength) ||
      !p_offsets.lineByteRange(el - 1, rawEnd, endLength) || sc <= 0 || ec <= 0 ||
      sc - 1 >= startLength || ec - 1 > endLength) {
    return false;
  }
  p_startQChar = p_offsets.toDocPosition(sl, sc);
  p_endQChar = p_offsets.toDocPosition(el, ec);
  return p_endQChar > p_startQChar;
}

bool cmarkNodeSyntaxSpan(cmark_node *p_node, int p_index, const QByteArray &p_source,
                         const LineOffsetTable &p_offsets, int &p_startQChar, int &p_endQChar) {
  int line = 0, column = 0, length = 0, rawStart = 0, rawLength = 0;
  const char *bytes = cmark_node_get_syntax_span(p_node, p_index, &line, &column, &length);
  if (!bytes || length <= 0 || column <= 0 ||
      !p_offsets.lineByteRange(line - 1, rawStart, rawLength) || column - 1 > rawLength ||
      length > rawLength - (column - 1) ||
      std::memcmp(p_source.constData() + rawStart + column - 1, bytes, length) != 0) {
    return false;
  }
  p_startQChar = p_offsets.toDocPosition(line, column);
  p_endQChar = p_offsets.toDocPosition(line, column + length);
  return p_endQChar > p_startQChar;
}

bool resolveHtmlNodeSpan(const QString &p_content, cmark_node *p_node,
                         const LineOffsetTable &p_offsets, int &p_startQChar, int &p_endQChar) {
  const cmark_node_type type = cmark_node_get_type(p_node);
  if (type != CMARK_NODE_HTML_INLINE && type != CMARK_NODE_HTML_BLOCK) {
    return false;
  }

  const int startLine = cmark_node_get_start_line(p_node);
  const int endLine = cmark_node_get_end_line(p_node);
  if (startLine <= 0) {
    return false;
  }

  if (type == CMARK_NODE_HTML_BLOCK) {
    // Line offsets only: no column is trusted.
    //
    // end_line is not trusted either -- cmark reports an HTML block's end_line
    // as the last line it CONSUMED before the end condition matched, so a
    // `<script>…</script>` block reports the line before `</script>`. Slicing
    // to that would cut the closing tag off and leave the raw-text state stuck
    // open for the rest of the document. The literal is not a contiguous copy
    // of the source (each line's container prefix is stripped independently and
    // a synthetic final newline may be appended) so it can never be compared
    // for equality -- but its LINE COUNT is exactly the block's, which is all
    // that is needed here.
    const char *literal = cmark_node_get_literal(p_node);
    int literalLines = 0;
    if (literal) {
      for (const char *p = literal; *p; ++p) {
        if (*p == '\n') {
          ++literalLines;
        }
      }
      if (literal[0] != '\0' && literal[strlen(literal) - 1] != '\n') {
        ++literalLines;
      }
    }

    const int lineCount = p_offsets.lineCount();
    const int startIdx = startLine - 1;
    int endIdx = (endLine > 0 ? endLine : startLine) - 1;
    if (literalLines > 0) {
      endIdx = qMax(endIdx, startIdx + literalLines - 1);
    }
    if (startIdx >= lineCount) {
      return false;
    }
    if (endIdx >= lineCount) {
      endIdx = lineCount - 1;
    }
    if (endIdx < startIdx) {
      endIdx = startIdx;
    }

    p_startQChar = p_offsets.lineStartQCharOffset(startIdx);
    p_endQChar = p_offsets.lineEndQCharOffset(endIdx);
    return p_endQChar >= p_startQChar;
  }

  const char *literalData = cmark_node_get_literal(p_node);
  if (!literalData) {
    return false;
  }
  const QString literal = QString::fromUtf8(literalData);
  if (literal.isEmpty()) {
    return false;
  }

  int start = -1;
  int end = -1;
  if (cmarkNodeSpan(p_node, p_offsets, start, end) && start >= 0 && end > start &&
      end <= p_content.size() && p_content.mid(start, end - start) == literal) {
    p_startQChar = start;
    p_endQChar = end;
    return true;
  }

  // The column was shifted (a lazy continuation line, whose container prefix
  // the single per-paragraph block_offset cannot describe). The LINE is
  // reliable, so accept a UNIQUE occurrence of the literal on it.
  const int lineIdx = startLine - 1;
  if (lineIdx >= p_offsets.lineCount()) {
    return false;
  }
  const int lineStart = p_offsets.lineStartQCharOffset(lineIdx);
  const int lineEnd = p_offsets.lineEndQCharOffset(lineIdx);
  if (lineEnd <= lineStart) {
    return false;
  }

  const QString line = p_content.mid(lineStart, lineEnd - lineStart);
  const int first = line.indexOf(literal);
  if (first < 0 || line.indexOf(literal, first + 1) >= 0) {
    // Absent, or ambiguous: skipping is the only safe answer.
    return false;
  }

  p_startQChar = lineStart + first;
  p_endQChar = p_startQChar + literal.size();
  return true;
}

// Accumulate the rendered text of a heading's inline subtree.
//
// @p_title is what the reader sees (approximates the browser's textContent of
// the rendered <h1..h6>); @p_anchorText preserves the viewer's concatenated
// text, inline-code and formula content, excluding images, raw tags and footnotes.
// Editor and reader share this walk, but the outputs use different whitespace
// rules and only @p_title may be trimmed afterwards: the anchor policy
// concatenates raw token content, so a heading like `# a ![x](y)` keeps the
// trailing space of its text token and slugs to `a-`, and a soft break
// contributes nothing at all (`Foo\nbar` under a setext rule slugs to `foobar`).
//
// Literals are owned by cmark and follow its parser profile. Do not escape,
// unescape or free them here (code and formula literals can intentionally be raw).
//
static void appendHeadingText(cmark_node *p_node, QString &p_title, QString &p_anchorText) {
  // Deep emphasis is valid input. Walk links instead of consuming the native stack.
  auto *child = cmark_node_first_child(p_node);
  while (child) {
    bool descend = true;
    const cmark_node_type type = cmark_node_get_type(child);
    switch (type) {
    case CMARK_NODE_TEXT:
    case CMARK_NODE_CODE:
    case CMARK_NODE_FORMULA_INLINE: {
      const char *literal = cmark_node_get_literal(child);
      if (literal) {
        const QString text = QString::fromUtf8(literal);
        p_title += text;
        p_anchorText += text;
      }
      break;
    }

    case CMARK_NODE_SOFTBREAK:
    case CMARK_NODE_LINEBREAK:
      // A break is whitespace in the rendered heading, but markdown-it-anchor
      // drops the token entirely, so it must NOT reach the anchor input.
      p_title += QStringLiteral(" ");
      break;

    case CMARK_NODE_IMAGE:
      // The alt text is not part of the rendered textContent.
      descend = false;
      break;

    case CMARK_NODE_HTML_INLINE:
      // A leaf whose literal is the tag itself: `## <b>x</b>` renders as `x`.
      descend = false;
      break;

    case CMARK_NODE_FOOTNOTE_REFERENCE:
    case CMARK_NODE_INLINE_FOOTNOTE:
      // Footnote bodies are not part of the heading title or its anchor input.
      descend = false;
      break;

    default:
      // Formatting and links contribute their children; unknown leaves contribute nothing.
      break;
    }
    auto *nested = descend ? cmark_node_first_child(child) : nullptr;
    if (nested) {
      child = nested;
      continue;
    }
    cmark_node *next = nullptr;
    while (child && child != p_node && !(next = cmark_node_next(child))) {
      child = cmark_node_parent(child);
    }
    child = child && child != p_node ? next : nullptr;
  }
}

// Viewer HTML emits the main body first and defers each referenced definition
// until its assigned footnote number. Nested definitions have their own turn.
static int headingFootnoteGroup(cmark_node *p_node) {
  for (auto parent = p_node->parent; parent; parent = parent->parent) {
    if (parent->type == CMARK_NODE_FOOTNOTE_DEFINITION) {
      return parent->as.footnote_def.number > 0 ? parent->as.footnote_def.number : -1;
    }
  }
  return 0;
}

// The viewer renders a sole image's alt subtree as its figure caption. Ordinary
// image alt text is plain, so footnote markers there do not render a definition.
static bool isHeadingFigureImage(cmark_node *p_image) {
  cmark_node *child = p_image;
  cmark_node *parent = child->parent;
  if (parent && (parent->type == CMARK_NODE_LINK || parent->type == CMARK_NODE_WIKILINK)) {
    if (parent->first_child != child || child->next) {
      return false;
    }
    child = parent;
    parent = child->parent;
  }
  return parent && parent->type == CMARK_NODE_PARAGRAPH && parent->first_child == child &&
         !child->next &&
         !(parent->parent && parent == parent->parent->first_child &&
           cmark_node_get_task_checked(parent->parent) >= 0);
}

void vte::md::HeadingRenderOrder::observe(cmark_node *p_node) {
  if ((p_node->type != CMARK_NODE_FOOTNOTE_REFERENCE &&
       p_node->type != CMARK_NODE_INLINE_FOOTNOTE) ||
      p_node->as.footnote_ref.number <= 0 || headingFootnoteGroup(p_node) < 0) {
    return;
  }
  for (auto parent = p_node->parent; parent; parent = parent->parent) {
    if (parent->type == CMARK_NODE_IMAGE && !isHeadingFigureImage(parent)) {
      return;
    }
  }
  m_referencedFootnotes.insert(p_node->as.footnote_ref.number);
}

void vte::md::HeadingRenderOrder::finish(QVector<HeadingInfo> &p_headings) const {
  // Until this boundary m_renderOrder is the temporary enclosing footnote
  // group, never a published rank. Hidden headings retain their source slots.
  for (auto &heading : p_headings) {
    if (heading.m_renderOrder > 0 && !m_referencedFootnotes.contains(heading.m_renderOrder)) {
      heading.m_renderOrder = -1;
    }
  }
  std::sort(p_headings.begin(), p_headings.end(),
            [](const HeadingInfo &p_left, const HeadingInfo &p_right) {
              return p_left.m_renderOrder == p_right.m_renderOrder
                         ? p_left.m_startPos < p_right.m_startPos
                         : p_left.m_renderOrder < p_right.m_renderOrder;
            });
  int rank = 0;
  for (auto &heading : p_headings) {
    if (heading.m_renderOrder >= 0) {
      heading.m_renderOrder = rank++;
    }
  }
  std::sort(p_headings.begin(), p_headings.end(),
            [](const HeadingInfo &p_left, const HeadingInfo &p_right) {
              return p_left.m_startPos < p_right.m_startPos;
            });
}

vte::md::HeadingInfo vte::md::headingInfo(cmark_node *p_node, int p_absStart, int p_absEnd,
                                          int p_startBlock) {
  HeadingInfo heading;
  heading.m_startPos = p_absStart;
  heading.m_endPos = p_absEnd;
  heading.m_startLine = p_startBlock + cmark_node_get_content_start_line(p_node) - 1;
  heading.m_renderOrder = headingFootnoteGroup(p_node);
  heading.m_level = cmark_node_get_heading_level(p_node);
  heading.m_isEmpty = cmark_node_first_child(p_node) == nullptr;
  heading.m_isSetext = p_node->as.heading.setext;
  appendHeadingText(p_node, heading.m_title, heading.m_anchorText);
  // Only the display title is trimmed; see the note above on why the anchor
  // input must keep markdown-it-anchor's raw concatenation.
  heading.m_title = heading.m_title.trimmed();
  return heading;
}

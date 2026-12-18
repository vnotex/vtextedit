#ifndef VTE_MARKDOWNTABLESERIALIZER_H
#define VTE_MARKDOWNTABLESERIALIZER_H

#include <QPoint>
#include <vtextedit/preview.h>

namespace vte {
// Canonical Markdown serialization of an editable table sheet.
//
// The dialect targeted here is the one this cmark fork accepts: both the
// leading and the trailing pipe are mandatory.
//
// The canonical form is compact: every cell is emitted with exactly one space
// inside each border and columns are never padded to a common width, so a
// single long cell cannot amplify the source by the row count.
//
// Padding is available as an OPT-IN (@p_align): the cells of a column are then
// padded to its widest entry - measured in display columns, so a CJK character
// counts 2 and a combining mark 0 - and the delimiter row's dashes are grown
// to match, with the `:` markers still at the edges. Text placement follows the
// column's alignment. A table with a column wider than 200 display columns
// falls back to the compact form, which is the reason the compact contract
// exists in the first place.
class TablePreviewSerializer {
public:
  // Escape a '|' only when it is preceded by an even number of backslashes.
  // Idempotent: already escaped pipes are left untouched.
  static QString escapeCell(const QString &p_cell, QVector<int> *p_sourceOffsets = nullptr);

  // Whether the row prefixes can be reproduced without corrupting nesting.
  // The first row may carry a list marker; every following row (including the
  // delimiter row) must share one identical whitespace/block-quote prefix.
  static bool arePrefixesSafe(const QVector<QString> &p_rowPrefixes,
                              const QString &p_delimiterPrefix);

  // Returns an empty string when the table cannot be serialized safely.
  //
  // @p_align opts into the padded, column-aligned form. It defaults to false,
  // so the compact form stays the contract for every caller which does not ask
  // for anything else. Note that the ceiling fallback is NOT this function's
  // failure channel: it emits compact output rather than an empty string.
  static QString serialize(const QVector<QVector<QString>> &p_cells,
                           const QVector<PreviewTableAlignment> &p_alignments,
                           const QVector<QString> &p_rowPrefixes, const QString &p_delimiterPrefix,
                           bool p_align = false);
};

// HTML serialization of an editable table sheet, for the tables GFM pipe
// syntax cannot express.
//
// A table is written back as HTML when it was read as HTML, or as soon as any
// cell spans more than one row or column: `colspan` and `rowspan` have no pipe
// spelling at all. The conversion is one-way (decision D-e).
//
// The output must satisfy the SAME canonical subset the scanner enforces
// (decision D-i), because the host validates a write-back by re-parsing it: a
// commit whose output the scanner then refuses is unrecoverable in place -- the
// source is replaced, the re-parse finds no table, and the user is left with
// raw HTML and no sheet. Every path therefore fails CLOSED, returning an empty
// string, which flushPendingCommit() already reads as a rejection.
class TablePreviewHtmlSerializer {
public:
  // Render one cell's Markdown source to the HTML that follows its payload
  // comment, guaranteed to be a SINGLE LINE.
  //
  // The guarantee is not cosmetic. cmark terminates every block with a newline,
  // and one line of Markdown can render to multi-line HTML: `- x` becomes a
  // `<ul>`/`<li>` block, `# x` a block plus a newline, four leading spaces a
  // `<pre><code>x\n</code></pre>`. A multi-line cell fails the scanner's
  // one-line rule and the whole table stops previewing.
  //
  // The rule: strip the wrapping `<p>…</p>` when the render is a single
  // paragraph, strip trailing newlines, then encode every REMAINING line
  // separator as the character reference `&#10;` -- never as a space. `&#10;`
  // is whitespace-collapsed exactly like a newline outside `<pre>` and
  // preserved exactly like one inside it, so the rendered result is unchanged
  // in both contexts; a literal space would silently rewrite `x\n` to `x `
  // inside preformatted text.
  //
  // Returns an empty string when the result is still not single-line.
  static QString renderCellHtml(const QString &p_markdown, int p_parseOptions = 0);

  // `<!--vte-md:PAYLOAD-->` for @p_text (decision D-b).
  static QString payloadComment(const QString &p_text);

  // Serialize the logical grid.
  //
  // @p_cells is row major over the grid, empty at a covered slot. @p_spans
  // carries (colSpan, rowSpan) at each origin and (0, 0) at a covered slot.
  // @p_cellTags and @p_rowTags hold the verbatim source tags, empty for
  // anything this sheet generated.
  //
  // Returns an empty string for anything the Markdown serializer also refuses:
  // no cells, zero width, or a line separator inside a cell.
  static QString serialize(const QVector<QVector<QString>> &p_cells,
                           const QVector<QVector<QPoint>> &p_spans,
                           const QVector<QVector<QString>> &p_cellTags,
                           const QVector<QString> &p_rowTags, const QString &p_openTag,
                           const QVector<PreviewTableAlignment> &p_alignments, bool p_hasHeaderRow,
                           bool p_markdownBacked, int p_parseOptions = 0);
};
} // namespace vte

#endif

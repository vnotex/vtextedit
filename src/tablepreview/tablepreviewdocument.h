#ifndef VTE_TABLEPREVIEWDOCUMENT_H
#define VTE_TABLEPREVIEWDOCUMENT_H

#include "tablepreviewadapter.h"
#include <markdowneditor/documentresourcemgr.h>
#include <markdowneditor/markdowntablepreviewadapter.h>
#include <markdowneditor/textdocumentlayout.h>
#include <vtextedit/markdowneditorconfig.h>
#include <vtextedit/orderedintset.h>

#include <QHash>
#include <QTextCursor>
#include <QTextImageFormat>
#include <QUrl>

class QTextDocument;
class QTextTable;

namespace vte {
// Total number of table sheet grid cells constructed by
// TablePreviewDocument::build() since the last reset. Diagnostics only.
//
// Process wide, and deliberately so: the count originates deep inside the
// document builder, which has no back pointer to the host that would publish
// it, and threading one down purely for a counter would put a diagnostics
// concern into the sheet's ownership graph. InteractivePreviewHost mirrors the
// value into its c_tableCellsBuiltProperty, and the benchmark that reads it
// drives a single editor at a time.
quint64 tablePreviewCellsBuilt();

void resetTablePreviewCellsBuilt();

// The rich text document behind one editable sheet: a QTextDocument holding a
// single QTextTable, plus the metadata a QTextTable cannot carry.
//
// The document is the single source of truth. There is no parallel cell
// matrix: the cells are derived from the table on demand, so a caret sitting
// in a half-typed cell can never disagree with what is about to be serialized.
//
// The table is a LOGICAL GRID of rowCount() x columnCount() slots. Each slot is
// either an ORIGIN carrying text and metadata, or is COVERED by an origin above
// or to the left of it. A pipe table is the degenerate case where every slot is
// a 1x1 origin.
class TablePreviewDocument {
  friend class TablePreviewSheet;
  friend class TablePreviewWidget;

public:
  // Upper bound on the number of cells one sheet materializes.
  //
  // Measured, not guessed. A QTextTable is not virtualized: every cell is a
  // QTextBlock, the sheet renders at its full natural height, and Qt relays
  // the whole table out on any change inside it. On a release build the cost
  // is linear in the cell count and independent of the shape - at a constant
  // 300 cells, 300x1, 30x10 and 1x300 all land within 10.6 to 17.4 ms - at
  // roughly 0.055 ms per cell for the first layout, for a width reflow and,
  // crucially, for every single keystroke:
  //
  //     cells     first layout   reflow   one keystroke
  //       200            10 ms    10 ms         10.6 ms
  //       300            16 ms    16 ms         16.5 ms
  //       500            28 ms    29 ms         29.1 ms
  //      2000           136 ms   140 ms          138 ms
  //    200000         36702 ms 36367 ms        36386 ms
  //
  // 300 cells is therefore the last shape whose keystroke still costs about
  // one 16 ms frame rather than a multiple of it. The previous QTableView
  // sheet could afford 200000 because it was virtualized and fitted only the
  // rows it actually showed; this substrate cannot, so the bound is roughly
  // three orders of magnitude lower. A table over it is left to the static
  // source rendering, exactly as before.
  static const int c_maxCells;

  // Upper bound on the number of columns.
  //
  // Not a latency bound - at a constant cell count the shape does not affect
  // the layout cost at all - but it still binds on its own for a short table:
  // a one-row 250-column table is 250 cells, inside the bound above, and is
  // refused here. Inherited unchanged from the QTableView sheet.
  //
  // There is deliberately no matching row bound: with c_maxCells at 300, more
  // than 300 rows already means more than 300 cells for any table with at
  // least one column, so a row bound could never decide anything.
  static const int c_maxColumns;

  // Whether the normalized sheet of @p_table stays inside every bound above.
  static bool isWithinLimits(const TablePreview &p_table);

  // The number of cells the normalized sheet of @p_table would occupy.
  static qint64 normalizedCellCount(const TablePreview &p_table);

  // The width the normalized sheet of @p_table would have.
  static int normalizedColumnCount(const TablePreview &p_table);

  TablePreviewDocument();

  ~TablePreviewDocument();

  // Never null. Not parented, so whoever renders it must not outlive this.
  QTextDocument *document() const;
  TextDocumentLayout *documentLayout() const { return m_layout; }
  const DocumentResourceMgr *resourceMgr() const { return m_resourceMgr.data(); }

  // Null until the first successful binding.
  QTextTable *table() const;

  // Rebuild the document from @p_table, normalizing the ragged matrix exactly
  // as the source snapshot describes it: every row padded to the widest row,
  // the alignments extended with PreviewTableAlignment::None.
  void setTable(const QSharedPointer<const TablePreview> &p_table);

  // A pending host echo may lag the last accepted edit. Restore that grid
  // without replacing the adapter's authority over the source binding.
  void setAdapter(const QSharedPointer<TablePreviewAdapter> &p_adapter,
                  const TableGrid *p_restore = nullptr);
  // Acknowledge a new binding without touching live text, geometry or undo.
  void updateAdapter(const QSharedPointer<TablePreviewAdapter> &p_adapter);
  bool hasAdapter() const { return !m_adapter.isNull(); }
  TableGrid grid() const;
  bool hasValidGrid() const;
  bool canReshape() const;
  bool canAlign() const;
  bool canAlignColumn(int p_column) const;
  bool canDeleteTable() const;
  int protectedRows() const;
  int minimumRowCount() const;
  bool canResizeTable() const;
  bool canResizeTable(int p_rows, int p_columns) const;

  int rowCount() const;

  int columnCount() const;

  // --- The logical grid. ---

  // How the table is spelled in the source, and therefore which serializer a
  // commit uses. Sticky: once Html, never Markdown again (decision D-e).
  PreviewTableSyntax syntax() const;

  // Decision D-j: whether the cells hold Markdown source rather than literal
  // HTML text. Per table, never per cell.
  bool isMarkdownBacked() const;

  // Whether row 0 is a header row. Always true for a pipe table; for an HTML
  // table true iff row 0 was entirely `<th>`. Drives the header row count, the
  // row-0 bold weight, the `<th>` vs `<td>` choice for a generated cell, and
  // the serializer.
  bool hasHeaderRow() const;

  // Whether slot (@p_row, @p_column) owns its content rather than being covered
  // by a merged cell.
  //
  // Note that QTextTableCell::column() reports the ORIGIN column for every
  // covered slot, so it can NEVER answer "which half of a colspan is this" --
  // any slot-to-column mapping must go through the grid coordinates, not
  // through the cell.
  bool isOrigin(int p_row, int p_column) const;

  // Span of the cell OWNING slot (@p_row, @p_column); 1 outside the table.
  int rowSpanAt(int p_row, int p_column) const;
  int colSpanAt(int p_row, int p_column) const;

  // Whether any cell spans more than one row or column. A table holding one is
  // written back as HTML even when it was authored as pipe syntax, because GFM
  // cannot express a span (decision D-h).
  bool hasMergedCells() const;

  // Whether @p_column is spanned by a merged cell, which makes a per-column
  // alignment unrepresentable: a spanning cell carries ONE `align` attribute
  // (decision D-m). Splitting the cell restores alignment control.
  bool isColumnSpanned(int p_column) const;

  // The cell matrix, derived from the live table.
  QVector<QVector<QString>> cells() const;
  const QVector<PreviewTableAlignment> &columnAlignments() const { return m_alignments; }

  // References are valid only until the cache is next changed.
  const TableCellSyntax &cellInlineData(const QString &p_source);

  // Half-open UTF-16 source projection (1:1 with document positions now that
  // inline previews are rendered out-of-band by TextDocumentLayout).
  QString sourceText(int p_start, int p_end) const;
  int sourceOffset(int p_row, int p_column, int p_documentPosition) const;
  int documentPosition(int p_row, int p_column, int p_sourceOffset) const;
  bool isApplyingInlinePreviews() const { return m_applyingInlinePreviews > 0; }
  int inlinePreviewCount() const { return m_inlinePreviews.size(); }
  void setInlinePreviews(PreviewData::Source p_source,
                         const QVector<TableCellInlinePreview> &p_previews);
  bool findInlinePreview(int p_row, int p_column, int p_startOffset, int p_endOffset,
                         PreviewData::Source p_source, QPixmap *p_image, QSize *p_logicalSize,
                         QRgb *p_backgroundColor) const;
  // If @p_docPos (in document coordinates) lies inside a painted inline image
  // preview, return the start document position of that image's source span;
  // otherwise return -1.
  int inlineImagePositionAt(const QPointF &p_docPos) const;
  void refreshInlinePreviewSizes();
  void markInlinePreviewSizeRefreshPending() { m_inlinePreviewSizeRefreshPending = true; }
  bool inlinePreviewSizeRefreshPending() const { return m_inlinePreviewSizeRefreshPending; }
  bool consumeInlinePreviewSizeRefreshPending() {
    const bool pending = m_inlinePreviewSizeRefreshPending;
    m_inlinePreviewSizeRefreshPending = false;
    return pending;
  }
  void revalidateInlinePreviews();
  void setConcealRules(const MarkdownConcealRules &p_rules,
                       const QTextCharFormat &p_compactFormat = QTextCharFormat());
  bool hasPersistentConcealment() const { return m_concealRules.hasPersistentSyntaxRules(); }
  class InlinePreviewGuard {
  public:
    explicit InlinePreviewGuard(TablePreviewDocument *p_document) : m_document(p_document) {
      ++m_document->m_applyingInlinePreviews;
    }
    ~InlinePreviewGuard() { --m_document->m_applyingInlinePreviews; }
    InlinePreviewGuard(const InlinePreviewGuard &) = delete;
    InlinePreviewGuard &operator=(const InlinePreviewGuard &) = delete;

  private:
    TablePreviewDocument *m_document;
  };

  // Whether the contents can be written back without changing what the table
  // renders to. A body row wider than the header declares would otherwise
  // promote its excess cells into the header and delimiter rows, silently
  // giving the table a column GFM currently ignores.
  bool isRoundTrippable() const;

  // Whether the document still holds a table at all.
  //
  // The last line of defence. Every mutation is supposed to be confined to one
  // cell, because removing a selection which crosses a frame boundary removes
  // the frame - and this object would then be holding a dangling QTextTable.
  // Re-resolved from the document rather than compared against the cached
  // pointer, which is exactly what dangles in the case this detects.
  bool isIntact() const;

  // Incremented by every STRUCTURAL mutation - a build or rebuild, a row or
  // column insertion or removal, a merge, a split.
  //
  // Monotonic on purpose. The sheet's undo ring (decision D2) also fingerprints
  // the live geometry, but geometry alone is not enough: a structural change is
  // REVERSIBLE, so a merge followed by a split restores the row and column
  // counts and every slot's owner while leaving the cell TEXT rearranged. A
  // ring keyed only to the shape would come back to life and replay a
  // pre-merge cell over a post-split one. A counter cannot come back.
  quint64 structureGeneration() const { return m_structureGeneration; }

  // The active binding determines the language of both source representations.
  QString serializedSource(bool p_align = false) const;
  QString clipboardSource(bool p_align = false) const;

  // Canonical Markdown of the current document contents.
  //
  // @p_align opts into the padded, column-aligned pipe form. It is forwarded to
  // the Markdown serializer only: an HTML-backed or merged table is written by
  // TablePreviewHtmlSerializer, whose output has to match the scanner's
  // canonical subset exactly, so it ignores the flag.
  QString toMarkdown(bool p_align = false) const;

  // Copy-oriented Markdown of the current contents: the same table as
  // toMarkdown(), but deliberately without the row/delimiter prefixes the
  // binding carried (a blockquote's "> ", a list item's indent). The two are
  // not interchangeable - toMarkdown() is what the commit path writes back,
  // and dropping the prefixes there would tear the table out of its block.
  //
  // isRoundTrippable() is deliberately not required here: a ragged sheet is
  // widened by the serializer, which is harmless because nothing is written
  // back from this. Empty when the contents cannot be serialized safely (no
  // cells, zero width, or a cell holding a line separator).
  //
  // Pipe syntax CANNOT express a span, so a merged origin's text is put in its
  // origin slot and every covered slot is an empty string. The copy is
  // therefore a flattened view of a merged table, not a faithful one; toHtml()
  // is the faithful copy.
  //
  // @p_align opts into the padded form exactly as toMarkdown() does, so what
  // the user pastes matches what the document would get.
  QString toStandaloneMarkdown(bool p_align = false) const;

  // Clipboard HTML in the active language. Markdown pipe tables are rendered
  // by cmark without source padding; native spans stay intact.
  QString toHtml() const;

  // Whether one more row would still fit inside the cell bound.
  //
  // Growth by keystroke is the one path which is not covered by
  // isWithinLimits(), which only ever runs at bind time. The bound is the
  // latency budget documented on c_maxCells, and a keystroke which crossed it
  // would make every following keystroke miss its frame.
  bool canAppendRow() const;

  // Whether one more row would still fit inside the cell bound. Identical to
  // canAppendRow(): where a row is inserted does not change the cell count.
  bool canInsertRow() const;

  // Whether one more column would still fit inside both bounds. A column costs
  // one cell per row, and columns carry a bound of their own.
  bool canInsertColumn() const;

  // A Markdown sheet keeps its first row, which may carry a list marker;
  // custom sheets protect all header rows and the last body row.
  bool canDeleteRow(int p_row) const;

  // Whether @p_column may be removed. A table needs at least one column.
  bool canDeleteColumn(int p_column) const;

  // Whether @p_row may swap with @p_row + @p_delta (@p_delta is -1 or +1).
  // Refuses protected header rows and rows intersected by a multi-row span.
  bool canMoveRow(int p_row, int p_delta) const;

  // Whether @p_column may swap with @p_column + @p_delta (@p_delta is -1 or +1).
  // Refuses columns intersected by a multi-column span.
  bool canMoveColumn(int p_column, int p_delta) const;
  static int clipboardRowCount();
  static int clipboardColumnCount();

  bool canCopyRows(int p_startRow, int p_rowCount) const;
  bool canCutRows(int p_startRow, int p_rowCount) const;
  bool canPasteRowsAt(int p_insertRow) const;
  bool copyRows(int p_startRow, int p_rowCount) const;
  bool cutRows(int p_startRow, int p_rowCount);
  bool pasteRows(int p_insertRow);

  bool canCopyColumns(int p_startCol, int p_colCount) const;
  bool canCutColumns(int p_startCol, int p_colCount) const;
  bool canPasteColumnsAt(int p_insertCol) const;
  bool copyColumns(int p_startCol, int p_colCount) const;
  bool cutColumns(int p_startCol, int p_colCount);
  bool pasteColumns(int p_insertCol);

  // Insert one empty row above @p_row, never before the protected rows.
  // Passing rowCount() appends, which is what appendRow() is.
  //
  // Every precondition is checked before the edit block opens, because
  // QTextTable clamps an out-of-range index silently while QVector::insert()
  // asserts on one - and the two diverging is exactly the metadata/table drift
  // the serializer answers by throwing the edit away.
  //
  // Returns false when the row could not be inserted, in which case nothing
  // was touched.
  bool insertRow(int p_row);

  // Remove @p_row, which must be an ordinary body row.
  bool removeRow(int p_row);

  // Insert one empty column at @p_column, shifting the rest right. Passing
  // columnCount() appends.
  //
  // The Markdown adapter moves the declared width with the column count.
  bool insertColumn(int p_column);

  // Remove @p_column, together with its alignment.
  bool removeColumn(int p_column);

  // Swap @p_row with @p_row + @p_delta (@p_delta is -1 or +1), preserving
  // horizontal spans, cell tags and HTML row tags.
  bool moveRow(int p_row, int p_delta);

  // Swap @p_column with @p_column + @p_delta (@p_delta is -1 or +1), preserving
  // vertical spans, alignments, column tags and cell tags.
  bool moveColumn(int p_column, int p_delta);

  // Resize the table to @p_rows x @p_columns by appending or truncating rows
  // at the bottom and columns at the right. Returns false on invalid bounds or
  // when dimensions are unchanged.
  bool resizeTable(int p_rows, int p_columns);

  // The grid rectangle a selection resolves to, or an invalid rectangle when
  // it does not lie inside the table at all. A caret with no selection
  // resolves to the 1x1 rectangle of its own origin.
  //
  // Expressed in GRID coordinates, so it distinguishes the halves of a colspan
  // that QTextTableCell::column() cannot.
  QRect selectionRect(const QTextCursor &p_cursor) const;

  // Whether the cells @p_cursor selects can be merged.
  //
  // Requires: a rectangle larger than 1x1, wholly inside the table, not
  // straddling the header row and a body row, not on a Markdown table carrying
  // container prefixes (decision D-l), and -- crucially -- CONTAINMENT: every
  // distinct origin the rectangle touches must have its whole
  // rowSpan x colSpan box inside it.
  //
  // The containment rule is not cosmetic. An imported HTML table can already
  // carry spans, and QTextTable::mergeCells() SILENTLY REFUSES a request whose
  // edge cuts a cell. Clearing the texts first and then not merging would erase
  // content and leave the metadata describing geometry that never changed.
  bool canMergeCells(const QTextCursor &p_cursor) const;

  // Merge the cells @p_cursor selects into one.
  //
  // The surviving cell's text is the non-empty source texts in grid order
  // joined with a single space (decision D-k). QTextTable::mergeCells()' own
  // concatenation is deliberately not used: it introduces paragraph breaks,
  // which hasLineSeparator() rejects, so the table would stop serializing.
  //
  // RECOVERY, NOT ROLLBACK. A beginEditBlock/endEditBlock pair groups edits; it
  // is not a transaction, and this document's undo stack is disabled, so there
  // is nothing to abort into. The full grid is snapshotted before the block and
  // the document is rebuilt from it if the post-merge verification fails. That
  // is a defence against an unexpected Qt refusal, not the normal path: the
  // containment preflight in canMergeCells() is what makes it unreachable.
  bool mergeCells(const QTextCursor &p_cursor);

  // Whether the cell owning slot (@p_row, @p_column) spans more than one slot
  // and may therefore be split back into 1x1 cells.
  bool canSplitCell(int p_row, int p_column) const;

  // Split the cell owning slot (@p_row, @p_column) into 1x1 cells. The origin
  // keeps its text and its verbatim tag; each newly exposed slot gets a
  // generated `<th>` or `<td>` per hasHeaderRow().
  bool splitCell(int p_row, int p_column);

  // Set the alignment of @p_column, which is what the delimiter row of the
  // serialized table carries.
  //
  // Returns false when the value is unchanged, so an idempotent menu click
  // does not arm a commit. The re-formatting is a document change like any
  // other, which is what carries a None -> Left switch - invisible in the
  // rendered table, both being Qt::AlignLeft - to the commit machinery.
  bool setColumnAlignment(int p_column, PreviewTableAlignment p_alignment);

  PreviewTableAlignment columnAlignment(int p_column) const;

  // Append one empty row at the bottom of the table.
  //
  // As with insertRow(), the adapter's source metadata and the new cells'
  // formats must be updated together with the Qt geometry.
  //
  // Returns false when the row could not be added, in which case nothing was
  // touched.
  bool appendRow();

  // The character format a cell of @p_row starts from, before any syntax run
  // is merged over it: the header text style (without cell background) for
  // header rows, and empty for body rows.
  //
  // Typed and pasted text starts here; the synchronous live-cell refresh then
  // overlays syntax without inheriting a neighbouring span's format.
  QTextCharFormat baselineCellFormat(int p_row) const;

  // Structural alignment/header formatting. The coherent-change refresh adds
  // syntax after the complete mutation, without rebuilding the document.
  void applyCellFormats();

  void setSyntaxStyles(const QVector<QTextCharFormat> &p_styles, int p_parseOptions = 0);

  // Returns true when the header format changed.
  bool setHeaderFormat(const QTextCharFormat &p_format);
  // Inclusive document interval; either negative endpoint repaints all origins.
  // Structure/style changes also force a full repaint. Returns whether any
  // formats were written; unchanged live text always reuses its parsed units.
  bool refreshCellSyntaxFormats(int p_start = -1, int p_end = -1);
  void applySourceCharFormat(int p_start, int p_end, const QTextCharFormat &p_format,
                             bool p_merge = false);

  // The one colour the table itself owns. Separate from applyCellFormats()
  // because a rebuild has just written every per-cell format and only this is
  // still owed.
  void applyPalette(const QPalette &p_palette);

private:
  QVector<QVector<QString>> projectCells(QVector<QVector<QPoint>> *p_spans) const;
  bool supportsInlinePreviews() const;
  const TableCellSyntax &cachedSyntax(const QString &p_source, bool &p_newText);

  // The verbatim tag of the origin OWNING each slot, repeated on every slot it
  // covers. Captured before a structural mutation, so a spanning origin whose
  // own coordinates are about to be deleted can still be found from a slot that
  // survives.
  QVector<QVector<QString>> ownerTagGrid() const;

  // Rebuild the origin tags after a structural mutation, keyed to the
  // LIVE geometry QTextTable now reports.
  //
  // A positional insert()/remove() on the metadata is wrong for a spanning
  // cell: deleting the origin ROW of a rowspan (or the origin COLUMN of a
  // colspan) makes Qt keep the cell and MOVE its origin, and the positional
  // edit would discard the only copy of its authored tag -- silently destroying
  // `class`, `style` and `data-*` at the next commit, against decision D-g.
  //
  // @p_rowMap and @p_columnMap give, for each POST-mutation index, the
  // pre-mutation index it came from, or -1 for one this sheet inserted.
  void remapCellMeta(const QVector<QVector<QString>> &p_ownerTags, const QVector<int> &p_rowMap,
                     const QVector<int> &p_columnMap);

  // Bump structureGeneration(). Called from every structural mutator, just
  // before it closes its edit block.
  void noteStructuralChange();

  void build(const TableGrid &p_grid);

  // The single writer of one cell's formats, so build() and applyCellFormats()
  // cannot drift apart.
  void applyCellFormat(int p_row, int p_column);

  // The cell-level format written via QTextTableCell::setFormat(): baseline
  // text format plus any header background brush for header rows.
  QTextCharFormat cellBoxFormat(int p_row) const;

  // Merge already-resolved runs sequentially. Reject invalid ranges whole;
  // clipping would hide offset drift and paint the wrong substring.
  void applyCellSyntaxFormats(int p_row, int p_column, const QVector<PreviewFormatRun> &p_runs);

  // The block format one column's cells carry.
  Qt::Alignment blockAlignment(int p_column) const;

  // Rewrite the table format's column width constraints to one VariableLength
  // entry per column.
  //
  // Defensive canonicalization rather than a workaround: both supported Qt
  // majors do resize a non-empty constraints vector on insertColumns() and
  // removeColumns(), but the vector is what build() hands the layout to share
  // the band out by content, and a stale one would silently change how every
  // column is measured.
  void rewriteColumnConstraints();
  struct InlinePreviewBinding {
    int m_row = -1;
    int m_column = -1;
    QTextCursor m_start;
    QTextCursor m_end;
    QString m_sourceCell;
    QString m_elementSource;
    PreviewData::Source m_source = PreviewData::ImageLink;
    QPixmap m_image;
    QSize m_logicalSize;
    QRgb m_backgroundColor = 0;
    int m_slot = -1;
    quint64 m_generation = 0;
    QString resourceName() const { return QStringLiteral("vte-table-preview:%1").arg(m_slot); }
  };
  bool validInlinePreview(const InlinePreviewBinding &p_binding);
  bool hasInlineElement(const QString &p_source, int p_start, int p_end,
                        PreviewData::Source p_kind);
  void retireInlinePreview(int p_index, OrderedIntSet *p_dirtyBlocks = nullptr);
  void clearInlinePreviews(PreviewData::Source p_source = PreviewData::MaxSource);
  void updateInlinePreviewResource(const InlinePreviewBinding &p_binding);
  void syncInlinePreviewBlocks(const OrderedIntSet &p_extraDirtyBlocks = {});
  void updateCellConcealment();
  void updateCellLineBreaks();
  QVector<InlinePreviewBinding> m_inlinePreviews;
  QVector<int> m_freeInlinePreviewSlots;
  int m_nextInlinePreviewSlot = 0;
  quint64 m_inlinePreviewGenerations[PreviewData::MaxSource] = {};
  TimeStamp m_previewTimeStamp = 0;
  QSet<int> m_previewBlocks;
  bool m_inlinePreviewSizeRefreshPending = false;

  int m_applyingInlinePreviews = 0;

  // Destroyed AFTER m_doc (and m_layout, which borrows m_resourceMgr).
  QScopedPointer<DocumentResourceMgr> m_resourceMgr;
  QScopedPointer<QTextDocument> m_doc;
  // Owned by m_doc.
  TextDocumentLayout *m_layout = nullptr;

  // Owned by m_doc.
  QTextTable *m_table = nullptr;
  QSharedPointer<TablePreviewAdapter> m_adapter;

  MarkdownConcealRules m_concealRules;
  QTextCharFormat m_concealedFormat;
  MarkdownTablePreviewAdapter m_markdown;

  struct CellHighlightCacheEntry {
    TableCellSyntax m_syntax;
    MarkdownTablePreviewAdapter::Highlights m_highlights;
  };

  // Exact live strings only, shared by duplicate origins and retained on rebuild.
  QHash<QString, CellHighlightCacheEntry> m_cellHighlightCache;
  QVector<QTextCharFormat> m_syntaxStyles;
  QTextCharFormat m_headerFormat;
  int m_parseOptions = 0;
  quint64 m_highlightedStructureGeneration = 0;
  bool m_syntaxStylesDirty = true;

  QVector<PreviewTableAlignment> m_alignments;

  QVector<QString> m_columnTags;

  int m_headerRows = 0;

  int m_rowCount = 0;

  int m_columnCount = 0;

  // See structureGeneration().
  quint64 m_structureGeneration = 0;

  // Opaque source tags indexed by origin. QTextTable owns the live spans;
  // only this metadata needs to travel beside the document across mutations.
  QVector<QVector<QString>> m_cellMeta;
};
} // namespace vte

#endif

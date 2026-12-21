#ifndef VTE_TABLEPREVIEWMODEL_H
#define VTE_TABLEPREVIEWMODEL_H

#include <vtextedit/markdownhighlighterdata.h>
#include <vtextedit/preview.h>
#include <vtextedit/previewdata.h>

#include <QPixmap>
#include <QPoint>

namespace vte {
// Rectangular origin grid. A span is (columns, rows); (0,0) denotes a covered slot.
// Tags are opaque to the editor and follow surviving origins/columns through edits.
struct TableGrid {
  QVector<QVector<QString>> m_cells;
  QVector<QVector<QPoint>> m_spans;
  QVector<QVector<QString>> m_tags;
  QVector<PreviewTableAlignment> m_alignments;
  QVector<QString> m_columnTags;
  int m_headerRows = 0;
  static constexpr int c_maxCells = 300;
  static constexpr int c_maxColumns = 200;
  bool m_editable = false;
  bool m_structural = false;
  bool m_alignment = false;
  bool m_deletable = false;
};

struct TableInlineRange {
  int m_startPos = 0;
  int m_endPos = 0;
  QString m_destination;
  bool m_asciiMath = false;
};

struct TableCellLineBreak {
  int m_startPos = 0;
  int m_endPos = 0;
};

struct TableCellSyntax {
  QVector<PreviewFormatRun> m_formats;
  QVector<TableInlineRange> imageElements;
  QVector<TableInlineRange> mathElements;
  md::ConcealRanges m_concealRanges;
  QVector<TableCellLineBreak> m_lineBreaks;
  bool m_used = false;
};

// Published trimmed-cell coordinates. The document maps these back to its live source.
struct TableCellInlinePreview {
  int m_row = -1;
  int m_column = -1;
  int m_start = -1;
  int m_end = -1;
  QString m_sourceCell;
  QString m_elementSource;
  PreviewData::Source m_source = PreviewData::ImageLink;
  QPixmap m_image;
  QSize m_logicalSize;
  QRgb m_backgroundColor = 0;
};

namespace table {
// Whether @p_code is one of the separators a table row can never carry: the
// serializer emits one source line per row, and every one of these would end
// that line early.
inline bool isLineSeparator(ushort p_code) {
  return p_code == '\n' || p_code == '\r' || p_code == 0x2028 || p_code == 0x2029;
}

inline bool hasLineSeparator(const QString &p_text) {
  for (int i = 0; i < p_text.size(); ++i) {
    if (isLineSeparator(p_text.at(i).unicode())) {
      return true;
    }
  }

  return false;
}

// Padding inside one cell, in pixels. Small enough that a compact table does
// not turn into a spreadsheet, large enough that the text does not touch the
// border.
inline constexpr qreal c_cellPadding = 3;

// The margin the document keeps around the table. The table itself spans the
// whole remaining width, so this is the only gap between the border and the
// edge of the band.
inline constexpr qreal c_documentMargin = 2;

// Width of one cell border, as handed to QTextTableFormat::setBorder() in
// TablePreviewDocument::build().
inline constexpr qreal c_cellBorder = 1;

// Whether neighbouring cells SHARE one border line rather than each drawing
// its own. Mirrors the QT_VERSION guard around setBorderCollapse() in build();
// with collapsing off, every interior boundary costs two borders instead of
// one, which the size estimate has to account for or it under-reserves the
// band of every table.
inline constexpr bool c_bordersCollapsed = true;
} // namespace table
} // namespace vte

#endif

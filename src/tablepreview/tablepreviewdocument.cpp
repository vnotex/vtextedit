#include "tablepreviewdocument.h"

#include <QAbstractTextDocumentLayout>
#include <QClipboard>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMimeData>
#include <QPainter>
#include <QPalette>
#include <QSet>
#include <QTextBlock>
#include <QTextDocument>
#include <QTextFragment>
#include <QTextTable>
#include <QtMath>

#include <algorithm>
#include <markdowneditor/previewlogging.h>
#include <markdowneditor/textdocumentlayoutdata.h>
#include <utility>
#include <vtextedit/theme.h>

using namespace vte;
using namespace vte::table;

namespace {
// See tablePreviewCellsBuilt(). A plain int, not an atomic: every table sheet
// is built on the GUI thread, and a diagnostics counter is not worth an
// ordering guarantee it could never observe.
quint64 s_tablePreviewCellsBuilt = 0;
} // namespace

quint64 vte::tablePreviewCellsBuilt() { return s_tablePreviewCellsBuilt; }

void vte::resetTablePreviewCellsBuilt() { s_tablePreviewCellsBuilt = 0; }

// ---------------------------------------------------------------------------
// TablePreviewDocument
// ---------------------------------------------------------------------------

// See the header for how these were measured.
const int TablePreviewDocument::c_maxCells = TableGrid::c_maxCells;

const int TablePreviewDocument::c_maxColumns = TableGrid::c_maxColumns;

int TablePreviewDocument::normalizedColumnCount(const TablePreview &p_table) {
  return MarkdownTablePreviewAdapter::normalizedColumnCount(p_table);
}

qint64 TablePreviewDocument::normalizedCellCount(const TablePreview &p_table) {
  return static_cast<qint64>(normalizedColumnCount(p_table)) *
         static_cast<qint64>(qMax(p_table.cells().size(), p_table.gridRowCount()));
}

bool TablePreviewDocument::isWithinLimits(const TablePreview &p_table) {
  return normalizedColumnCount(p_table) <= c_maxColumns &&
         normalizedCellCount(p_table) <= c_maxCells;
}

TablePreviewDocument::TablePreviewDocument()
    : m_resourceMgr(new DocumentResourceMgr()), m_doc(new QTextDocument()) {
  // The sheet's undo granularity is one whole-table replacement on the
  // editor's own stack, so the inner document must not accumulate a second,
  // invisible one.
  m_doc->setUndoRedoEnabled(false);
  m_doc->setDocumentMargin(c_documentMargin);

  QTextOption option = m_doc->defaultTextOption();
  // WordWrap alone cannot break an unbroken token and would leave a long URL
  // or identifier overflowing its column, which with no horizontal scrolling
  // means unreachable.
  option.setWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
  m_doc->setDefaultTextOption(option);

  m_layout = new TextDocumentLayout(m_doc.data(), m_resourceMgr.data());
  m_doc->setDocumentLayout(m_layout);
  m_layout->setTableModeEnabled(true);
  m_layout->setPreviewEnabled(true);
}

TablePreviewDocument::~TablePreviewDocument() = default;

QTextDocument *TablePreviewDocument::document() const { return m_doc.data(); }

QTextTable *TablePreviewDocument::table() const { return m_table; }

int TablePreviewDocument::rowCount() const { return m_rowCount; }

int TablePreviewDocument::columnCount() const { return m_columnCount; }

Qt::Alignment TablePreviewDocument::blockAlignment(int p_column) const {
  switch (m_alignments.value(p_column, PreviewTableAlignment::None)) {
  case PreviewTableAlignment::Center:
    return Qt::AlignHCenter;
  case PreviewTableAlignment::Right:
    return Qt::AlignRight;
  default:
    return Qt::AlignLeft;
  }
}

void TablePreviewDocument::setTable(const QSharedPointer<const TablePreview> &p_table) {
  if (hasAdapter()) {
    m_adapter.clear();
    m_cellHighlightCache.clear();
  }
  build(m_markdown.bind(p_table));
}

void TablePreviewDocument::setAdapter(const QSharedPointer<TablePreviewAdapter> &p_adapter,
                                      const TableGrid *p_restore) {
  m_adapter = p_adapter;
  m_markdown = MarkdownTablePreviewAdapter();
  m_cellHighlightCache.clear();
  if (!p_adapter) {
    build({});
    return;
  }
  const auto &source = p_restore ? *p_restore : p_adapter->grid();
  const auto rows = source.m_cells.size();
  const auto columns = rows ? source.m_cells.first().size() : 0;
  if (columns <= 0 || columns > c_maxColumns || rows > c_maxCells / columns ||
      source.m_headerRows < 0 || source.m_headerRows > rows) {
    build({});
    return;
  }
  build(source);
}

void TablePreviewDocument::updateAdapter(const QSharedPointer<TablePreviewAdapter> &p_adapter) {
  if (!hasAdapter() || !p_adapter) {
    return;
  }
  m_adapter = p_adapter;
  m_cellHighlightCache.clear();
  m_syntaxStylesDirty = true;
  const auto &source = p_adapter->grid();
  if (m_rowCount > 0 && source.m_cells.size() == m_rowCount &&
      source.m_cells.first().size() == m_columnCount) {
    m_cellMeta = source.m_tags;
    m_columnTags = source.m_columnTags;
  }
}

void TablePreviewDocument::build(const TableGrid &p_grid) {
  m_table = nullptr;
  clearInlinePreviews();
  if (m_layout) {
    m_layout->setConcealment({});
    m_layout->setTableCellLineBreaks({});
  }
  m_doc->clear();
  // clear() rebuilds the document, which restores the default undo behavior.
  m_doc->setUndoRedoEnabled(false);
  m_rowCount = p_grid.m_cells.size();
  m_columnCount = m_rowCount ? p_grid.m_cells.first().size() : 0;
  m_headerRows = p_grid.m_headerRows;
  m_alignments = p_grid.m_alignments;
  m_cellMeta = p_grid.m_tags;
  m_columnTags = p_grid.m_columnTags;

  if (m_rowCount <= 0 || m_columnCount <= 0) {
    m_cellHighlightCache.clear();
    return;
  }

  QTextTableFormat format;
  // The band is the sheet's whole width, and the column widths are owned by
  // Qt: every column is a VariableLength constraint, so the layout shares the
  // width out by content instead of the retired proportional-compression pass.
  format.setWidth(QTextLength(QTextLength::PercentageLength, 100));
  format.setColumnWidthConstraints(
      QVector<QTextLength>(m_columnCount, QTextLength(QTextLength::VariableLength, 0)));
  format.setCellPadding(c_cellPadding);
  format.setCellSpacing(0);
  format.setBorder(c_cellBorder);
  format.setBorderStyle(QTextFrameFormat::BorderStyle_Solid);
  format.setHeaderRowCount(m_headerRows);
#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0)
  // One shared line between neighbouring cells rather than two abutting ones.
  // c_bordersCollapsed mirrors this guard for the size estimator; keep the two
  // in step.
  format.setBorderCollapse(true);
#endif

  QTextCursor cursor(m_doc.data());
  // One edit block for the whole build: QTextDocumentLayout relayouts the
  // frame an edit lands in, and the frame here is the table.
  cursor.beginEditBlock();
  m_table = cursor.insertTable(m_rowCount, m_columnCount, format);
  if (!m_table) {
    cursor.endEditBlock();
    return;
  }

  // Diagnostics only: the grid this build just paid for. Counted here rather
  // than at the per-cell writes below so a merged span is still charged for
  // every slot it covers - insertTable() allocated them all.
  s_tablePreviewCellsBuilt +=
      static_cast<quint64>(m_rowCount) * static_cast<quint64>(m_columnCount);

  // Every span is applied BEFORE any text is written. QTextTable::mergeCells()
  // concatenates the covered cells' contents, introducing paragraph breaks
  // which hasLineSeparator() rejects; merging an empty grid first sidesteps
  // that entirely, and the origin's text is then written into the merged cell.
  for (int r = 0; r < m_rowCount; ++r) {
    for (int c = 0; c < m_columnCount; ++c) {
      const QPoint span = p_grid.m_spans.at(r).at(c);
      if (span.x() <= 1 && span.y() <= 1) {
        continue;
      }
      m_table->mergeCells(r, c, span.y(), span.x());
    }
  }

  for (int r = 0; r < m_rowCount; ++r) {
    const auto &row = p_grid.m_cells.at(r);
    for (int c = 0; c < m_columnCount; ++c) {
      // A covered slot has no content of its own: cellAt() there returns the
      // ORIGIN's cell, so writing through it would duplicate the origin's text.
      if (!isOrigin(r, c)) {
        continue;
      }

      QTextTableCell cell = m_table->cellAt(r, c);
      if (!cell.isValid()) {
        continue;
      }

      const QString &text = row.at(c);
      if (!text.isEmpty()) {
        cell.firstCursorPosition().insertText(text);
      }
    }
  }

  // A QTextDocument's root frame always ends with a block, so the table is
  // necessarily followed by an empty paragraph. At the editor's font that
  // would add a whole empty line under the sheet and give the caret a resting
  // place outside every cell; shrink it to a single pixel instead. The caret
  // is kept out of it by TablePreviewSheet::clampCursorIntoTable().
  QTextCursor tail(m_doc.data());
  tail.movePosition(QTextCursor::End);
  QTextCharFormat tailChar;
  tailChar.setFontPointSize(1);
  tail.setCharFormat(tailChar);

  QTextBlockFormat tailBlock = tail.blockFormat();
  tailBlock.setTopMargin(0);
  tailBlock.setBottomMargin(0);
  tailBlock.setLineHeight(1, QTextBlockFormat::FixedHeight);
  tail.setBlockFormat(tailBlock);

  noteStructuralChange();
  cursor.endEditBlock();
  refreshCellSyntaxFormats();
  if (previewTableLog().isDebugEnabled()) {
    qCDebug(previewTableLog) << "sheet document built" << "document" << m_doc.data() << "rows"
                             << m_rowCount << "columns" << m_columnCount << "headerRows"
                             << m_headerRows << "adapter" << hasAdapter() << "inlinePreviews"
                             << m_inlinePreviews.size();
  }
}

QString TablePreviewDocument::sourceText(int p_start, int p_end) const {
  if (p_start < 0 || p_end <= p_start || p_end >= m_doc->characterCount()) {
    return QString();
  }
  QTextCursor cursor(m_doc.data());
  cursor.setPosition(p_start);
  cursor.setPosition(p_end, QTextCursor::KeepAnchor);
  return cursor.selectedText();
}

int TablePreviewDocument::sourceOffset(int p_row, int p_column, int p_documentPosition) const {
  if (!isOrigin(p_row, p_column)) {
    return -1;
  }
  const auto cell = m_table->cellAt(p_row, p_column);
  return qBound(cell.firstPosition(), p_documentPosition, cell.lastPosition()) -
         cell.firstPosition();
}

int TablePreviewDocument::documentPosition(int p_row, int p_column, int p_sourceOffset) const {
  if (!isOrigin(p_row, p_column)) {
    return -1;
  }
  const auto cell = m_table->cellAt(p_row, p_column);
  return qBound(cell.firstPosition(), cell.firstPosition() + qMax(0, p_sourceOffset),
                cell.lastPosition());
}
bool TablePreviewDocument::hasInlineElement(const QString &p_source, int p_start, int p_end,
                                            PreviewData::Source p_kind) {
  if (p_start < 0 || p_end <= p_start || p_end > p_source.size()) {
    return false;
  }
  const auto &parsed = cellInlineData(p_source);
  if (p_kind == PreviewData::ImageLink) {
    for (const auto &element : parsed.imageElements) {
      if (element.m_startPos == p_start && element.m_endPos == p_end &&
          !element.m_destination.isEmpty()) {
        return true;
      }
    }
  } else if (p_kind == PreviewData::MathBlock) {
    for (const auto &element : parsed.mathElements) {
      if (element.m_startPos == p_start && element.m_endPos == p_end) {
        return true;
      }
    }
  }
  return false;
}

bool TablePreviewDocument::validInlinePreview(const InlinePreviewBinding &p_binding) {
  if (p_binding.m_generation != m_inlinePreviewGenerations[p_binding.m_source] ||
      !isOrigin(p_binding.m_row, p_binding.m_column)) {
    return false;
  }
  const auto cell = m_table->cellAt(p_binding.m_row, p_binding.m_column);
  const int first = p_binding.m_start.position();
  const int last = p_binding.m_end.position();
  if (first < cell.firstPosition() || last > cell.lastPosition() || last <= first) {
    return false;
  }
  const QString source = sourceText(cell.firstPosition(), cell.lastPosition());
  const int start = sourceOffset(cell.row(), cell.column(), first);
  const int end = sourceOffset(cell.row(), cell.column(), last);
  return source.mid(start, end - start) == p_binding.m_elementSource &&
         hasInlineElement(source, start, end, p_binding.m_source);
}

void TablePreviewDocument::retireInlinePreview(int p_index, OrderedIntSet *p_dirtyBlocks) {
  auto &binding = m_inlinePreviews[p_index];
  if (p_dirtyBlocks && !binding.m_start.isNull()) {
    const QTextBlock block = binding.m_start.block();
    if (block.isValid()) {
      p_dirtyBlocks->insert(block.blockNumber(), QMapDummyValue());
    }
  }
  m_resourceMgr->removeImage(binding.resourceName());
  m_doc->addResource(QTextDocument::ImageResource, QUrl(binding.resourceName()), QVariant());
  m_freeInlinePreviewSlots.append(binding.m_slot);
  m_inlinePreviews.removeAt(p_index);
}

void TablePreviewDocument::clearInlinePreviews(PreviewData::Source p_source) {
  OrderedIntSet dirtyBlocks;
  for (int source = 0; source < PreviewData::MaxSource; ++source) {
    if (p_source == PreviewData::MaxSource || source == p_source) {
      ++m_inlinePreviewGenerations[source];
    }
  }
  for (int i = m_inlinePreviews.size() - 1; i >= 0; --i) {
    if (p_source == PreviewData::MaxSource || m_inlinePreviews.at(i).m_source == p_source) {
      retireInlinePreview(i, &dirtyBlocks);
    }
  }
  if (p_source == PreviewData::MaxSource && m_doc) {
    for (QTextBlock b = m_doc->begin(); b.isValid(); b = b.next()) {
      m_previewBlocks.insert(b.blockNumber());
    }
  }
  syncInlinePreviewBlocks(dirtyBlocks);
}

void TablePreviewDocument::noteStructuralChange() {
  clearInlinePreviews();
  ++m_structureGeneration;
}

void TablePreviewDocument::updateInlinePreviewResource(const InlinePreviewBinding &p_binding) {
  QPixmap image = p_binding.m_image;
  if (qAlpha(p_binding.m_backgroundColor) != 0) {
    QPixmap variant(image.size());
    variant.setDevicePixelRatio(image.devicePixelRatio());
    variant.fill(QColor::fromRgba(p_binding.m_backgroundColor));
    QPainter painter(&variant);
    painter.drawPixmap(QPointF(0, 0), image);
    painter.end();
    image = variant;
  }
  m_resourceMgr->addImage(p_binding.resourceName(), image);
  m_doc->addResource(QTextDocument::ImageResource, QUrl(p_binding.resourceName()), image);
}

void TablePreviewDocument::syncInlinePreviewBlocks(const OrderedIntSet &p_extraDirtyBlocks) {
  ++m_previewTimeStamp;
  OrderedIntSet dirtyBlocks = p_extraDirtyBlocks;
  QSet<int> activeBlocks;

  if (m_table && isIntact()) {
    for (const auto &binding : m_inlinePreviews) {
      if (!isOrigin(binding.m_row, binding.m_column)) {
        continue;
      }
      const auto cell = m_table->cellAt(binding.m_row, binding.m_column);
      const QTextBlock block = cell.firstCursorPosition().block();
      if (!block.isValid()) {
        continue;
      }
      const int bn = block.blockNumber();
      const int startInBlock = binding.m_start.position() - block.position();
      const int endInBlock = binding.m_end.position() - block.position();
      if (startInBlock < 0 || endInBlock <= startInBlock || endInBlock > block.length() - 1) {
        continue;
      }
      const qreal border = c_bordersCollapsed ? c_cellBorder : 2 * c_cellBorder;
      const qreal docWidth = m_doc->textWidth() > 0 ? m_doc->textWidth() : 600.0;
      const qreal contentWidth = docWidth - 2 * m_doc->documentMargin();
      const qreal cap =
          qMax<qreal>(1.0, contentWidth / qMax(1, m_columnCount) - 2 * c_cellPadding - 2 * border);
      const qreal scale = binding.m_logicalSize.width() > 0
                              ? qMin<qreal>(1.0, cap / binding.m_logicalSize.width())
                              : 1.0;
      const QSize fittedSize(qMax(1, qRound(binding.m_logicalSize.width() * scale)),
                             qMax(1, qRound(binding.m_logicalSize.height() * scale)));
      activeBlocks.insert(bn);
      auto data = BlockPreviewData::get(block);
      auto *preview =
          new PreviewData(binding.m_source, m_previewTimeStamp, startInBlock, endInBlock, 0, true,
                          binding.resourceName(), fittedSize, binding.m_backgroundColor);
      if (!data->insert(preview)) {
        dirtyBlocks.insert(bn, QMapDummyValue());
      }
    }
  }

  const QSet<int> checkBlocks = m_previewBlocks | activeBlocks;
  for (int bn : checkBlocks) {
    const QTextBlock block = m_doc->findBlockByNumber(bn);
    if (!block.isValid()) {
      continue;
    }
    auto data = BlockPreviewData::get(block);
    const bool removedImg = data->clearObsoletePreview(m_previewTimeStamp, PreviewData::ImageLink);
    const bool removedMath = data->clearObsoletePreview(m_previewTimeStamp, PreviewData::MathBlock);
    if (removedImg || removedMath) {
      dirtyBlocks.insert(bn, QMapDummyValue());
    }
  }
  m_previewBlocks = activeBlocks;

  if (m_layout && !dirtyBlocks.isEmpty()) {
    m_layout->relayout(dirtyBlocks);
  }
}

void TablePreviewDocument::refreshInlinePreviewSizes() {
  if (!m_inlinePreviews.isEmpty()) {
    syncInlinePreviewBlocks();
  }
}

bool TablePreviewDocument::findInlinePreview(int p_row, int p_column, int p_startOffset,
                                             int p_endOffset, PreviewData::Source p_source,
                                             QPixmap *p_image, QSize *p_logicalSize,
                                             QRgb *p_backgroundColor) const {
  if (!m_table || !isIntact() || !isOrigin(p_row, p_column) || p_startOffset < 0 ||
      p_endOffset <= p_startOffset) {
    return false;
  }
  for (const auto &binding : m_inlinePreviews) {
    if (binding.m_source != p_source || binding.m_row != p_row || binding.m_column != p_column ||
        binding.m_image.isNull()) {
      continue;
    }
    const int boundStart =
        sourceOffset(binding.m_row, binding.m_column, binding.m_start.position());
    const int boundEnd = sourceOffset(binding.m_row, binding.m_column, binding.m_end.position());
    if (boundStart == p_startOffset && boundEnd == p_endOffset) {
      if (p_image) {
        *p_image = binding.m_image;
      }
      if (p_logicalSize) {
        *p_logicalSize = binding.m_logicalSize;
      }
      if (p_backgroundColor) {
        *p_backgroundColor = binding.m_backgroundColor;
      }
      return true;
    }
  }
  return false;
}

int TablePreviewDocument::inlineImagePositionAt(const QPointF &p_docPos) const {
  if (!m_table || !isIntact() || m_inlinePreviews.isEmpty()) {
    return -1;
  }
  for (const auto &binding : m_inlinePreviews) {
    if (binding.m_source != PreviewData::ImageLink || binding.m_image.isNull() ||
        !isOrigin(binding.m_row, binding.m_column) || binding.m_start.isNull()) {
      continue;
    }
    const QTextBlock block =
        m_table->cellAt(binding.m_row, binding.m_column).firstCursorPosition().block();
    if (!block.isValid()) {
      continue;
    }
    const auto data = BlockLayoutData::get(block);
    if (!data || data->m_images.isEmpty()) {
      continue;
    }
    const QPointF localPos = p_docPos - data->origin();
    const QString name = binding.resourceName();
    for (const auto &img : data->m_images) {
      if (img.m_name == name && img.m_rect.contains(localPos)) {
        return binding.m_start.position();
      }
    }
  }
  return -1;
}

bool TablePreviewDocument::supportsInlinePreviews() const {
  return isIntact() &&
         (hasAdapter() || (syntax() == PreviewTableSyntax::Markdown && !hasMergedCells()));
}

void TablePreviewDocument::revalidateInlinePreviews() {
  if (!supportsInlinePreviews()) {
    clearInlinePreviews();
    return;
  }
  OrderedIntSet dirtyBlocks;
  for (int i = m_inlinePreviews.size() - 1; i >= 0; --i) {
    if (!validInlinePreview(m_inlinePreviews.at(i))) {
      retireInlinePreview(i, &dirtyBlocks);
    }
  }
  syncInlinePreviewBlocks(dirtyBlocks);
}

void TablePreviewDocument::setInlinePreviews(PreviewData::Source p_source,
                                             const QVector<TableCellInlinePreview> &p_previews) {
  if (p_source != PreviewData::ImageLink && p_source != PreviewData::MathBlock) {
    return;
  }
  if (p_previews.isEmpty()) {
    clearInlinePreviews(p_source);
    return;
  }
  if (!supportsInlinePreviews()) {
    clearInlinePreviews();
    return;
  }
  InlinePreviewGuard presentation(this);
  for (int i = m_inlinePreviews.size() - 1; i >= 0; --i) {
    if (!validInlinePreview(m_inlinePreviews.at(i))) {
      retireInlinePreview(i);
    }
  }
  struct CanonicalCell {
    QString m_source;
    QString m_published;
    QVector<int> m_offsets;
    int m_first = 0;
    int m_last = 0;
    bool m_matchesPublication = false;
    QStringView published() const {
      return QStringView(m_published).mid(m_first, m_last - m_first);
    }
    int sourceOffset(int p_offset) const {
      return m_offsets.isEmpty() ? m_first + p_offset : m_offsets.at(m_first + p_offset);
    }
  };
  QHash<int, CanonicalCell> cells;
  auto canonicalCell = [&](int p_row, int p_column) -> CanonicalCell & {
    const int key = p_row * m_columnCount + p_column;
    auto it = cells.find(key);
    if (it == cells.end()) {
      const auto cell = m_table->cellAt(p_row, p_column);
      CanonicalCell data;
      data.m_source = sourceText(cell.firstPosition(), cell.lastPosition());
      // Pipe syntax publishes escaped text; a native adapter publishes the
      // trimmed cell unchanged, so no extra character map is needed.
      data.m_published = hasAdapter()
                             ? data.m_source
                             : TablePreviewSerializer::escapeCell(data.m_source, &data.m_offsets);
      data.m_last = data.m_published.size();
      while (data.m_first < data.m_last && data.m_published.at(data.m_first).isSpace()) {
        ++data.m_first;
      }
      while (data.m_last > data.m_first && data.m_published.at(data.m_last - 1).isSpace()) {
        --data.m_last;
      }
      it = cells.insert(key, std::move(data));
    }
    return it.value();
  };
  QSet<int> retainedSlots;
  bool repaint = false;
  for (const auto &preview : p_previews) {
    if (preview.m_source != p_source || !isOrigin(preview.m_row, preview.m_column)) {
      continue;
    }
    auto &cell = canonicalCell(preview.m_row, preview.m_column);
    if (cell.published() != preview.m_sourceCell) {
      continue;
    }
    cell.m_matchesPublication = true;
    if (preview.m_start < 0 || preview.m_end <= preview.m_start ||
        preview.m_end > preview.m_sourceCell.size() || preview.m_image.isNull() ||
        preview.m_logicalSize.width() <= 0 || preview.m_logicalSize.height() <= 0 ||
        preview.m_sourceCell.mid(preview.m_start, preview.m_end - preview.m_start) !=
            preview.m_elementSource) {
      continue;
    }
    const int start = cell.sourceOffset(preview.m_start);
    const int end = cell.sourceOffset(preview.m_end);
    if (!hasInlineElement(cell.m_source, start, end, p_source)) {
      continue;
    }
    const QString spelling = cell.m_source.mid(start, end - start);
    int matching = -1;
    bool overlap = false;
    for (int i = 0; i < m_inlinePreviews.size(); ++i) {
      const auto &binding = m_inlinePreviews.at(i);
      if (binding.m_row != preview.m_row || binding.m_column != preview.m_column) {
        continue;
      }
      const int boundStart =
          sourceOffset(binding.m_row, binding.m_column, binding.m_start.position());
      const int boundEnd = sourceOffset(binding.m_row, binding.m_column, binding.m_end.position());
      if (boundStart == start && boundEnd == end && binding.m_source == p_source &&
          binding.m_elementSource == spelling) {
        matching = i;
      } else if (boundStart < end && start < boundEnd) {
        overlap = true;
      }
    }
    if (overlap) {
      continue;
    }
    if (matching < 0) {
      InlinePreviewBinding binding;
      binding.m_row = preview.m_row;
      binding.m_column = preview.m_column;
      binding.m_start = QTextCursor(m_doc.data());
      binding.m_start.setPosition(documentPosition(preview.m_row, preview.m_column, start));
      binding.m_start.setKeepPositionOnInsert(false);
      binding.m_end = QTextCursor(m_doc.data());
      binding.m_end.setPosition(documentPosition(preview.m_row, preview.m_column, end));
      binding.m_end.setKeepPositionOnInsert(true);
      binding.m_elementSource = spelling;
      binding.m_source = p_source;
      binding.m_generation = m_inlinePreviewGenerations[p_source];
      binding.m_slot = m_freeInlinePreviewSlots.isEmpty() ? m_nextInlinePreviewSlot++
                                                          : m_freeInlinePreviewSlots.takeLast();
      matching = m_inlinePreviews.size();
      m_inlinePreviews.append(std::move(binding));
    }
    auto &binding = m_inlinePreviews[matching];
    retainedSlots.insert(binding.m_slot);
    const bool resourceChanged = binding.m_image.cacheKey() != preview.m_image.cacheKey() ||
                                 binding.m_backgroundColor != preview.m_backgroundColor;
    binding.m_sourceCell = preview.m_sourceCell;
    binding.m_image = preview.m_image;
    binding.m_logicalSize = preview.m_logicalSize;
    binding.m_backgroundColor = preview.m_backgroundColor;
    if (resourceChanged) {
      updateInlinePreviewResource(binding);
      repaint = true;
    }
  }
  for (int i = m_inlinePreviews.size() - 1; i >= 0; --i) {
    const auto &binding = m_inlinePreviews.at(i);
    if (binding.m_source != p_source || retainedSlots.contains(binding.m_slot)) {
      continue;
    }
    const auto &cell = canonicalCell(binding.m_row, binding.m_column);
    // An unmatched pristine cell is authoritative. A dirty cell retains only
    // its already validated live binding; stale offsets are never relocated.
    if (cell.m_matchesPublication || cell.published() == binding.m_sourceCell) {
      retireInlinePreview(i);
    }
  }
  revalidateInlinePreviews();
  if (repaint) {
    m_doc->documentLayout()->update();
  }
}

QVector<QVector<QString>> TablePreviewDocument::cells() const { return projectCells(nullptr); }

TableGrid TablePreviewDocument::grid() const {
  TableGrid result;
  if (!m_table || !isIntact()) {
    return result;
  }
  result.m_cells = projectCells(&result.m_spans);
  result.m_tags = m_cellMeta;
  result.m_columnTags = m_columnTags;
  result.m_alignments = m_alignments;
  result.m_headerRows = m_headerRows;
  if (hasAdapter()) {
    const auto &binding = m_adapter->grid();
    result.m_editable = binding.m_editable;
    result.m_structural = binding.m_structural;
    result.m_alignment = binding.m_alignment;
    result.m_deletable = binding.m_deletable;
  } else {
    result.m_editable = result.m_structural = result.m_alignment = result.m_deletable = true;
  }
  return result;
}

QVector<QVector<QString>>
TablePreviewDocument::projectCells(QVector<QVector<QPoint>> *p_spans) const {
  QVector<QVector<QString>> matrix;
  if (!m_table) {
    return matrix;
  }

  const int rows = m_table->rows();
  const int columns = m_table->columns();
  matrix.reserve(rows);
  if (p_spans) {
    p_spans->resize(rows);
  }

  for (int r = 0; r < rows; ++r) {
    QVector<QString> row(columns);
    if (p_spans) {
      (*p_spans)[r].resize(columns);
    }
    for (int c = 0; c < columns; ++c) {
      // The grid projected row-major: the origin's text at its origin slot and
      // an EMPTY string at every covered slot. cellAt() on a covered slot
      // returns the ORIGIN's cell, so reading through it would repeat the
      // origin's text once per slot it covers.
      const QTextTableCell cell = m_table->cellAt(r, c);
      if (!cell.isValid() || cell.row() != r || cell.column() != c) {
        continue;
      }
      row[c] = sourceText(cell.firstPosition(), cell.lastPosition());
      if (p_spans) {
        (*p_spans)[r][c] = QPoint(cell.columnSpan(), cell.rowSpan());
      }
    }

    matrix.append(std::move(row));
  }

  return matrix;
}

PreviewTableSyntax TablePreviewDocument::syntax() const { return m_markdown.syntax(); }

bool TablePreviewDocument::isMarkdownBacked() const {
  return !hasAdapter() && m_markdown.isMarkdownBacked();
}

bool TablePreviewDocument::hasHeaderRow() const { return m_headerRows > 0; }

bool TablePreviewDocument::isOrigin(int p_row, int p_column) const {
  if (!m_table || p_row < 0 || p_column < 0 || p_row >= m_table->rows() ||
      p_column >= m_table->columns()) {
    return false;
  }

  const QTextTableCell cell = m_table->cellAt(p_row, p_column);
  // QTextTableCell::row()/column() report the ORIGIN's coordinates for every
  // covered slot, which is exactly what makes this test work -- and exactly why
  // they can never answer "which half of a colspan is this".
  return cell.isValid() && cell.row() == p_row && cell.column() == p_column;
}

int TablePreviewDocument::rowSpanAt(int p_row, int p_column) const {
  if (!m_table) {
    return 1;
  }
  const QTextTableCell cell = m_table->cellAt(p_row, p_column);
  return cell.isValid() ? qMax(1, cell.rowSpan()) : 1;
}

int TablePreviewDocument::colSpanAt(int p_row, int p_column) const {
  if (!m_table) {
    return 1;
  }
  const QTextTableCell cell = m_table->cellAt(p_row, p_column);
  return cell.isValid() ? qMax(1, cell.columnSpan()) : 1;
}

bool TablePreviewDocument::hasMergedCells() const {
  if (!m_table) {
    return false;
  }
  for (int r = 0; r < m_rowCount; ++r) {
    for (int c = 0; c < m_columnCount; ++c) {
      if (isOrigin(r, c) && (rowSpanAt(r, c) > 1 || colSpanAt(r, c) > 1)) {
        return true;
      }
    }
  }
  return false;
}

bool TablePreviewDocument::isColumnSpanned(int p_column) const {
  if (!m_table || p_column < 0 || p_column >= m_columnCount) {
    return false;
  }
  for (int r = 0; r < m_rowCount; ++r) {
    const QTextTableCell cell = m_table->cellAt(r, p_column);
    if (cell.isValid() && cell.columnSpan() > 1) {
      return true;
    }
  }
  return false;
}

bool TablePreviewDocument::isRoundTrippable() const {
  if (!m_table || !isIntact()) {
    return false;
  }
  return hasAdapter() ? m_adapter->grid().m_editable : m_markdown.isRoundTrippable(*this);
}

bool TablePreviewDocument::hasValidGrid() const {
  if (!m_table || m_columnCount <= 0 || m_cellMeta.size() != m_rowCount) {
    return false;
  }
  for (int r = 0; r < m_rowCount; ++r) {
    if (m_cellMeta.at(r).size() != m_columnCount) {
      return false;
    }
    for (int c = 0; c < m_columnCount; ++c) {
      // Every slot must resolve to an origin whose whole box is in the grid.
      const auto cell = m_table->cellAt(r, c);
      if (!cell.isValid() || cell.row() < 0 || cell.column() < 0 ||
          cell.row() + qMax(1, cell.rowSpan()) > m_rowCount ||
          cell.column() + qMax(1, cell.columnSpan()) > m_columnCount) {
        return false;
      }
    }
  }
  return true;
}

bool TablePreviewDocument::isIntact() const {
  if (m_rowCount <= 0 || m_columnCount <= 0) {
    // Nothing was ever built, so nothing can have been taken apart.
    return true;
  }

  if (!m_doc || !m_doc->rootFrame()) {
    return false;
  }

  // Deliberately re-resolved instead of compared against m_table: that pointer
  // is what dangles in exactly the case this detects. The document only ever
  // holds the one table this object built, so "a table is still there" is the
  // whole question.
  for (auto frame : m_doc->rootFrame()->childFrames()) {
    if (qobject_cast<QTextTable *>(frame)) {
      return true;
    }
  }

  return false;
}

QString TablePreviewDocument::serializedSource(bool p_align) const {
  if (!hasAdapter()) {
    return toMarkdown(p_align);
  }
  return isRoundTrippable() ? m_adapter->serialize(grid()) : QString();
}

QString TablePreviewDocument::clipboardSource(bool p_align) const {
  return hasAdapter() ? m_adapter->copySource(grid()) : toStandaloneMarkdown(p_align);
}

QString TablePreviewDocument::toMarkdown(bool p_align) const {
  return !hasAdapter() && isIntact() ? m_markdown.serialize(*this, p_align, m_parseOptions)
                                     : QString();
}

QString TablePreviewDocument::toStandaloneMarkdown(bool p_align) const {
  return !hasAdapter() && isIntact() ? m_markdown.copySource(*this, p_align, m_parseOptions)
                                     : QString();
}

QString TablePreviewDocument::toHtml() const {
  if (!isIntact()) {
    return {};
  }
  return hasAdapter() ? m_adapter->copyHtml(grid()) : m_markdown.copyHtml(*this, m_parseOptions);
}

QTextCharFormat TablePreviewDocument::baselineCellFormat(int p_row) const {
  QTextCharFormat format;
  if (p_row >= 0 && p_row < m_headerRows) {
    format = m_headerFormat;
    // Cell backgrounds belong on the QTextTableCell box so the entire padded
    // cell paints uniformly without colliding with inline syntax backgrounds.
    format.clearBackground();
    if (!format.hasProperty(QTextFormat::FontWeight)) {
      // Default to bold when the theme leaves weight unspecified.
      format.setFontWeight(QFont::Bold);
    }
  }

  return format;
}

QTextCharFormat TablePreviewDocument::cellBoxFormat(int p_row) const {
  QTextCharFormat format = baselineCellFormat(p_row);
  if (p_row >= 0 && p_row < m_headerRows &&
      m_headerFormat.hasProperty(QTextFormat::BackgroundBrush)) {
    format.setBackground(m_headerFormat.background());
  }
  return format;
}

void TablePreviewDocument::applyCellFormat(int p_row, int p_column) {
  if (!m_table) {
    return;
  }

  QTextTableCell cell = m_table->cellAt(p_row, p_column);
  if (!cell.isValid()) {
    return;
  }

  QTextCursor cursor = cell.firstCursorPosition();
  cursor.setPosition(cell.lastCursorPosition().position(), QTextCursor::KeepAnchor);

  QTextBlockFormat blockFormat = cursor.blockFormat();
  blockFormat.setAlignment(blockAlignment(p_column));
  cursor.setBlockFormat(blockFormat);

  // The first block's marker also owns the cell's spans. Qt's cell setter
  // preserves them; setBlockCharFormat() would reset them to 1x1.
  cell.setFormat(cellBoxFormat(p_row));

  if (p_row >= m_headerRows) {
    return;
  }

  // The header style is a character format, not Markdown/AsciiDoc source:
  // a cell holds its raw source. Both halves are needed - the block's char
  // format so an empty cell inherits the style once typed into, and the merge
  // so text which is already there is restyled.
  const QTextCharFormat headerFormat = baselineCellFormat(p_row);
  cursor.mergeBlockCharFormat(headerFormat);
  applySourceCharFormat(cell.firstPosition(), cell.lastPosition(), headerFormat, true);
}

void TablePreviewDocument::setSyntaxStyles(const QVector<QTextCharFormat> &p_styles,
                                           int p_parseOptions) {
  if (m_parseOptions != p_parseOptions) {
    m_parseOptions = p_parseOptions;
    m_cellHighlightCache.clear();
    m_syntaxStylesDirty = true;
  }
  if (m_syntaxStyles != p_styles) {
    m_syntaxStyles = p_styles;
    if (!hasAdapter()) {
      for (auto &entry : m_cellHighlightCache) {
        entry.m_syntax.m_formats = entry.m_highlights.resolve(m_syntaxStyles);
      }
    }
    m_syntaxStylesDirty = true;
  }
}

bool TablePreviewDocument::setHeaderFormat(const QTextCharFormat &p_format) {
  if (m_headerFormat == p_format) {
    return false;
  }
  m_headerFormat = p_format;
  m_syntaxStylesDirty = true;
  return true;
}

void TablePreviewDocument::applyCellFormats() {
  if (!m_table) {
    return;
  }

  const int rows = m_table->rows();
  const int columns = m_table->columns();
  for (int r = 0; r < rows; ++r) {
    for (int c = 0; c < columns; ++c) {
      // Origins only. applyCellFormat() on a covered slot resolves to the
      // ORIGIN's cell but takes the COVERED slot's column alignment, so a
      // spanning cell would end up with whichever covered column was written
      // last.
      if (!isOrigin(r, c)) {
        continue;
      }
      applyCellFormat(r, c);
    }
  }
}

void TablePreviewDocument::applyCellSyntaxFormats(int p_row, int p_column,
                                                  const QVector<PreviewFormatRun> &p_runs) {
  if (!m_table || p_runs.isEmpty()) {
    return;
  }

  const QTextTableCell cell = m_table->cellAt(p_row, p_column);
  if (!cell.isValid()) {
    return;
  }

  const int textLength = sourceOffset(p_row, p_column, cell.lastPosition());
  for (const auto &run : p_runs) {
    if (run.m_start < 0 || run.m_length <= 0 || run.m_start > textLength ||
        run.m_length > textLength - run.m_start) {
      continue;
    }
    applySourceCharFormat(documentPosition(p_row, p_column, run.m_start),
                          documentPosition(p_row, p_column, run.m_start + run.m_length),
                          run.m_format, true);
  }
}

void TablePreviewDocument::applySourceCharFormat(int p_start, int p_end,
                                                 const QTextCharFormat &p_format, bool p_merge) {
  if (p_start < 0 || p_end <= p_start || p_end >= m_doc->characterCount()) {
    return;
  }
  InlinePreviewGuard presentation(this);
  QTextCursor cursor(m_doc.data());
  cursor.setPosition(p_start);
  cursor.setPosition(p_end, QTextCursor::KeepAnchor);
  if (p_merge) {
    cursor.mergeCharFormat(p_format);
  } else {
    cursor.setCharFormat(p_format);
  }
}

const TableCellSyntax &TablePreviewDocument::cellInlineData(const QString &p_source) {
  bool newText = false;
  return cachedSyntax(p_source, newText);
}

const TableCellSyntax &TablePreviewDocument::cachedSyntax(const QString &p_source,
                                                          bool &p_newText) {
  auto it = m_cellHighlightCache.find(p_source);
  p_newText = it == m_cellHighlightCache.end();
  if (p_newText) {
    CellHighlightCacheEntry entry;
    const bool collectConceal = !hasAdapter() && !m_concealRules.isEmpty() &&
                                (syntax() == PreviewTableSyntax::Markdown || isMarkdownBacked());
    entry.m_syntax = hasAdapter() ? m_adapter->syntax(p_source)
                                  : entry.m_highlights.parse(p_source, m_parseOptions,
                                                             m_syntaxStyles, collectConceal);
    it = m_cellHighlightCache.insert(p_source, std::move(entry));
  }
  it->m_syntax.m_used = true;
  return it->m_syntax;
}

void TablePreviewDocument::setConcealRules(const MarkdownConcealRules &p_rules,
                                           const QTextCharFormat &p_compactFormat) {
  const bool hadRules = !m_concealRules.isEmpty();
  const bool hasRules = !p_rules.isEmpty();
  if (m_concealRules == p_rules && m_concealedFormat == p_compactFormat) {
    return;
  }
  m_concealRules = p_rules;
  m_concealedFormat = p_compactFormat;
  if (hadRules != hasRules && !hasAdapter()) {
    m_cellHighlightCache.clear();
    m_syntaxStylesDirty = true;
  }
  if (m_table) {
    refreshCellSyntaxFormats();
  } else if (m_layout) {
    m_layout->setConcealment({});
  }
}

void TablePreviewDocument::updateCellConcealment() {
  if (!m_layout) {
    return;
  }
  if (!m_table || m_concealRules.isEmpty() ||
      (!hasAdapter() && syntax() != PreviewTableSyntax::Markdown && !isMarkdownBacked())) {
    m_layout->setConcealment({});
    return;
  }

  md::ConcealRanges combined;
  struct CellBrRange {
    int m_start = 0;
    int m_end = 0;
  };
  QVector<CellBrRange> lineBreakConceals;
  const int rows = m_table->rows();
  const int columns = m_table->columns();
  for (int r = 0; r < rows; ++r) {
    for (int c = 0; c < columns; ++c) {
      if (!isOrigin(r, c)) {
        continue;
      }
      const QTextTableCell cell = m_table->cellAt(r, c);
      const int start = cell.firstPosition();
      const int end = cell.lastPosition();
      if (end <= start) {
        continue;
      }
      const QString text = sourceText(start, end);
      if (text.isEmpty() || hasLineSeparator(text)) {
        continue;
      }
      bool newText = false;
      const auto &syntax = cachedSyntax(text, newText);
      if (!syntax.m_concealRanges.isEmpty()) {
        for (const auto &el : syntax.m_concealRanges.m_elements) {
          auto translated = el;
          translated.m_startPos += start;
          translated.m_endPos += start;
          translated.m_firstSpan = combined.m_spans.size();
          for (int i = 0; i < el.m_spanCount; ++i) {
            auto span = syntax.m_concealRanges.m_spans.at(el.m_firstSpan + i);
            span.m_startPos += start;
            span.m_endPos += start;
            combined.m_spans.append(span);
          }
          combined.m_elements.append(translated);
        }
      }
      for (const auto &br : syntax.m_lineBreaks) {
        if (br.m_startPos >= 0 && br.m_endPos > br.m_startPos && start + br.m_endPos <= end) {
          lineBreakConceals.append({start + br.m_startPos, start + br.m_endPos});
        }
      }
    }
  }
  auto snapshot = TextDocumentLayout::buildConcealSnapshot(m_doc.data(), combined, m_concealRules,
                                                           m_concealedFormat);
  // Conceal `<br>` tags whenever concealment is active. Reveal on caret
  // (m_keepHidden = false) so users can still inspect and delete the tag, and
  // allow empty display + preserve line height so `<br><br>` keeps a full blank line.
  for (const auto &br : lineBreakConceals) {
    TextDocumentLayout::ConcealGroup group;
    group.m_start = group.m_revealStart = br.m_start;
    group.m_end = group.m_revealEnd = br.m_end;
    group.m_revealAtEnd = true;
    group.m_firstRun = snapshot.m_runs.size();
    group.m_runCount = 1;
    group.m_keepHidden = false;
    group.m_allowEmptyDisplay = true;
    snapshot.m_runs.append({br.m_start, br.m_end, QString(), true});
    snapshot.m_groups.append(group);
  }
  m_layout->setConcealment(snapshot);
}

void TablePreviewDocument::updateCellLineBreaks() {
  if (!m_layout) {
    return;
  }
  const bool markdownCells =
      hasAdapter() || syntax() == PreviewTableSyntax::Markdown || isMarkdownBacked();
  if (!m_table || !markdownCells) {
    m_layout->setTableCellLineBreaks({});
    return;
  }

  QHash<int, QVector<md::ElementRegion>> breaksByBlock;
  const int rows = m_table->rows();
  const int columns = m_table->columns();
  for (int r = 0; r < rows; ++r) {
    for (int c = 0; c < columns; ++c) {
      if (!isOrigin(r, c)) {
        continue;
      }
      const QTextTableCell cell = m_table->cellAt(r, c);
      const int start = cell.firstPosition();
      const int end = cell.lastPosition();
      if (end <= start) {
        continue;
      }
      const QString text = sourceText(start, end);
      if (text.isEmpty() || hasLineSeparator(text) ||
          !text.contains(QLatin1String("<br"), Qt::CaseInsensitive)) {
        continue;
      }
      bool newText = false;
      const auto &cellSyntax = cachedSyntax(text, newText);
      if (cellSyntax.m_lineBreaks.isEmpty()) {
        continue;
      }
      const QTextBlock block = m_doc->findBlock(start);
      if (!block.isValid()) {
        continue;
      }
      const int blockOffset = start - block.position();
      QVector<md::ElementRegion> blockBreaks;
      blockBreaks.reserve(cellSyntax.m_lineBreaks.size());
      for (const auto &br : cellSyntax.m_lineBreaks) {
        if (br.m_startPos >= 0 && br.m_endPos > br.m_startPos && br.m_endPos <= text.size()) {
          blockBreaks.append({blockOffset + br.m_startPos, blockOffset + br.m_endPos});
        }
      }
      if (!blockBreaks.isEmpty()) {
        breaksByBlock.insert(block.blockNumber(), std::move(blockBreaks));
      }
    }
  }
  m_layout->setTableCellLineBreaks(breaksByBlock);
}
bool TablePreviewDocument::refreshCellSyntaxFormats(int p_start, int p_end) {
  if (!m_table) {
    m_cellHighlightCache.clear();
    return false;
  }

  InlinePreviewGuard presentation(this);
  const bool repaintAll = p_start < 0 || p_end < 0 || m_syntaxStylesDirty ||
                          m_highlightedStructureGeneration != structureGeneration();
  const bool highlight =
      hasAdapter() || (!m_syntaxStyles.isEmpty() &&
                       (syntax() == PreviewTableSyntax::Markdown || isMarkdownBacked()));
  for (auto &entry : m_cellHighlightCache) {
    entry.m_syntax.m_used = false;
  }

  QTextCursor edit(m_doc.data());
  bool wroteFormats = false;
  const int rows = m_table->rows();
  const int columns = m_table->columns();
  for (int r = 0; r < rows; ++r) {
    for (int c = 0; c < columns; ++c) {
      if (!isOrigin(r, c)) {
        continue;
      }
      QTextTableCell cell = m_table->cellAt(r, c);
      QTextCursor cursor = cell.firstCursorPosition();
      const int start = cursor.position();
      const int end = cell.lastCursorPosition().position();
      cursor.setPosition(end, QTextCursor::KeepAnchor);
      const QString text = sourceText(start, end);
      const TableCellSyntax *cached = nullptr;
      bool newText = false;
      const bool markdownCells =
          hasAdapter() || syntax() == PreviewTableSyntax::Markdown || isMarkdownBacked();
      const bool mayHaveLineBreak =
          markdownCells && text.contains(QLatin1String("<br"), Qt::CaseInsensitive);
      if ((highlight || !m_inlinePreviews.isEmpty() || mayHaveLineBreak) && !text.isEmpty() &&
          !hasLineSeparator(text)) {
        cached = &cachedSyntax(text, newText);
        if (newText) {
          qCDebug(previewTableLog)
              << "sheet cell highlighted" << "document" << m_doc.data() << "row" << r << "column"
              << c << "characters" << text.size() << "formatRuns" << cached->m_formats.size()
              << "imageElements" << cached->imageElements.size() << "mathElements"
              << cached->mathElements.size();
        }
      }

      if (!repaintAll && !newText && (end < p_start || start > p_end)) {
        continue;
      }
      if (!wroteFormats) {
        edit.beginEditBlock();
        wroteFormats = true;
      }
      const QTextCharFormat baseline = baselineCellFormat(r);
      applySourceCharFormat(start, end, baseline);
      for (QTextBlock block = m_doc->findBlock(start).next();
           block.isValid() && block.position() <= end; block = block.next()) {
        QTextCursor(block).setBlockCharFormat(baseline);
      }
      applyCellFormat(r, c);
      if (cached && (highlight || !m_inlinePreviews.isEmpty())) {
        applyCellSyntaxFormats(r, c, cached->m_formats);
      }
    }
  }

  for (auto it = m_cellHighlightCache.begin(); it != m_cellHighlightCache.end();) {
    if (!it->m_syntax.m_used) {
      it = m_cellHighlightCache.erase(it);
    } else {
      ++it;
    }
  }
  m_highlightedStructureGeneration = structureGeneration();
  m_syntaxStylesDirty = false;
  if (wroteFormats) {
    edit.endEditBlock();
  }
  updateCellLineBreaks();
  updateCellConcealment();
  return wroteFormats;
}

bool TablePreviewDocument::canReshape() const {
  if (!m_table || !hasAdapter()) {
    return m_table != nullptr;
  }
  const auto &binding = m_adapter->grid();
  return binding.m_editable && binding.m_structural;
}

bool TablePreviewDocument::canAlign() const {
  if (!m_table || !hasAdapter()) {
    return m_table != nullptr;
  }
  const auto &binding = m_adapter->grid();
  return binding.m_editable && binding.m_alignment;
}

bool TablePreviewDocument::canAlignColumn(int p_column) const {
  // An HTML span carries just one align attribute. Adapters with native
  // per-column declarations do not have this limitation.
  return canAlign() && p_column >= 0 && p_column < m_columnCount &&
         (hasAdapter() || !isColumnSpanned(p_column));
}

bool TablePreviewDocument::canDeleteTable() const {
  if (!m_table || !hasAdapter()) {
    return m_table != nullptr;
  }
  const auto &binding = m_adapter->grid();
  return binding.m_editable && binding.m_deletable;
}

int TablePreviewDocument::protectedRows() const { return hasAdapter() ? m_headerRows : 1; }

int TablePreviewDocument::minimumRowCount() const {
  if (!hasAdapter()) {
    return 1;
  }
  return qMin(m_rowCount, m_headerRows + 1);
}

bool TablePreviewDocument::canResizeTable() const {
  return canReshape() && m_rowCount > 0 && m_columnCount > 0;
}

bool TablePreviewDocument::canResizeTable(int p_rows, int p_columns) const {
  if (!canResizeTable() || p_rows < minimumRowCount() || p_columns < 1 ||
      p_columns > c_maxColumns) {
    return false;
  }
  return qint64(p_rows) * qint64(p_columns) <= qint64(c_maxCells);
}

bool TablePreviewDocument::canAppendRow() const {
  if (!canReshape() || m_columnCount <= 0 || m_rowCount <= 0) {
    return false;
  }

  // qint64 for the same reason normalizedCellCount() uses it: the product of
  // two ints is what is being bounded here, and it must not be the overflow
  // which decides the answer.
  return qint64(m_rowCount + 1) * qint64(m_columnCount) <= qint64(c_maxCells);
}

bool TablePreviewDocument::appendRow() { return insertRow(m_rowCount); }

bool TablePreviewDocument::canInsertRow() const {
  // Where the row goes does not change the cell count, so this is exactly the
  // append bound.
  return canAppendRow();
}

bool TablePreviewDocument::canInsertColumn() const {
  if (!canReshape() || m_columnCount <= 0 || m_rowCount <= 0) {
    return false;
  }

  if (m_columnCount + 1 > c_maxColumns) {
    return false;
  }

  // qint64 for the same reason canAppendRow() uses it.
  return qint64(m_rowCount) * qint64(m_columnCount + 1) <= qint64(c_maxCells);
}

bool TablePreviewDocument::canDeleteRow(int p_row) const {
  return canReshape() && p_row >= protectedRows() && p_row < m_rowCount &&
         m_rowCount > (hasAdapter() ? m_headerRows + 1 : 1);
}

bool TablePreviewDocument::canDeleteColumn(int p_column) const {
  return canReshape() && p_column >= 0 && p_column < m_columnCount && m_columnCount > 1;
}

bool TablePreviewDocument::canMoveRow(int p_row, int p_delta) const {
  if (!canReshape() || (p_delta != -1 && p_delta != 1)) {
    return false;
  }
  const int target = p_row + p_delta;
  const int minRow = protectedRows();
  if (p_row < minRow || p_row >= m_rowCount || target < minRow || target >= m_rowCount) {
    return false;
  }
  for (int c = 0; c < m_columnCount; ++c) {
    if (rowSpanAt(p_row, c) > 1 || rowSpanAt(target, c) > 1) {
      return false;
    }
  }
  return true;
}

bool TablePreviewDocument::canMoveColumn(int p_column, int p_delta) const {
  if (!canReshape() || (p_delta != -1 && p_delta != 1)) {
    return false;
  }
  const int target = p_column + p_delta;
  if (p_column < 0 || p_column >= m_columnCount || target < 0 || target >= m_columnCount) {
    return false;
  }
  for (int r = 0; r < m_rowCount; ++r) {
    if (colSpanAt(r, p_column) > 1 || colSpanAt(r, target) > 1) {
      return false;
    }
  }
  return true;
}

PreviewTableAlignment TablePreviewDocument::columnAlignment(int p_column) const {
  return m_alignments.value(p_column, PreviewTableAlignment::None);
}

void TablePreviewDocument::rewriteColumnConstraints() {
  if (!m_table) {
    return;
  }

  QTextTableFormat format = m_table->format().toTableFormat();
  format.setColumnWidthConstraints(
      QVector<QTextLength>(m_columnCount, QTextLength(QTextLength::VariableLength, 0)));
  m_table->setFormat(format);
}

QVector<QVector<QString>> TablePreviewDocument::ownerTagGrid() const {
  QVector<QVector<QString>> owner(m_rowCount, QVector<QString>(m_columnCount));
  if (!m_table) {
    return owner;
  }
  for (int r = 0; r < m_rowCount; ++r) {
    for (int c = 0; c < m_columnCount; ++c) {
      const QTextTableCell cell = m_table->cellAt(r, c);
      if (!cell.isValid()) {
        continue;
      }
      owner[r][c] = m_cellMeta.at(cell.row()).at(cell.column());
    }
  }
  return owner;
}

void TablePreviewDocument::remapCellMeta(const QVector<QVector<QString>> &p_ownerTags,
                                         const QVector<int> &p_rowMap,
                                         const QVector<int> &p_columnMap) {
  if (!m_table) {
    return;
  }

  const int rows = m_table->rows();
  const int columns = m_table->columns();
  QVector<QVector<QString>> meta(rows, QVector<QString>(columns));

  for (int r = 0; r < rows; ++r) {
    const int preRow = p_rowMap.value(r, -1);

    for (int c = 0; c < columns; ++c) {
      // Keyed to the LIVE origin, not to the slot: a clipped span keeps the tag
      // of the cell that still owns the slot, wherever its origin moved to.
      if (!isOrigin(r, c)) {
        continue;
      }
      const int preColumn = p_columnMap.value(c, -1);
      if (preRow < 0 || preColumn < 0) {
        // A row or column this sheet inserted, or a slot with no pre-image:
        // generated, so no verbatim tag.
        continue;
      }
      meta[r][c] = p_ownerTags.at(preRow).at(preColumn);
    }
  }

  m_cellMeta = std::move(meta);
}

bool TablePreviewDocument::insertRow(int p_row) {

  // The whole precondition runs before the edit block opens: QTextTable clamps
  // an out-of-range index silently while QVector::insert() asserts on one, and
  // the two diverging is exactly the drift the serializer answers by throwing
  // the edit away. Insertion before a protected header is refused.
  if (p_row < protectedRows() || p_row > m_rowCount || !canInsertRow()) {
    return false;
  }

  // One edit block for the whole insert, as in build(): the row, its prefix
  // and its formats have to reach TablePreviewWidget::handleContentsChanged()
  // as a single change. That slot re-runs isIntact() and rebuilds from source
  // when the table looks gone, so an intermediate state observed halfway
  // through would risk throwing the user's edit away.
  QTextCursor cursor(m_doc.data());
  cursor.beginEditBlock();

  // Captured while the pre-mutation geometry is still live; see remapCellMeta().
  clearInlinePreviews();
  const auto ownerTags = ownerTagGrid();
  const int preRows = m_rowCount;
  const int preColumns = m_columnCount;

  if (p_row == m_rowCount) {
    // Appending is what appendRows() is for; insertRows() at the row count is
    // not the documented way to grow at the bottom.
    m_table->appendRows(1);
  } else {
    m_table->insertRows(p_row, 1);
  }

  if (!hasAdapter()) {
    m_markdown.insertRow(p_row);
  }

  // Derived from the table rather than incremented, exactly as build() derives
  // it, so the cached count cannot drift if the Qt call ever refuses.
  m_rowCount = m_table->rows();

  // The inserted row has no pre-image, so its cells are generated and carry no
  // verbatim tag.
  QVector<int> rowMap(m_rowCount, -1);
  for (int r = 0; r < m_rowCount; ++r) {
    const int pre = r < p_row ? r : r - 1;
    rowMap[r] = (r == p_row || pre < 0 || pre >= preRows) ? -1 : pre;
  }
  QVector<int> columnMap(m_columnCount, -1);
  for (int c = 0; c < m_columnCount && c < preColumns; ++c) {
    columnMap[c] = c;
  }
  remapCellMeta(ownerTags, rowMap, columnMap);

  for (int c = 0; c < m_columnCount; ++c) {
    // A new row carries no per-cell format, so its cells would otherwise be
    // left-aligned regardless of the column's alignment. Origins only: a
    // rowspan reaching into the new row leaves covered slots behind.
    if (!isOrigin(p_row, c)) {
      continue;
    }
    applyCellFormat(p_row, c);
  }

  noteStructuralChange();
  cursor.endEditBlock();
  return true;
}

bool TablePreviewDocument::removeRow(int p_row) {
  if (!canDeleteRow(p_row)) {
    return false;
  }

  QTextCursor cursor(m_doc.data());
  cursor.beginEditBlock();

  clearInlinePreviews();
  const auto ownerTags = ownerTagGrid();
  const int preColumns = m_columnCount;

  m_table->removeRows(p_row, 1);
  if (!hasAdapter()) {
    m_markdown.removeRow(p_row);
  }
  m_rowCount = m_table->rows();

  // An origin whose rowspan is CLIPPED by the removal keeps its tag, even when
  // the row that held its origin coordinates is the one that went: Qt moves the
  // origin down, and the remap follows it through the surviving slots.
  QVector<int> rowMap(m_rowCount, -1);
  for (int r = 0; r < m_rowCount; ++r) {
    rowMap[r] = r < p_row ? r : r + 1;
  }
  QVector<int> columnMap(m_columnCount, -1);
  for (int c = 0; c < m_columnCount && c < preColumns; ++c) {
    columnMap[c] = c;
  }
  remapCellMeta(ownerTags, rowMap, columnMap);

  noteStructuralChange();
  cursor.endEditBlock();
  return true;
}

bool TablePreviewDocument::insertColumn(int p_column) {
  if (!m_table || p_column < 0 || p_column > m_columnCount || !canInsertColumn()) {
    return false;
  }

  QTextCursor cursor(m_doc.data());
  cursor.beginEditBlock();

  clearInlinePreviews();
  const auto ownerTags = ownerTagGrid();
  const int preRows = m_rowCount;
  const int preColumns = m_columnCount;

  if (p_column == m_columnCount) {
    m_table->appendColumns(1);
  } else {
    m_table->insertColumns(p_column, 1);
  }

  // One alignment per column, which the delimiter row is written from.
  m_alignments.insert(p_column, PreviewTableAlignment::None);
  if (hasAdapter()) {
    m_columnTags.insert(p_column, QString());
  }
  m_columnCount = m_table->columns();
  m_rowCount = m_table->rows();

  // The inserted column has no pre-image, so its cells are generated.
  QVector<int> rowMap(m_rowCount, -1);
  for (int r = 0; r < m_rowCount && r < preRows; ++r) {
    rowMap[r] = r;
  }
  QVector<int> columnMap(m_columnCount, -1);
  for (int c = 0; c < m_columnCount; ++c) {
    const int pre = c < p_column ? c : c - 1;
    columnMap[c] = (c == p_column || pre < 0 || pre >= preColumns) ? -1 : pre;
  }
  remapCellMeta(ownerTags, rowMap, columnMap);

  // The width the document now intends to serialize as. Leaving this behind
  // makes isRoundTrippable() refuse, toMarkdown() empty and
  // flushPendingCommit() restore the source - the column would vanish at
  // commit time rather than be refused visibly.
  if (!hasAdapter()) {
    m_markdown.setColumnCount(m_columnCount);
  }
  rewriteColumnConstraints();

  // Not just the new column: every column right of it has shifted, so its
  // cells now carry the previous neighbour's alignment.
  applyCellFormats();

  noteStructuralChange();
  cursor.endEditBlock();
  return true;
}

bool TablePreviewDocument::removeColumn(int p_column) {
  if (!canDeleteColumn(p_column)) {
    return false;
  }

  QTextCursor cursor(m_doc.data());
  cursor.beginEditBlock();

  clearInlinePreviews();
  const auto ownerTags = ownerTagGrid();
  const int preRows = m_rowCount;

  m_table->removeColumns(p_column, 1);
  m_alignments.remove(p_column);
  if (hasAdapter()) {
    m_columnTags.remove(p_column);
  }
  m_columnCount = m_table->columns();
  m_rowCount = m_table->rows();

  // As in removeRow(): an origin whose colspan is clipped keeps its tag, and so
  // does one whose origin COLUMN was the one removed - Qt moves the origin
  // right and the remap follows it.
  QVector<int> rowMap(m_rowCount, -1);
  for (int r = 0; r < m_rowCount && r < preRows; ++r) {
    rowMap[r] = r;
  }
  QVector<int> columnMap(m_columnCount, -1);
  for (int c = 0; c < m_columnCount; ++c) {
    columnMap[c] = c < p_column ? c : c + 1;
  }
  remapCellMeta(ownerTags, rowMap, columnMap);

  if (!hasAdapter()) {
    m_markdown.setColumnCount(m_columnCount);
  }
  rewriteColumnConstraints();
  applyCellFormats();

  noteStructuralChange();
  cursor.endEditBlock();
  return true;
}

bool TablePreviewDocument::resizeTable(int p_rows, int p_columns) {
  if (!canResizeTable(p_rows, p_columns) || (p_rows == m_rowCount && p_columns == m_columnCount)) {
    return false;
  }

  const int preRows = m_rowCount;
  const int preColumns = m_columnCount;
  const bool merged = hasMergedCells();
  const TableGrid before = merged ? grid() : TableGrid();

  QTextCursor cursor(m_doc.data());
  cursor.beginEditBlock();
  clearInlinePreviews();

  const auto ownerTags = merged ? QVector<QVector<QString>>() : ownerTagGrid();

  if (merged) {
    // Split every merged origin into 1x1 cells before resizing: Qt's bulk
    // removeRows()/removeColumns() miscomputes spans that intersect multiple
    // removed rows or columns.
    for (int r = 0; r < preRows; ++r) {
      for (int c = 0; c < preColumns; ++c) {
        const QPoint span = before.m_spans.at(r).at(c);
        if (span.isNull() || (span.x() <= 1 && span.y() <= 1)) {
          continue;
        }
        m_table->splitCell(r, c, 1, 1);
      }
    }
  }

  // Shrink before growing so mixed-axis resizes (e.g. 1x200 -> 300x1) never
  // transiently materialize a huge intermediate grid.
  if (p_rows < preRows) {
    m_table->removeRows(p_rows, preRows - p_rows);
  }
  if (p_columns < preColumns) {
    m_table->removeColumns(p_columns, preColumns - p_columns);
  }
  if (p_rows > preRows) {
    m_table->appendRows(p_rows - preRows);
  }
  if (p_columns > preColumns) {
    m_table->appendColumns(p_columns - preColumns);
  }

  if (merged) {
    QVector<QVector<QPoint>> expectedSpans(p_rows, QVector<QPoint>(p_columns, QPoint(1, 1)));
    const int copyRows = qMin(preRows, p_rows);
    const int copyCols = qMin(preColumns, p_columns);
    for (int r = 0; r < copyRows; ++r) {
      for (int c = 0; c < copyCols; ++c) {
        const QPoint span = before.m_spans.at(r).at(c);
        if (span.isNull()) {
          continue;
        }
        const int newColSpan = qMin(span.x(), p_columns - c);
        const int newRowSpan = qMin(span.y(), p_rows - r);
        expectedSpans[r][c] = QPoint(newColSpan, newRowSpan);
        for (int dr = 0; dr < newRowSpan; ++dr) {
          for (int dc = 0; dc < newColSpan; ++dc) {
            if (dr != 0 || dc != 0) {
              expectedSpans[r + dr][c + dc] = QPoint();
            }
          }
        }
        if (newColSpan > 1 || newRowSpan > 1) {
          // Clear text in the target rectangle before merging so Qt does not
          // concatenate paragraphs with line separators.
          for (int dr = 0; dr < newRowSpan; ++dr) {
            for (int dc = 0; dc < newColSpan; ++dc) {
              const QTextTableCell cell = m_table->cellAt(r + dr, c + dc);
              if (cell.isValid()) {
                QTextCursor cellCursor = cell.firstCursorPosition();
                cellCursor.setPosition(cell.lastCursorPosition().position(),
                                       QTextCursor::KeepAnchor);
                cellCursor.removeSelectedText();
              }
            }
          }
          m_table->mergeCells(r, c, newRowSpan, newColSpan);
          const QString &text = before.m_cells.at(r).at(c);
          if (!text.isEmpty()) {
            m_table->cellAt(r, c).firstCursorPosition().insertText(text);
          }
        }
      }
    }

    bool geometryOk = m_table->rows() == p_rows && m_table->columns() == p_columns;
    for (int r = 0; r < p_rows && geometryOk; ++r) {
      for (int c = 0; c < p_columns; ++c) {
        const QPoint expected = expectedSpans.at(r).at(c);
        const QTextTableCell cell = m_table->cellAt(r, c);
        if (!cell.isValid()) {
          geometryOk = false;
          break;
        }
        if (expected.isNull()) {
          if (cell.row() == r && cell.column() == c) {
            geometryOk = false;
            break;
          }
        } else if (cell.row() != r || cell.column() != c ||
                   qMax(1, cell.columnSpan()) != expected.x() ||
                   qMax(1, cell.rowSpan()) != expected.y()) {
          geometryOk = false;
          break;
        }
      }
    }

    if (!geometryOk) {
      const QBrush borderBrush = m_table->format().toTableFormat().borderBrush();
      cursor.endEditBlock();
      build(before);
      if (m_table) {
        QTextTableFormat format = m_table->format().toTableFormat();
        format.setBorderBrush(borderBrush);
        m_table->setFormat(format);
      }
      return false;
    }
  }

  if (!hasAdapter()) {
    if (p_rows > preRows) {
      for (int r = preRows; r < p_rows; ++r) {
        m_markdown.insertRow(r);
      }
    } else if (p_rows < preRows) {
      for (int r = preRows - 1; r >= p_rows; --r) {
        m_markdown.removeRow(r);
      }
    }
  }

  if (p_columns > preColumns) {
    m_alignments.resize(p_columns, PreviewTableAlignment::None);
    if (hasAdapter()) {
      m_columnTags.resize(p_columns);
    }
  } else if (p_columns < preColumns) {
    m_alignments.resize(p_columns);
    if (hasAdapter()) {
      m_columnTags.resize(p_columns);
    }
  }

  m_rowCount = m_table->rows();
  m_columnCount = m_table->columns();

  if (merged) {
    QVector<QVector<QString>> meta(m_rowCount, QVector<QString>(m_columnCount));
    const int copyRows = qMin(preRows, m_rowCount);
    const int copyCols = qMin(preColumns, m_columnCount);
    for (int r = 0; r < copyRows; ++r) {
      for (int c = 0; c < copyCols; ++c) {
        if (isOrigin(r, c)) {
          meta[r][c] = before.m_tags.at(r).at(c);
        }
      }
    }
    m_cellMeta = std::move(meta);
  } else {
    QVector<int> rowMap(m_rowCount, -1);
    for (int r = 0; r < m_rowCount && r < preRows; ++r) {
      rowMap[r] = r;
    }
    QVector<int> columnMap(m_columnCount, -1);
    for (int c = 0; c < m_columnCount && c < preColumns; ++c) {
      columnMap[c] = c;
    }
    remapCellMeta(ownerTags, rowMap, columnMap);
  }

  if (!hasAdapter()) {
    m_markdown.setColumnCount(m_columnCount);
  }
  rewriteColumnConstraints();
  applyCellFormats();

  noteStructuralChange();
  cursor.endEditBlock();
  return true;
}

bool TablePreviewDocument::moveRow(int p_row, int p_delta) {
  if (!canMoveRow(p_row, p_delta)) {
    return false;
  }

  const int target = p_row + p_delta;
  const TableGrid before = grid();
  const int rows[2] = {p_row, target};

  QTextCursor cursor(m_doc.data());
  cursor.beginEditBlock();
  clearInlinePreviews();

  // Split any horizontal spans in the two rows and clear their text before
  // re-merging at the swapped rows, so QTextTable::mergeCells() never sees
  // existing text (which would inject paragraph breaks).
  for (int r : rows) {
    for (int c = 0; c < m_columnCount; ++c) {
      const QPoint span = before.m_spans.at(r).at(c);
      if (span.isNull()) {
        continue;
      }
      const QTextTableCell cell = m_table->cellAt(r, c);
      if (cell.isValid()) {
        QTextCursor cellCursor = cell.firstCursorPosition();
        cellCursor.setPosition(cell.lastCursorPosition().position(), QTextCursor::KeepAnchor);
        cellCursor.removeSelectedText();
      }
      if (span.x() > 1) {
        m_table->splitCell(r, c, 1, 1);
      }
    }
  }

  for (int i = 0; i < 2; ++i) {
    const int dstRow = rows[i];
    const int srcRow = rows[1 - i];
    for (int c = 0; c < m_columnCount; ++c) {
      const QPoint span = before.m_spans.at(srcRow).at(c);
      if (span.x() > 1) {
        m_table->mergeCells(dstRow, c, 1, span.x());
      }
    }
  }

  // Verify reconstructed geometry before writing text or swapping metadata.
  bool geometryOk = true;
  for (int i = 0; i < 2 && geometryOk; ++i) {
    const int dstRow = rows[i];
    const int srcRow = rows[1 - i];
    for (int c = 0; c < m_columnCount; ++c) {
      const QPoint expected = before.m_spans.at(srcRow).at(c);
      const QTextTableCell cell = m_table->cellAt(dstRow, c);
      if (!cell.isValid()) {
        geometryOk = false;
        break;
      }
      if (expected.isNull()) {
        if (cell.row() == dstRow && cell.column() == c) {
          geometryOk = false;
          break;
        }
      } else if (cell.row() != dstRow || cell.column() != c ||
                 qMax(1, cell.columnSpan()) != expected.x() ||
                 qMax(1, cell.rowSpan()) != expected.y()) {
        geometryOk = false;
        break;
      }
    }
  }

  if (!geometryOk) {
    const QBrush borderBrush = m_table->format().toTableFormat().borderBrush();
    cursor.endEditBlock();
    build(before);
    if (m_table) {
      QTextTableFormat format = m_table->format().toTableFormat();
      format.setBorderBrush(borderBrush);
      m_table->setFormat(format);
    }
    return false;
  }

  for (int i = 0; i < 2; ++i) {
    const int dstRow = rows[i];
    const int srcRow = rows[1 - i];
    for (int c = 0; c < m_columnCount; ++c) {
      if (before.m_spans.at(srcRow).at(c).isNull()) {
        continue;
      }
      const QString &text = before.m_cells.at(srcRow).at(c);
      if (!text.isEmpty()) {
        m_table->cellAt(dstRow, c).firstCursorPosition().insertText(text);
      }
    }
  }

  std::swap(m_cellMeta[p_row], m_cellMeta[target]);
  if (!hasAdapter()) {
    m_markdown.swapRows(p_row, target);
  }

  for (int r : rows) {
    for (int c = 0; c < m_columnCount; ++c) {
      if (isOrigin(r, c)) {
        applyCellFormat(r, c);
      }
    }
  }

  noteStructuralChange();
  cursor.endEditBlock();
  return true;
}

bool TablePreviewDocument::moveColumn(int p_column, int p_delta) {
  if (!canMoveColumn(p_column, p_delta)) {
    return false;
  }

  const int target = p_column + p_delta;
  const TableGrid before = grid();
  const int cols[2] = {p_column, target};

  QTextCursor cursor(m_doc.data());
  cursor.beginEditBlock();
  clearInlinePreviews();

  // Split any vertical spans in the two columns and clear their text before
  // re-merging at the swapped columns.
  for (int c : cols) {
    for (int r = 0; r < m_rowCount; ++r) {
      const QPoint span = before.m_spans.at(r).at(c);
      if (span.isNull()) {
        continue;
      }
      const QTextTableCell cell = m_table->cellAt(r, c);
      if (cell.isValid()) {
        QTextCursor cellCursor = cell.firstCursorPosition();
        cellCursor.setPosition(cell.lastCursorPosition().position(), QTextCursor::KeepAnchor);
        cellCursor.removeSelectedText();
      }
      if (span.y() > 1) {
        m_table->splitCell(r, c, 1, 1);
      }
    }
  }

  for (int i = 0; i < 2; ++i) {
    const int dstCol = cols[i];
    const int srcCol = cols[1 - i];
    for (int r = 0; r < m_rowCount; ++r) {
      const QPoint span = before.m_spans.at(r).at(srcCol);
      if (span.y() > 1) {
        m_table->mergeCells(r, dstCol, span.y(), 1);
      }
    }
  }

  // Verify reconstructed geometry before writing text or swapping metadata.
  bool geometryOk = true;
  for (int i = 0; i < 2 && geometryOk; ++i) {
    const int dstCol = cols[i];
    const int srcCol = cols[1 - i];
    for (int r = 0; r < m_rowCount; ++r) {
      const QPoint expected = before.m_spans.at(r).at(srcCol);
      const QTextTableCell cell = m_table->cellAt(r, dstCol);
      if (!cell.isValid()) {
        geometryOk = false;
        break;
      }
      if (expected.isNull()) {
        if (cell.row() == r && cell.column() == dstCol) {
          geometryOk = false;
          break;
        }
      } else if (cell.row() != r || cell.column() != dstCol ||
                 qMax(1, cell.columnSpan()) != expected.x() ||
                 qMax(1, cell.rowSpan()) != expected.y()) {
        geometryOk = false;
        break;
      }
    }
  }

  if (!geometryOk) {
    const QBrush borderBrush = m_table->format().toTableFormat().borderBrush();
    cursor.endEditBlock();
    build(before);
    if (m_table) {
      QTextTableFormat format = m_table->format().toTableFormat();
      format.setBorderBrush(borderBrush);
      m_table->setFormat(format);
    }
    return false;
  }

  for (int i = 0; i < 2; ++i) {
    const int dstCol = cols[i];
    const int srcCol = cols[1 - i];
    for (int r = 0; r < m_rowCount; ++r) {
      if (before.m_spans.at(r).at(srcCol).isNull()) {
        continue;
      }
      const QString &text = before.m_cells.at(r).at(srcCol);
      if (!text.isEmpty()) {
        m_table->cellAt(r, dstCol).firstCursorPosition().insertText(text);
      }
    }
  }

  for (int r = 0; r < m_rowCount; ++r) {
    std::swap(m_cellMeta[r][p_column], m_cellMeta[r][target]);
  }
  std::swap(m_alignments[p_column], m_alignments[target]);
  if (hasAdapter() && p_column < m_columnTags.size() && target < m_columnTags.size()) {
    std::swap(m_columnTags[p_column], m_columnTags[target]);
  }

  for (int c : cols) {
    for (int r = 0; r < m_rowCount; ++r) {
      if (isOrigin(r, c)) {
        applyCellFormat(r, c);
      }
    }
  }

  noteStructuralChange();
  cursor.endEditBlock();
  return true;
}

namespace {
constexpr int c_tablePreviewClipboardVersion = 1;
const char *c_tablePreviewRowsMimeType = "application/x-vtextedit-tablepreview-rows";
const char *c_tablePreviewColumnsMimeType = "application/x-vtextedit-tablepreview-columns";

bool withinPreviewLimits(qint64 p_rows, qint64 p_cols) {
  return p_rows >= 1 && p_cols >= 1 && p_cols <= TablePreviewDocument::c_maxColumns &&
         p_rows * p_cols <= TablePreviewDocument::c_maxCells;
}

struct TablePreviewClipboardPayload {
  int m_rows = 0;
  int m_cols = 0;
  bool m_hasSpans = false;
  QString m_sourceKind;
  QVector<QVector<QString>> m_cells;
  QVector<QVector<QPoint>> m_spans;
  QVector<PreviewTableAlignment> m_alignments;
  QVector<QVector<QString>> m_cellTags;
  QVector<QString> m_rowTags;
  int m_sourceHeaderRows = 0;
  QVector<QString> m_columnTags;
  bool isValid() const { return withinPreviewLimits(m_rows, m_cols) && m_cells.size() == m_rows; }
};

bool isValidSingleOpeningHtmlTag(const QString &p_tag, bool p_isRow) {
  if (p_tag.size() < 4 || p_tag.front() != QLatin1Char('<') || p_tag.back() != QLatin1Char('>') ||
      hasLineSeparator(p_tag)) {
    return false;
  }
  const QChar c1 = p_tag[1].toLower();
  const QChar c2 = p_tag[2].toLower();
  const bool nameOk =
      p_isRow ? (c1 == QLatin1Char('t') && c2 == QLatin1Char('r'))
              : (c1 == QLatin1Char('t') && (c2 == QLatin1Char('d') || c2 == QLatin1Char('h')));
  if (!nameOk) {
    return false;
  }
  const QChar after = p_tag[3];
  if (after != QLatin1Char('>') && !after.isSpace()) {
    return false;
  }
  QChar quote;
  for (int i = 3; i < p_tag.size() - 1; ++i) {
    const QChar ch = p_tag[i];
    if (!quote.isNull()) {
      if (ch == quote) {
        quote = QChar();
      }
    } else if (ch == QLatin1Char('"') || ch == QLatin1Char('\'')) {
      quote = ch;
    } else if (ch == QLatin1Char('>')) {
      return false;
    }
  }
  return quote.isNull();
}

TablePreviewClipboardPayload parsePreviewClipboardPayload(bool p_isRows) {
  TablePreviewClipboardPayload payload;
  const QClipboard *cb = QGuiApplication::clipboard();
  if (!cb) {
    return payload;
  }
  const QMimeData *mime = cb->mimeData();
  if (!mime) {
    return payload;
  }
  const QString mimeType =
      QString::fromLatin1(p_isRows ? c_tablePreviewRowsMimeType : c_tablePreviewColumnsMimeType);
  if (!mime->hasFormat(mimeType)) {
    return payload;
  }

  QJsonParseError err;
  const QJsonDocument jdoc = QJsonDocument::fromJson(mime->data(mimeType), &err);
  if (err.error != QJsonParseError::NoError || !jdoc.isObject()) {
    return payload;
  }
  const QJsonObject obj = jdoc.object();
  if (obj.value(QStringLiteral("version")).toInt(-1) != c_tablePreviewClipboardVersion) {
    return payload;
  }
  const QString expectedKind = p_isRows ? QStringLiteral("rows") : QStringLiteral("columns");
  if (obj.value(QStringLiteral("kind")).toString() != expectedKind) {
    return payload;
  }
  const int rows = obj.value(QStringLiteral("rows")).toInt(0);
  const int cols = obj.value(QStringLiteral("cols")).toInt(0);
  if (!withinPreviewLimits(rows, cols)) {
    return payload;
  }

  const QJsonArray cellsArr = obj.value(QStringLiteral("cells")).toArray();
  const QJsonArray spansArr = obj.value(QStringLiteral("spans")).toArray();
  if (cellsArr.size() != rows || spansArr.size() != rows) {
    return payload;
  }

  QVector<QVector<QString>> cells(rows, QVector<QString>(cols));
  QVector<QVector<QPoint>> spans(rows, QVector<QPoint>(cols));
  bool hasSpans = false;
  for (int r = 0; r < rows; ++r) {
    if (!cellsArr[r].isArray() || !spansArr[r].isArray()) {
      return payload;
    }
    const QJsonArray cellRow = cellsArr[r].toArray();
    const QJsonArray spanRow = spansArr[r].toArray();
    if (cellRow.size() != cols || spanRow.size() != cols) {
      return payload;
    }
    for (int c = 0; c < cols; ++c) {
      if (!cellRow[c].isString() || !spanRow[c].isArray()) {
        return payload;
      }
      const QString text = cellRow[c].toString();
      if (hasLineSeparator(text)) {
        return payload;
      }
      const QJsonArray sp = spanRow[c].toArray();
      if (sp.size() != 2 || !sp[0].isDouble() || !sp[1].isDouble()) {
        return payload;
      }
      const int cs = sp[0].toInt(-1);
      const int rs = sp[1].toInt(-1);
      if (cs == 0 && rs == 0) {
        spans[r][c] = QPoint();
      } else if (cs >= 1 && rs >= 1 && cs <= cols - c && rs <= rows - r) {
        spans[r][c] = QPoint(cs, rs);
        if (cs > 1 || rs > 1) {
          hasSpans = true;
        }
      } else {
        return payload;
      }
      cells[r][c] = text;
    }
  }

  // Exact span partition check: every slot must be covered by exactly one origin.
  QVector<QVector<int>> coverCount(rows, QVector<int>(cols, 0));
  for (int r = 0; r < rows; ++r) {
    for (int c = 0; c < cols; ++c) {
      const QPoint sp = spans[r][c];
      if (sp.isNull()) {
        continue;
      }
      for (int dr = 0; dr < sp.y(); ++dr) {
        for (int dc = 0; dc < sp.x(); ++dc) {
          if ((dr != 0 || dc != 0) && !spans[r + dr][c + dc].isNull()) {
            return payload;
          }
          ++coverCount[r + dr][c + dc];
        }
      }
    }
  }
  for (int r = 0; r < rows; ++r) {
    for (int c = 0; c < cols; ++c) {
      if (coverCount[r][c] != 1) {
        return payload;
      }
    }
  }

  if (!p_isRows && obj.contains(QStringLiteral("alignments"))) {
    const QJsonArray alignArr = obj.value(QStringLiteral("alignments")).toArray();
    if (alignArr.size() == cols) {
      QVector<PreviewTableAlignment> aligns;
      aligns.reserve(cols);
      bool ok = true;
      for (const QJsonValue &v : alignArr) {
        const int a = v.toInt(-1);
        if (a < static_cast<int>(PreviewTableAlignment::None) ||
            a > static_cast<int>(PreviewTableAlignment::Right)) {
          ok = false;
          break;
        }
        aligns.append(static_cast<PreviewTableAlignment>(a));
      }
      if (ok) {
        payload.m_alignments = std::move(aligns);
      }
    }
  }
  if (!p_isRows && obj.contains(QStringLiteral("columnTags"))) {
    const QJsonArray tagsArr = obj.value(QStringLiteral("columnTags")).toArray();
    if (tagsArr.size() == cols) {
      QVector<QString> tags;
      tags.reserve(cols);
      bool ok = true;
      for (const QJsonValue &v : tagsArr) {
        if (!v.isString()) {
          ok = false;
          break;
        }
        tags.append(v.toString());
      }
      if (ok) {
        payload.m_columnTags = std::move(tags);
      }
    }
  }
  if (obj.contains(QStringLiteral("cellTags"))) {
    const QJsonArray ctArr = obj.value(QStringLiteral("cellTags")).toArray();
    if (ctArr.size() == rows) {
      QVector<QVector<QString>> cellTags(rows, QVector<QString>(cols));
      bool ok = true;
      for (int r = 0; r < rows && ok; ++r) {
        if (!ctArr[r].isArray()) {
          ok = false;
          break;
        }
        const QJsonArray ctRow = ctArr[r].toArray();
        if (ctRow.size() != cols) {
          ok = false;
          break;
        }
        for (int c = 0; c < cols; ++c) {
          if (!ctRow[c].isString()) {
            ok = false;
            break;
          }
          const QString t = ctRow[c].toString();
          if (!t.isEmpty() && isValidSingleOpeningHtmlTag(t, false)) {
            cellTags[r][c] = t;
          }
        }
      }
      if (ok) {
        payload.m_cellTags = std::move(cellTags);
      }
    }
  }
  if (p_isRows && obj.contains(QStringLiteral("rowTags"))) {
    const QJsonArray rtArr = obj.value(QStringLiteral("rowTags")).toArray();
    if (rtArr.size() == rows) {
      QVector<QString> rowTags(rows);
      bool ok = true;
      for (int r = 0; r < rows; ++r) {
        if (!rtArr[r].isString()) {
          ok = false;
          break;
        }
        const QString t = rtArr[r].toString();
        if (!t.isEmpty() && isValidSingleOpeningHtmlTag(t, true)) {
          rowTags[r] = t;
        }
      }
      if (ok) {
        payload.m_rowTags = std::move(rowTags);
      }
    }
  }
  payload.m_sourceHeaderRows = qMax(0, obj.value(QStringLiteral("headerRows")).toInt(0));

  payload.m_rows = rows;
  payload.m_cols = cols;
  payload.m_hasSpans = hasSpans;
  payload.m_sourceKind = obj.value(QStringLiteral("sourceKind")).toString();
  payload.m_cells = std::move(cells);
  payload.m_spans = std::move(spans);
  return payload;
}

bool serializePreviewSliceToClipboard(const TableGrid &p_grid, bool p_isRows,
                                      const QString &p_sourceKind,
                                      const QVector<QString> &p_rowTags, int p_startRow,
                                      int p_rowCount, int p_startCol, int p_colCount) {
  QClipboard *cb = QGuiApplication::clipboard();
  if (!cb || !withinPreviewLimits(p_rowCount, p_colCount)) {
    return false;
  }

  const bool exportHtmlCellTags = (p_sourceKind == QLatin1String("markdown-html"));
  QJsonArray cellsArr;
  QJsonArray spansArr;
  QJsonArray cellTagsArr;
  QStringList tsvRows;
  tsvRows.reserve(p_rowCount);
  for (int r = p_startRow; r < p_startRow + p_rowCount; ++r) {
    QJsonArray cellRow;
    QJsonArray spanRow;
    QJsonArray tagRow;
    QStringList tsvCols;
    tsvCols.reserve(p_colCount);
    for (int c = p_startCol; c < p_startCol + p_colCount; ++c) {
      const QString &text = p_grid.m_cells.at(r).at(c);
      if (hasLineSeparator(text)) {
        return false;
      }
      const QPoint sp = p_grid.m_spans.at(r).at(c);
      cellRow.append(sp.isNull() ? QString() : text);
      QJsonArray spPair;
      spPair.append(sp.x());
      spPair.append(sp.y());
      spanRow.append(spPair);
      if (exportHtmlCellTags) {
        const QString tag =
            (r < p_grid.m_tags.size() && c < p_grid.m_tags[r].size() && !sp.isNull())
                ? p_grid.m_tags[r][c]
                : QString();
        tagRow.append(tag);
      }
      tsvCols.append(sp.isNull() ? QString() : text);
    }
    cellsArr.append(cellRow);
    spansArr.append(spanRow);
    if (exportHtmlCellTags) {
      cellTagsArr.append(tagRow);
    }
    tsvRows.append(tsvCols.join(QLatin1Char('\t')));
  }

  QJsonObject obj;
  obj.insert(QStringLiteral("version"), c_tablePreviewClipboardVersion);
  obj.insert(QStringLiteral("kind"), p_isRows ? QStringLiteral("rows") : QStringLiteral("columns"));
  obj.insert(QStringLiteral("sourceKind"), p_sourceKind);
  obj.insert(QStringLiteral("rows"), p_rowCount);
  obj.insert(QStringLiteral("cols"), p_colCount);
  obj.insert(QStringLiteral("headerRows"),
             p_isRows ? qBound(0, p_grid.m_headerRows - p_startRow, p_rowCount)
                      : qBound(0, p_grid.m_headerRows, p_rowCount));
  obj.insert(QStringLiteral("cells"), cellsArr);
  obj.insert(QStringLiteral("spans"), spansArr);
  if (exportHtmlCellTags) {
    obj.insert(QStringLiteral("cellTags"), cellTagsArr);
  }
  if (exportHtmlCellTags && p_isRows && p_rowTags.size() >= p_startRow + p_rowCount) {
    QJsonArray rowTagsArr;
    for (int r = p_startRow; r < p_startRow + p_rowCount; ++r) {
      rowTagsArr.append(p_rowTags[r]);
    }
    obj.insert(QStringLiteral("rowTags"), rowTagsArr);
  }
  if (!p_isRows) {
    QJsonArray alignArr;
    for (int c = p_startCol; c < p_startCol + p_colCount; ++c) {
      const PreviewTableAlignment a = (c < p_grid.m_alignments.size())
                                          ? p_grid.m_alignments.at(c)
                                          : PreviewTableAlignment::None;
      alignArr.append(static_cast<int>(a));
    }
    obj.insert(QStringLiteral("alignments"), alignArr);
    if (p_sourceKind == QLatin1String("adapter") &&
        p_grid.m_columnTags.size() == p_grid.m_cells.first().size()) {
      QJsonArray tagsArr;
      for (int c = p_startCol; c < p_startCol + p_colCount; ++c) {
        tagsArr.append(p_grid.m_columnTags.at(c));
      }
      obj.insert(QStringLiteral("columnTags"), tagsArr);
    }
  }

  auto *mime = new QMimeData();
  mime->setData(
      QString::fromLatin1(p_isRows ? c_tablePreviewRowsMimeType : c_tablePreviewColumnsMimeType),
      QJsonDocument(obj).toJson(QJsonDocument::Compact));
  mime->setText(tsvRows.join(QLatin1Char('\n')));
  cb->setMimeData(mime);
  return true;
}

TableGrid buildPastedRowsGrid(const TableGrid &p_before, int p_insertRow,
                              const TablePreviewClipboardPayload &p_payload,
                              bool p_copyHtmlCellTags) {
  const int preRows = p_before.m_cells.size();
  const int preCols = preRows > 0 ? p_before.m_cells.first().size() : 0;
  const int targetRows = preRows + p_payload.m_rows;
  const int targetCols = qMax(preCols, p_payload.m_cols);

  TableGrid out = p_before;
  out.m_cells = QVector<QVector<QString>>(targetRows, QVector<QString>(targetCols));
  out.m_spans = QVector<QVector<QPoint>>(targetRows, QVector<QPoint>(targetCols, QPoint(1, 1)));
  out.m_tags = QVector<QVector<QString>>(targetRows, QVector<QString>(targetCols));
  if (targetCols > preCols) {
    out.m_alignments.resize(targetCols, PreviewTableAlignment::None);
    if (!out.m_columnTags.isEmpty()) {
      out.m_columnTags.resize(targetCols);
    }
  }

  for (int r = 0; r < preRows; ++r) {
    const int dstR = (r < p_insertRow) ? r : (r + p_payload.m_rows);
    for (int c = 0; c < preCols; ++c) {
      out.m_cells[dstR][c] = p_before.m_cells[r][c];
      out.m_spans[dstR][c] = p_before.m_spans[r][c];
      out.m_tags[dstR][c] = p_before.m_tags[r][c];
    }
  }
  const bool hasTags = p_copyHtmlCellTags && p_payload.m_cellTags.size() == p_payload.m_rows;
  for (int r = 0; r < p_payload.m_rows; ++r) {
    const int dstR = p_insertRow + r;
    const bool sameHeaderKind =
        (r < p_payload.m_sourceHeaderRows) == (dstR < p_before.m_headerRows);
    for (int c = 0; c < p_payload.m_cols; ++c) {
      out.m_cells[dstR][c] = p_payload.m_cells[r][c];
      out.m_spans[dstR][c] = p_payload.m_spans[r][c];
      if (hasTags && sameHeaderKind && c < p_payload.m_cellTags[r].size()) {
        out.m_tags[dstR][c] = p_payload.m_cellTags[r][c];
      }
    }
  }
  return out;
}

TableGrid buildPastedColumnsGrid(const TableGrid &p_before, int p_insertCol,
                                 const TablePreviewClipboardPayload &p_payload,
                                 bool p_useColumnTags, bool p_copyHtmlCellTags) {
  const int preRows = p_before.m_cells.size();
  const int preCols = preRows > 0 ? p_before.m_cells.first().size() : 0;
  const int targetRows = qMax(preRows, p_payload.m_rows);
  const int targetCols = preCols + p_payload.m_cols;

  TableGrid out = p_before;
  out.m_cells = QVector<QVector<QString>>(targetRows, QVector<QString>(targetCols));
  out.m_spans = QVector<QVector<QPoint>>(targetRows, QVector<QPoint>(targetCols, QPoint(1, 1)));
  out.m_tags = QVector<QVector<QString>>(targetRows, QVector<QString>(targetCols));

  out.m_alignments = p_before.m_alignments;
  out.m_alignments.resize(preCols, PreviewTableAlignment::None);
  for (int i = 0; i < p_payload.m_cols; ++i) {
    const PreviewTableAlignment a = (p_payload.m_alignments.size() == p_payload.m_cols)
                                        ? p_payload.m_alignments[i]
                                        : PreviewTableAlignment::None;
    out.m_alignments.insert(p_insertCol + i, a);
  }

  if (!p_before.m_columnTags.isEmpty() || p_useColumnTags) {
    out.m_columnTags = p_before.m_columnTags;
    out.m_columnTags.resize(preCols);
    for (int i = 0; i < p_payload.m_cols; ++i) {
      const QString tag = (p_useColumnTags && p_payload.m_columnTags.size() == p_payload.m_cols)
                              ? p_payload.m_columnTags[i]
                              : QString();
      out.m_columnTags.insert(p_insertCol + i, tag);
    }
  }

  for (int r = 0; r < preRows; ++r) {
    for (int c = 0; c < preCols; ++c) {
      const int dstC = (c < p_insertCol) ? c : (c + p_payload.m_cols);
      out.m_cells[r][dstC] = p_before.m_cells[r][c];
      out.m_spans[r][dstC] = p_before.m_spans[r][c];
      out.m_tags[r][dstC] = p_before.m_tags[r][c];
    }
  }
  const bool hasTags = p_copyHtmlCellTags && p_payload.m_cellTags.size() == p_payload.m_rows;
  for (int r = 0; r < p_payload.m_rows; ++r) {
    const bool sameHeaderKind = (r < p_payload.m_sourceHeaderRows) == (r < p_before.m_headerRows);
    for (int c = 0; c < p_payload.m_cols; ++c) {
      const int dstC = p_insertCol + c;
      out.m_cells[r][dstC] = p_payload.m_cells[r][c];
      out.m_spans[r][dstC] = p_payload.m_spans[r][c];
      if (hasTags && sameHeaderKind && c < p_payload.m_cellTags[r].size()) {
        out.m_tags[r][dstC] = p_payload.m_cellTags[r][c];
      }
    }
  }
  return out;
}

QString documentSourceKind(const TablePreviewDocument *p_doc) {
  if (p_doc->hasAdapter()) {
    return QStringLiteral("adapter");
  }
  return (p_doc->syntax() == PreviewTableSyntax::Html) ? QStringLiteral("markdown-html")
                                                       : QStringLiteral("markdown");
}
} // namespace

int TablePreviewDocument::clipboardRowCount() {
  const TablePreviewClipboardPayload payload = parsePreviewClipboardPayload(true);
  return payload.isValid() ? payload.m_rows : 0;
}

int TablePreviewDocument::clipboardColumnCount() {
  const TablePreviewClipboardPayload payload = parsePreviewClipboardPayload(false);
  return payload.isValid() ? payload.m_cols : 0;
}

bool TablePreviewDocument::canCopyRows(int p_startRow, int p_rowCount) const {
  if (!m_table || p_startRow < 0 || p_rowCount <= 0 || p_rowCount > m_rowCount - p_startRow ||
      m_columnCount <= 0 || !withinPreviewLimits(p_rowCount, m_columnCount)) {
    return false;
  }
  const int endRow = p_startRow + p_rowCount;
  for (int r = p_startRow; r < endRow; ++r) {
    for (int c = 0; c < m_columnCount; ++c) {
      const QTextTableCell cell = m_table->cellAt(r, c);
      if (!cell.isValid()) {
        return false;
      }
      const int originRow = cell.row();
      const int rs = qMax(1, cell.rowSpan());
      if (originRow < p_startRow || originRow + rs > endRow) {
        return false;
      }
      if (originRow == r && cell.column() == c &&
          hasLineSeparator(sourceText(cell.firstPosition(), cell.lastPosition()))) {
        return false;
      }
    }
  }
  return true;
}

bool TablePreviewDocument::canCutRows(int p_startRow, int p_rowCount) const {
  return canReshape() && canCopyRows(p_startRow, p_rowCount) && p_startRow >= protectedRows() &&
         (m_rowCount - p_rowCount) >= minimumRowCount();
}

namespace {
bool prepareRowsPasteImpl(const TablePreviewDocument *p_doc, const QTextTable *p_table,
                          const QSharedPointer<TablePreviewAdapter> &p_adapter,
                          const MarkdownTablePreviewAdapter &p_markdown, int p_parseOptions,
                          int p_insertRow, TablePreviewClipboardPayload *p_outPayload,
                          TableGrid *p_outBefore, TableGrid *p_outTarget) {
  const int rowCount = p_doc->rowCount();
  const int colCount = p_doc->columnCount();
  const int headerRows = p_doc->hasHeaderRow() ? p_doc->protectedRows() : 0;
  if (!p_doc->canReshape() || p_insertRow < p_doc->protectedRows() || p_insertRow > rowCount ||
      p_insertRow < headerRows) {
    return false;
  }
  if (p_insertRow > 0 && p_insertRow < rowCount) {
    for (int c = 0; c < colCount; ++c) {
      const QTextTableCell cell = p_table->cellAt(p_insertRow, c);
      if (cell.isValid() && cell.row() < p_insertRow) {
        return false;
      }
    }
  }
  TablePreviewClipboardPayload payload = parsePreviewClipboardPayload(true);
  if (!payload.isValid()) {
    return false;
  }
  const bool hasAdp = !p_adapter.isNull();
  if (payload.m_hasSpans && !hasAdp && !p_markdown.canChangeSpans()) {
    return false;
  }
  const qint64 finalRows = qint64(rowCount) + payload.m_rows;
  const qint64 finalCols = qMax<qint64>(colCount, payload.m_cols);
  if (!withinPreviewLimits(finalRows, finalCols)) {
    return false;
  }
  TableGrid before = p_doc->grid();
  const bool targetIsHtml = (p_doc->syntax() == PreviewTableSyntax::Html || payload.m_hasSpans);
  const bool copyHtmlTags =
      !hasAdp && targetIsHtml && payload.m_sourceKind == QLatin1String("markdown-html");
  TableGrid candidate = buildPastedRowsGrid(before, p_insertRow, payload, copyHtmlTags);
  if (hasAdp) {
    if (p_adapter->serialize(candidate).isEmpty()) {
      return false;
    }
  } else if (p_doc->syntax() == PreviewTableSyntax::Html || payload.m_hasSpans) {
    QVector<QString> prospectiveRowTags = p_markdown.rowTags();
    if (prospectiveRowTags.size() < rowCount) {
      prospectiveRowTags.resize(rowCount);
    }
    for (int i = 0; i < payload.m_rows; ++i) {
      const QString rt =
          (copyHtmlTags && i < payload.m_rowTags.size()) ? payload.m_rowTags[i] : QString();
      prospectiveRowTags.insert(p_insertRow + i, rt);
    }
    if (!p_markdown.canSerializeHtmlGrid(candidate, p_parseOptions, prospectiveRowTags)) {
      return false;
    }
  }
  if (p_outPayload) {
    *p_outPayload = std::move(payload);
  }
  if (p_outBefore) {
    *p_outBefore = std::move(before);
  }
  if (p_outTarget) {
    *p_outTarget = std::move(candidate);
  }
  return true;
}

bool prepareColumnsPasteImpl(const TablePreviewDocument *p_doc, const QTextTable *p_table,
                             const QSharedPointer<TablePreviewAdapter> &p_adapter,
                             const MarkdownTablePreviewAdapter &p_markdown, int p_parseOptions,
                             int p_headerRows, int p_insertCol,
                             TablePreviewClipboardPayload *p_outPayload, TableGrid *p_outBefore,
                             TableGrid *p_outTarget) {
  const int rowCount = p_doc->rowCount();
  const int colCount = p_doc->columnCount();
  if (!p_doc->canReshape() || p_insertCol < 0 || p_insertCol > colCount) {
    return false;
  }
  if (p_insertCol > 0 && p_insertCol < colCount) {
    for (int r = 0; r < rowCount; ++r) {
      const QTextTableCell cell = p_table->cellAt(r, p_insertCol);
      if (cell.isValid() && cell.column() < p_insertCol) {
        return false;
      }
    }
  }
  TablePreviewClipboardPayload payload = parsePreviewClipboardPayload(false);
  if (!payload.isValid()) {
    return false;
  }
  const bool hasAdp = !p_adapter.isNull();
  if (payload.m_hasSpans && !hasAdp && !p_markdown.canChangeSpans()) {
    return false;
  }
  if (p_headerRows > 0) {
    for (int r = 0; r < payload.m_rows; ++r) {
      for (int c = 0; c < payload.m_cols; ++c) {
        const QPoint sp = payload.m_spans[r][c];
        if (!sp.isNull() && r < p_headerRows && r + sp.y() > p_headerRows) {
          return false;
        }
      }
    }
  }
  const qint64 finalRows = qMax<qint64>(rowCount, payload.m_rows);
  const qint64 finalCols = qint64(colCount) + payload.m_cols;
  if (!withinPreviewLimits(finalRows, finalCols)) {
    return false;
  }
  TableGrid before = p_doc->grid();
  const bool targetIsHtml = (p_doc->syntax() == PreviewTableSyntax::Html || payload.m_hasSpans);
  const bool copyHtmlTags =
      !hasAdp && targetIsHtml && payload.m_sourceKind == QLatin1String("markdown-html");
  TableGrid target;
  if (hasAdp) {
    const bool tryTags = payload.m_sourceKind == QLatin1String("adapter") &&
                         payload.m_columnTags.size() == payload.m_cols;
    if (tryTags) {
      TableGrid withTags = buildPastedColumnsGrid(before, p_insertCol, payload, true, false);
      if (!p_adapter->serialize(withTags).isEmpty()) {
        target = std::move(withTags);
      }
    }
    if (target.m_cells.isEmpty()) {
      TableGrid withoutTags = buildPastedColumnsGrid(before, p_insertCol, payload, false, false);
      if (p_adapter->serialize(withoutTags).isEmpty()) {
        return false;
      }
      target = std::move(withoutTags);
    }
  } else {
    target = buildPastedColumnsGrid(before, p_insertCol, payload, false, copyHtmlTags);
    if ((p_doc->syntax() == PreviewTableSyntax::Html || payload.m_hasSpans) &&
        !p_markdown.canSerializeHtmlGrid(target, p_parseOptions)) {
      return false;
    }
  }
  if (p_outPayload) {
    *p_outPayload = std::move(payload);
  }
  if (p_outBefore) {
    *p_outBefore = std::move(before);
  }
  if (p_outTarget) {
    *p_outTarget = std::move(target);
  }
  return true;
}
} // namespace

bool TablePreviewDocument::canPasteRowsAt(int p_insertRow) const {
  return prepareRowsPasteImpl(this, m_table, m_adapter, m_markdown, m_parseOptions, p_insertRow,
                              nullptr, nullptr, nullptr);
}

bool TablePreviewDocument::copyRows(int p_startRow, int p_rowCount) const {
  if (!canCopyRows(p_startRow, p_rowCount)) {
    return false;
  }
  return serializePreviewSliceToClipboard(grid(), true, documentSourceKind(this),
                                          m_markdown.rowTags(), p_startRow, p_rowCount, 0,
                                          m_columnCount);
}

bool TablePreviewDocument::canCopyColumns(int p_startCol, int p_colCount) const {
  if (!m_table || p_startCol < 0 || p_colCount <= 0 || p_colCount > m_columnCount - p_startCol ||
      m_rowCount <= 0 || !withinPreviewLimits(m_rowCount, p_colCount)) {
    return false;
  }
  const int endCol = p_startCol + p_colCount;
  for (int r = 0; r < m_rowCount; ++r) {
    for (int c = p_startCol; c < endCol; ++c) {
      const QTextTableCell cell = m_table->cellAt(r, c);
      if (!cell.isValid()) {
        return false;
      }
      const int originCol = cell.column();
      const int cs = qMax(1, cell.columnSpan());
      if (originCol < p_startCol || originCol + cs > endCol) {
        return false;
      }
      if (cell.row() == r && originCol == c &&
          hasLineSeparator(sourceText(cell.firstPosition(), cell.lastPosition()))) {
        return false;
      }
    }
  }
  return true;
}

bool TablePreviewDocument::canCutColumns(int p_startCol, int p_colCount) const {
  return canReshape() && canCopyColumns(p_startCol, p_colCount) &&
         (m_columnCount - p_colCount) >= 1;
}

bool TablePreviewDocument::canPasteColumnsAt(int p_insertCol) const {
  return prepareColumnsPasteImpl(this, m_table, m_adapter, m_markdown, m_parseOptions, m_headerRows,
                                 p_insertCol, nullptr, nullptr, nullptr);
}

bool TablePreviewDocument::copyColumns(int p_startCol, int p_colCount) const {
  if (!canCopyColumns(p_startCol, p_colCount)) {
    return false;
  }
  return serializePreviewSliceToClipboard(grid(), false, documentSourceKind(this), {}, 0,
                                          m_rowCount, p_startCol, p_colCount);
}

namespace {
void clearAllOriginText(QTextTable *p_table, const TableGrid &p_grid) {
  const int rows = p_grid.m_cells.size();
  const int cols = rows > 0 ? p_grid.m_cells.first().size() : 0;
  for (int r = 0; r < rows; ++r) {
    for (int c = 0; c < cols; ++c) {
      if (p_grid.m_spans[r][c].isNull()) {
        continue;
      }
      const QTextTableCell cell = p_table->cellAt(r, c);
      if (cell.isValid()) {
        QTextCursor cur = cell.firstCursorPosition();
        cur.setPosition(cell.lastCursorPosition().position(), QTextCursor::KeepAnchor);
        cur.removeSelectedText();
      }
    }
  }
}

bool verifyTableGeometry(const QTextTable *p_table, const TableGrid &p_target) {
  const int rows = p_target.m_cells.size();
  const int cols = rows > 0 ? p_target.m_cells.first().size() : 0;
  if (!p_table || p_table->rows() != rows || p_table->columns() != cols) {
    return false;
  }
  for (int r = 0; r < rows; ++r) {
    for (int c = 0; c < cols; ++c) {
      const QPoint expected = p_target.m_spans[r][c];
      const QTextTableCell cell = p_table->cellAt(r, c);
      if (!cell.isValid()) {
        return false;
      }
      if (expected.isNull()) {
        if (cell.row() == r && cell.column() == c) {
          return false;
        }
      } else if (cell.row() != r || cell.column() != c ||
                 qMax(1, cell.columnSpan()) != expected.x() ||
                 qMax(1, cell.rowSpan()) != expected.y()) {
        return false;
      }
    }
  }
  return true;
}
} // namespace

bool TablePreviewDocument::cutRows(int p_startRow, int p_rowCount) {
  if (!canCutRows(p_startRow, p_rowCount)) {
    return false;
  }
  const TableGrid before = grid();
  const int preRows = m_rowCount;
  const int preCols = m_columnCount;
  const int targetRows = preRows - p_rowCount;

  TableGrid target = before;
  target.m_cells.remove(p_startRow, p_rowCount);
  target.m_spans.remove(p_startRow, p_rowCount);
  target.m_tags.remove(p_startRow, p_rowCount);
  if (hasAdapter()) {
    if (m_adapter->serialize(target).isEmpty()) {
      return false;
    }
  } else if (syntax() == PreviewTableSyntax::Html) {
    QVector<QString> prospectiveRowTags = m_markdown.rowTags();
    if (prospectiveRowTags.size() >= p_startRow + p_rowCount) {
      prospectiveRowTags.remove(p_startRow, p_rowCount);
    }
    if (!m_markdown.canSerializeHtmlGrid(target, m_parseOptions, prospectiveRowTags)) {
      return false;
    }
  }
  if (!serializePreviewSliceToClipboard(before, true, documentSourceKind(this),
                                        m_markdown.rowTags(), p_startRow, p_rowCount, 0, preCols)) {
    return false;
  }

  QTextCursor cursor(m_doc.data());
  cursor.beginEditBlock();
  clearInlinePreviews();
  clearAllOriginText(m_table, before);
  for (int r = 0; r < preRows; ++r) {
    for (int c = 0; c < preCols; ++c) {
      const QPoint sp = before.m_spans[r][c];
      if (!sp.isNull() && (sp.x() > 1 || sp.y() > 1)) {
        m_table->splitCell(r, c, 1, 1);
      }
    }
  }
  m_table->removeRows(targetRows, p_rowCount);
  for (int r = 0; r < targetRows; ++r) {
    for (int c = 0; c < preCols; ++c) {
      const QPoint sp = target.m_spans[r][c];
      if (!sp.isNull() && (sp.x() > 1 || sp.y() > 1)) {
        m_table->mergeCells(r, c, sp.y(), sp.x());
      }
    }
  }
  if (!verifyTableGeometry(m_table, target)) {
    const QBrush borderBrush = m_table->format().toTableFormat().borderBrush();
    cursor.endEditBlock();
    build(before);
    if (m_table) {
      QTextTableFormat format = m_table->format().toTableFormat();
      format.setBorderBrush(borderBrush);
      m_table->setFormat(format);
    }
    return false;
  }
  for (int r = 0; r < targetRows; ++r) {
    for (int c = 0; c < preCols; ++c) {
      if (!target.m_spans[r][c].isNull() && !target.m_cells[r][c].isEmpty()) {
        m_table->cellAt(r, c).firstCursorPosition().insertText(target.m_cells[r][c]);
      }
    }
  }
  m_rowCount = targetRows;
  m_cellMeta = target.m_tags;
  if (!hasAdapter()) {
    for (int r = p_startRow + p_rowCount - 1; r >= p_startRow; --r) {
      m_markdown.removeRow(r);
    }
  }
  applyCellFormats();
  noteStructuralChange();
  cursor.endEditBlock();
  return true;
}

bool TablePreviewDocument::pasteRows(int p_insertRow) {
  TablePreviewClipboardPayload payload;
  TableGrid before;
  TableGrid target;
  if (!prepareRowsPasteImpl(this, m_table, m_adapter, m_markdown, m_parseOptions, p_insertRow,
                            &payload, &before, &target)) {
    return false;
  }
  const int preRows = m_rowCount;
  const int preCols = m_columnCount;
  const int targetRows = target.m_cells.size();
  const int targetCols = target.m_cells.first().size();
  QTextCursor cursor(m_doc.data());
  cursor.beginEditBlock();
  clearInlinePreviews();
  clearAllOriginText(m_table, before);
  for (int r = 0; r < preRows; ++r) {
    for (int c = 0; c < preCols; ++c) {
      const QPoint sp = before.m_spans[r][c];
      if (!sp.isNull() && (sp.x() > 1 || sp.y() > 1)) {
        m_table->splitCell(r, c, 1, 1);
      }
    }
  }
  if (targetCols > preCols) {
    m_table->appendColumns(targetCols - preCols);
  }
  m_table->appendRows(payload.m_rows);
  for (int r = 0; r < targetRows; ++r) {
    for (int c = 0; c < targetCols; ++c) {
      const QPoint sp = target.m_spans[r][c];
      if (!sp.isNull() && (sp.x() > 1 || sp.y() > 1)) {
        m_table->mergeCells(r, c, sp.y(), sp.x());
      }
    }
  }
  if (!verifyTableGeometry(m_table, target)) {
    const QBrush borderBrush = m_table->format().toTableFormat().borderBrush();
    cursor.endEditBlock();
    build(before);
    if (m_table) {
      QTextTableFormat format = m_table->format().toTableFormat();
      format.setBorderBrush(borderBrush);
      m_table->setFormat(format);
    }
    return false;
  }
  for (int r = 0; r < targetRows; ++r) {
    for (int c = 0; c < targetCols; ++c) {
      if (!target.m_spans[r][c].isNull() && !target.m_cells[r][c].isEmpty()) {
        m_table->cellAt(r, c).firstCursorPosition().insertText(target.m_cells[r][c]);
      }
    }
  }
  m_rowCount = targetRows;
  m_columnCount = targetCols;
  m_alignments = target.m_alignments;
  m_cellMeta = target.m_tags;
  if (hasAdapter()) {
    m_columnTags = target.m_columnTags;
  } else {
    const bool copyRowTags = (syntax() == PreviewTableSyntax::Html || payload.m_hasSpans) &&
                             payload.m_sourceKind == QLatin1String("markdown-html");
    for (int i = 0; i < payload.m_rows; ++i) {
      const QString rt =
          (copyRowTags && i < payload.m_rowTags.size()) ? payload.m_rowTags[i] : QString();
      m_markdown.insertRow(p_insertRow + i, rt);
    }
    m_markdown.setColumnCount(m_columnCount);
    if (payload.m_hasSpans) {
      m_markdown.merged();
    }
  }
  rewriteColumnConstraints();
  applyCellFormats();
  noteStructuralChange();
  cursor.endEditBlock();
  return true;
}

bool TablePreviewDocument::cutColumns(int p_startCol, int p_colCount) {
  if (!canCutColumns(p_startCol, p_colCount)) {
    return false;
  }
  const TableGrid before = grid();
  const int preRows = m_rowCount;
  const int preCols = m_columnCount;
  const int targetCols = preCols - p_colCount;

  TableGrid target = before;
  for (int r = 0; r < preRows; ++r) {
    target.m_cells[r].remove(p_startCol, p_colCount);
    target.m_spans[r].remove(p_startCol, p_colCount);
    target.m_tags[r].remove(p_startCol, p_colCount);
  }
  if (target.m_alignments.size() == preCols) {
    target.m_alignments.remove(p_startCol, p_colCount);
  }
  if (hasAdapter() && target.m_columnTags.size() == preCols) {
    target.m_columnTags.remove(p_startCol, p_colCount);
  }
  if (hasAdapter()) {
    if (m_adapter->serialize(target).isEmpty()) {
      return false;
    }
  } else if (syntax() == PreviewTableSyntax::Html) {
    if (!m_markdown.canSerializeHtmlGrid(target, m_parseOptions)) {
      return false;
    }
  }
  if (!serializePreviewSliceToClipboard(before, false, documentSourceKind(this), {}, 0, preRows,
                                        p_startCol, p_colCount)) {
    return false;
  }

  QTextCursor cursor(m_doc.data());
  cursor.beginEditBlock();
  clearInlinePreviews();
  clearAllOriginText(m_table, before);
  for (int r = 0; r < preRows; ++r) {
    for (int c = 0; c < preCols; ++c) {
      const QPoint sp = before.m_spans[r][c];
      if (!sp.isNull() && (sp.x() > 1 || sp.y() > 1)) {
        m_table->splitCell(r, c, 1, 1);
      }
    }
  }
  m_table->removeColumns(targetCols, p_colCount);
  for (int r = 0; r < preRows; ++r) {
    for (int c = 0; c < targetCols; ++c) {
      const QPoint sp = target.m_spans[r][c];
      if (!sp.isNull() && (sp.x() > 1 || sp.y() > 1)) {
        m_table->mergeCells(r, c, sp.y(), sp.x());
      }
    }
  }
  if (!verifyTableGeometry(m_table, target)) {
    const QBrush borderBrush = m_table->format().toTableFormat().borderBrush();
    cursor.endEditBlock();
    build(before);
    if (m_table) {
      QTextTableFormat format = m_table->format().toTableFormat();
      format.setBorderBrush(borderBrush);
      m_table->setFormat(format);
    }
    return false;
  }
  for (int r = 0; r < preRows; ++r) {
    for (int c = 0; c < targetCols; ++c) {
      if (!target.m_spans[r][c].isNull() && !target.m_cells[r][c].isEmpty()) {
        m_table->cellAt(r, c).firstCursorPosition().insertText(target.m_cells[r][c]);
      }
    }
  }
  m_columnCount = targetCols;
  m_alignments = target.m_alignments;
  m_cellMeta = target.m_tags;
  if (hasAdapter()) {
    m_columnTags = target.m_columnTags;
  } else {
    m_markdown.setColumnCount(m_columnCount);
  }
  rewriteColumnConstraints();
  applyCellFormats();
  noteStructuralChange();
  cursor.endEditBlock();
  return true;
}

bool TablePreviewDocument::pasteColumns(int p_insertCol) {
  TablePreviewClipboardPayload payload;
  TableGrid before;
  TableGrid target;
  if (!prepareColumnsPasteImpl(this, m_table, m_adapter, m_markdown, m_parseOptions, m_headerRows,
                               p_insertCol, &payload, &before, &target)) {
    return false;
  }
  const int preRows = m_rowCount;
  const int preCols = m_columnCount;
  const int targetRows = target.m_cells.size();
  const int targetCols = target.m_cells.first().size();
  QTextCursor cursor(m_doc.data());
  cursor.beginEditBlock();
  clearInlinePreviews();
  clearAllOriginText(m_table, before);
  for (int r = 0; r < preRows; ++r) {
    for (int c = 0; c < preCols; ++c) {
      const QPoint sp = before.m_spans[r][c];
      if (!sp.isNull() && (sp.x() > 1 || sp.y() > 1)) {
        m_table->splitCell(r, c, 1, 1);
      }
    }
  }
  if (targetRows > preRows) {
    m_table->appendRows(targetRows - preRows);
  }
  m_table->appendColumns(payload.m_cols);
  for (int r = 0; r < targetRows; ++r) {
    for (int c = 0; c < targetCols; ++c) {
      const QPoint sp = target.m_spans[r][c];
      if (!sp.isNull() && (sp.x() > 1 || sp.y() > 1)) {
        m_table->mergeCells(r, c, sp.y(), sp.x());
      }
    }
  }
  if (!verifyTableGeometry(m_table, target)) {
    const QBrush borderBrush = m_table->format().toTableFormat().borderBrush();
    cursor.endEditBlock();
    build(before);
    if (m_table) {
      QTextTableFormat format = m_table->format().toTableFormat();
      format.setBorderBrush(borderBrush);
      m_table->setFormat(format);
    }
    return false;
  }
  for (int r = 0; r < targetRows; ++r) {
    for (int c = 0; c < targetCols; ++c) {
      if (!target.m_spans[r][c].isNull() && !target.m_cells[r][c].isEmpty()) {
        m_table->cellAt(r, c).firstCursorPosition().insertText(target.m_cells[r][c]);
      }
    }
  }
  m_rowCount = targetRows;
  m_columnCount = targetCols;
  m_alignments = target.m_alignments;
  m_cellMeta = target.m_tags;
  if (hasAdapter()) {
    m_columnTags = target.m_columnTags;
  } else {
    for (int r = preRows; r < targetRows; ++r) {
      m_markdown.insertRow(r);
    }
    m_markdown.setColumnCount(m_columnCount);
    if (payload.m_hasSpans) {
      m_markdown.merged();
    }
  }
  rewriteColumnConstraints();
  applyCellFormats();
  noteStructuralChange();
  cursor.endEditBlock();
  return true;
}

bool TablePreviewDocument::setColumnAlignment(int p_column, PreviewTableAlignment p_alignment) {
  if (!canAlignColumn(p_column)) {
    return false;
  }

  if (m_alignments.value(p_column) == p_alignment) {
    // Unchanged: refused so an idempotent click does not arm a commit.
    return false;
  }

  m_alignments[p_column] = p_alignment;

  QTextCursor cursor(m_doc.data());
  cursor.beginEditBlock();

  const int rows = m_table->rows();
  for (int r = 0; r < rows; ++r) {
    // Origins only, so a cell spanning this column is written once rather than
    // once per covered slot.
    if (!isOrigin(r, p_column)) {
      continue;
    }
    applyCellFormat(r, p_column);
  }

  cursor.endEditBlock();
  return true;
}

QRect TablePreviewDocument::selectionRect(const QTextCursor &p_cursor) const {
  if (!m_table) {
    return QRect();
  }

  int firstRow = 0;
  int firstColumn = 0;
  int rowCount = 0;
  int columnCount = 0;
  if (p_cursor.hasComplexSelection()) {
    p_cursor.selectedTableCells(&firstRow, &rowCount, &firstColumn, &columnCount);
    if (firstRow < 0 || firstColumn < 0 || rowCount <= 0 || columnCount <= 0) {
      return QRect();
    }
    return QRect(firstColumn, firstRow, columnCount, rowCount);
  }

  const QTextTableCell cell = m_table->cellAt(p_cursor);
  if (!cell.isValid()) {
    return QRect();
  }

  // A caret resolves to its OWNING cell's whole box, not to one slot: that is
  // what makes "the cell under the caret" mean the same thing for a merged cell
  // as for a plain one.
  return QRect(cell.column(), cell.row(), qMax(1, cell.columnSpan()), qMax(1, cell.rowSpan()));
}

bool TablePreviewDocument::canMergeCells(const QTextCursor &p_cursor) const {
  if (!canReshape() || (!hasAdapter() && !m_markdown.canChangeSpans())) {
    return false;
  }

  const QRect rect = selectionRect(p_cursor);
  if (!rect.isValid() || (rect.width() <= 1 && rect.height() <= 1)) {
    return false;
  }

  if (rect.left() < 0 || rect.top() < 0 || rect.right() >= m_columnCount ||
      rect.bottom() >= m_rowCount) {
    return false;
  }

  // The header row is not an ordinary row: merging across the boundary would
  // make one cell both a header and a body cell, which neither
  // QTextTableFormat::headerRowCount() nor the serializer can express.
  if (rect.top() < m_headerRows && rect.bottom() >= m_headerRows) {
    return false;
  }

  // CONTAINMENT. QTextTable::mergeCells() silently refuses a request whose edge
  // cuts a cell, so every origin the rectangle touches must lie wholly inside
  // it -- otherwise mergeCells() below would clear the texts and then not
  // merge, erasing content and leaving metadata describing geometry that never
  // changed.
  for (int r = rect.top(); r <= rect.bottom(); ++r) {
    for (int c = rect.left(); c <= rect.right(); ++c) {
      const QTextTableCell cell = m_table->cellAt(r, c);
      if (!cell.isValid()) {
        return false;
      }
      const int originRow = cell.row();
      const int originColumn = cell.column();
      if (originRow < rect.top() || originColumn < rect.left() ||
          originRow + qMax(1, cell.rowSpan()) - 1 > rect.bottom() ||
          originColumn + qMax(1, cell.columnSpan()) - 1 > rect.right()) {
        return false;
      }
    }
  }

  return true;
}

bool TablePreviewDocument::mergeCells(const QTextCursor &p_cursor) {
  // Every precondition before the edit block opens, exactly as insertRow()
  // does, and exhaustive enough that Qt cannot refuse.
  if (!canMergeCells(p_cursor)) {
    return false;
  }

  const QRect rect = selectionRect(p_cursor);
  const TableGrid before = grid();

  // Decision D-k: the surviving text is the non-empty source texts in grid
  // order joined with one space. Read BEFORE anything is cleared.
  QStringList parts;
  for (int r = rect.top(); r <= rect.bottom(); ++r) {
    for (int c = rect.left(); c <= rect.right(); ++c) {
      if (!isOrigin(r, c)) {
        continue;
      }
      const QString &text = before.m_cells.at(r).at(c);
      if (!text.trimmed().isEmpty()) {
        parts.append(text);
      }
    }
  }
  const QString merged = parts.join(QLatin1Char(' '));

  QTextCursor cursor(m_doc.data());
  cursor.beginEditBlock();
  clearInlinePreviews();

  // Every selected origin is cleared, INCLUDING the top-left survivor: Qt's own
  // concatenation introduces paragraph breaks, so the merged content is written
  // from scratch afterwards.
  for (int r = rect.top(); r <= rect.bottom(); ++r) {
    for (int c = rect.left(); c <= rect.right(); ++c) {
      if (!isOrigin(r, c)) {
        continue;
      }
      const QTextTableCell cell = m_table->cellAt(r, c);
      if (!cell.isValid()) {
        continue;
      }
      QTextCursor cellCursor = cell.firstCursorPosition();
      cellCursor.setPosition(cell.lastCursorPosition().position(), QTextCursor::KeepAnchor);
      cellCursor.removeSelectedText();
    }
  }

  m_table->mergeCells(rect.top(), rect.left(), rect.height(), rect.width());

  const QTextTableCell survivor = m_table->cellAt(rect.top(), rect.left());
  const bool geometryOk = survivor.isValid() && survivor.row() == rect.top() &&
                          survivor.column() == rect.left() && survivor.rowSpan() == rect.height() &&
                          survivor.columnSpan() == rect.width();
  if (!geometryOk) {
    cursor.endEditBlock();
    // Recovery, not rollback: an edit block is not a transaction and this
    // document has no undo stack, so the only way back is to rebuild the table
    // exactly as it was. Unreachable in practice -- the containment preflight
    // is what makes Qt's refusal impossible -- but a merge that half happened
    // would silently destroy content.
    build(before);
    return false;
  }

  if (!merged.isEmpty()) {
    survivor.firstCursorPosition().insertText(merged);
  }

  // Metadata: the survivor keeps the top-left origin's verbatim tag, and every
  // covered cell's tag is dropped.
  for (int r = rect.top(); r <= rect.bottom(); ++r) {
    for (int c = rect.left(); c <= rect.right(); ++c) {
      if (r != rect.top() || c != rect.left()) {
        m_cellMeta[r][c].clear();
      }
    }
  }

  applyCellFormat(rect.top(), rect.left());

  if (!hasAdapter()) {
    m_markdown.merged();
  }

  noteStructuralChange();
  cursor.endEditBlock();
  return true;
}

bool TablePreviewDocument::canSplitCell(int p_row, int p_column) const {
  if (!canReshape() || p_row < 0 || p_column < 0 || p_row >= m_rowCount ||
      p_column >= m_columnCount || (!hasAdapter() && !m_markdown.canChangeSpans())) {
    return false;
  }

  const QTextTableCell cell = m_table->cellAt(p_row, p_column);
  return cell.isValid() && (cell.rowSpan() > 1 || cell.columnSpan() > 1);
}

bool TablePreviewDocument::splitCell(int p_row, int p_column) {
  if (!canSplitCell(p_row, p_column)) {
    return false;
  }

  const QTextTableCell cell = m_table->cellAt(p_row, p_column);
  const int originRow = cell.row();
  const int originColumn = cell.column();
  const int rowSpan = qMax(1, cell.rowSpan());
  const int colSpan = qMax(1, cell.columnSpan());

  QTextCursor cursor(m_doc.data());
  cursor.beginEditBlock();

  clearInlinePreviews();
  m_table->splitCell(originRow, originColumn, 1, 1);

  // Only the origin keeps its source tag. Every exposed slot is new.
  for (int r = originRow; r < originRow + rowSpan && r < m_cellMeta.size(); ++r) {
    for (int c = originColumn; c < originColumn + colSpan && c < m_cellMeta[r].size(); ++c) {
      if (r == originRow && c == originColumn) {
        continue;
      }
      m_cellMeta[r][c].clear();
    }
  }

  for (int r = originRow; r < originRow + rowSpan; ++r) {
    for (int c = originColumn; c < originColumn + colSpan; ++c) {
      if (isOrigin(r, c)) {
        applyCellFormat(r, c);
      }
    }
  }

  noteStructuralChange();
  cursor.endEditBlock();
  return true;
}

void TablePreviewDocument::applyPalette(const QPalette &p_palette) {

  if (!m_table) {
    return;
  }

  QTextTableFormat format = m_table->format().toTableFormat();
  // The only colour the table itself owns: everything else (text, selection,
  // the band behind it) is resolved from the palette by the paint path.
  const bool hasBorderColor =
      m_syntaxStyles.size() > Theme::TABLEBORDER &&
      m_syntaxStyles.at(Theme::TABLEBORDER).hasProperty(QTextFormat::ForegroundBrush);
  format.setBorderBrush(hasBorderColor ? m_syntaxStyles.at(Theme::TABLEBORDER).foreground()
                                       : p_palette.brush(QPalette::Text));
  m_table->setFormat(format);
  updateCellConcealment();
}

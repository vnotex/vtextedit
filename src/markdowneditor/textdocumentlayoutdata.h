#ifndef TEXTDOCUMENTLAYOUTDATA_H
#define TEXTDOCUMENTLAYOUTDATA_H

#include <QColor>
#include <QPointF>
#include <QRectF>
#include <QSharedPointer>
#include <QString>
#include <QTextLayout>

#include <vtextedit/textblockdata.h>

namespace vte {
// Denote the start and end position of a marker line.
struct Marker {
  QPointF m_start;
  QPointF m_end;
};

// How to draw a preview image.
struct ImagePaintData {
  // The rect to draw the image.
  QRectF m_rect;

  // Name of the image.
  QString m_name;

  // Forced background if valid.
  QColor m_backgroundColor;

  bool isValid() const { return !m_name.isEmpty(); }

  bool hasForcedBackground() const { return m_backgroundColor.isValid(); }
};

// Geometry reserved for one interactive preview widget.
struct WidgetPaintData {
  // Stable identity assigned by InteractivePreviewHost.
  quint64 m_id = 0;

  // The reserved rect. X is relative to the content origin and Y is the offset
  // within this block.
  QRectF m_rect;
};

// Block-local normalized run, independent of cached layout geometry.
struct ConcealedRange {
  int m_hiddenStart = 0;
  int m_hiddenEnd = 0;
  QString m_replacement;
  int m_group = -1;
  bool m_preserveLineHeight = false;
};

// A connected persistent marker cluster in block-relative source coordinates.
struct PersistentConcealSpan {
  int m_start = 0;
  int m_end = 0;
  int m_firstClosing = -1;
};

struct ConcealPaintData {
  int m_group = -1;
  int m_hiddenStart = 0;
  int m_hiddenEnd = 0;
  // Block-relative, just like the source QTextLine positions.
  QRectF m_rect;
  QSharedPointer<QTextLayout> m_layout;
};

// Data about a block layout.
struct BlockLayoutData {
  void reset() {
    m_offset = -1;
    m_xOffset = 0;
    m_rect = QRectF();
    m_markers.clear();
    m_images.clear();
    m_widgets.clear();
    m_concealMarkers.clear();
    m_concealPreflightMarkers.clear();
    m_collapsedFoldedHeader = false;
    m_collapsedHeaderDotRect = QRectF();
  }

  bool isNull() const { return m_rect.isNull(); }

  bool hasOffset() const { return m_offset > -1 && !m_rect.isNull(); }

  qreal top() const {
    Q_ASSERT(hasOffset());
    return m_offset;
  }

  qreal bottom() const {
    Q_ASSERT(hasOffset());
    return m_offset + m_rect.height();
  }

  QPointF origin() const { return QPointF(m_xOffset, m_offset); }

  static QSharedPointer<BlockLayoutData> get(const QTextBlock &p_block) {
    auto blockData = TextBlockData::get(p_block);
    auto data = blockData->getBlockLayoutData();
    if (!data) {
      data.reset(new BlockLayoutData());
      blockData->setBlockLayoutData(data);
    }
    return data;
  }

  // Indices into the layout's flat group array, including visible interior
  // dependency blocks. Survive geometry resets, never a new snapshot.
  QVector<int> m_concealGroups;
  // Block-local [start, end) spans of `<br>` tags that force visual line breaks
  // in table mode without inserting source line separators. Guarded by
  // m_lineBreaksRevision so stale offsets are never applied after an edit.
  QVector<md::ElementRegion> m_lineBreaks;
  int m_lineBreaksRevision = -1;
  // Source-derived cursor intervals survive geometry resets; rebuilt lazily.
  QVector<PersistentConcealSpan> m_persistentConcealSpans;
  quint64 m_persistentConcealGeneration = 0;
  QVector<ConcealPaintData> m_concealMarkers;
  // Retain shaped replacements only across the atomic preflight/layout pass.
  QVector<ConcealPaintData> m_concealPreflightMarkers;

  // Remember the ordinary cache policy while synthetic glyphs require caching.
  bool m_concealOwnsCache = false;
  bool m_sourceCacheEnabled = false;

  // Whether this block renders as a collapsed folded-preview header (single dot).
  bool m_collapsedFoldedHeader = false;
  QRectF m_collapsedHeaderDotRect;

  // X/Y offset of this block in document coordinates.
  // m_offset == -1 for invalid.
  qreal m_offset = -1;
  qreal m_xOffset = 0;

  // The bounding rect of this block, including the margins.
  // Null for invalid.
  QRectF m_rect;

  // Markers to draw for this block.
  // Y is the offset within this block.
  QVector<Marker> m_markers;

  // Images to draw for this block.
  // Y is the offset within this block.
  QVector<ImagePaintData> m_images;

  // Geometry reserved for interactive preview widgets anchored to this block.
  // Y is the offset within this block.
  QVector<WidgetPaintData> m_widgets;
};

} // namespace vte
#endif // TEXTDOCUMENTLAYOUTDATA_H

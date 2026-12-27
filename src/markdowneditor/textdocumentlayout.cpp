#include "textdocumentlayout.h"

#include <QDebug>
#include <QFont>
#include <QFontMetrics>
#include <QInputMethodEvent>
#include <QLoggingCategory>
#include <QPainter>
#include <QPointF>
#include <QPointer>
#include <QTextBlock>
#include <QTextBoundaryFinder>
#include <QTextDocument>
#include <QTextEdit>
#include <QTextFrame>
#include <QTextLayout>
#include <QTextTable>
#include <QTextTableCell>
#include <QTimer>
#include <QVarLengthArray>

#include <private/qfontengine_p.h>
#include <private/qtextengine_p.h>

#include <algorithm>
#include <cmath>

#include <texteditor/extraselectionmgr.h>

#include <vtextedit/previewdata.h>
#include <vtextedit/textblockdata.h>

#include "documentresourcemgr.h"
#include "markdownfoldingprovider.h"
#include "markdownhighlightblockdata.h"

using namespace vte;

namespace {
// Layout self-healing, reported once per pass. Declared here rather than in
// previewlogging.h because this translation unit is compiled on its own by
// tests/test_markdownfolding, which does not build the preview logging unit.
//
// QtWarningMsg for the same reason the preview categories use it: an embedding
// application must not get a trace it never asked for.
Q_LOGGING_CATEGORY(layoutRepairLog, "vte.layout.repair", QtWarningMsg)

// Where the interactive preview bands end up: the reservation inside the block,
// the block offset it is anchored to, and the document rects published from the
// two together. Same translation-unit-local reasoning as above.
//
//   QT_LOGGING_RULES="vte.layout.geometry=true"
Q_LOGGING_CATEGORY(layoutGeometryLog, "vte.layout.geometry", QtWarningMsg)

// This property belongs only to this adapter, never to syntax highlighting.
constexpr int c_concealFormatProperty = QTextFormat::UserProperty + 0x5654;

bool graphemeBoundary(const QTextBlock &p_block, int p_position) {
  const int column = p_position - p_block.position();
  if (column < 0 || column >= p_block.length()) {
    return false;
  }
  QTextBoundaryFinder finder(QTextBoundaryFinder::Grapheme, p_block.text());
  finder.setPosition(column);
  return finder.isAtBoundary();
}

QVector<QTextLayout::FormatRange> sourceFormats(QTextLayout *p_layout) {
  auto formats = p_layout->formats();
  formats.erase(std::remove_if(formats.begin(), formats.end(),
                               [](const QTextLayout::FormatRange &p_range) {
                                 return p_range.format.hasProperty(c_concealFormatProperty);
                               }),
                formats.end());
  return formats;
}

// Additional formats and QTextLine positions include the temporary IME insertion;
// conceal ownership and cached marker spans always remain source-indexed.
int concealLayoutPosition(const QTextLayout *p_layout, int p_position, bool p_end = false) {
  const int insertion = p_layout->preeditAreaPosition();
  return p_position + (insertion >= 0 && (p_end ? p_position > insertion : p_position >= insertion)
                           ? p_layout->preeditAreaText().size()
                           : 0);
}

QString sourceText(QTextDocument *p_document, int p_start, int p_end) {
  QTextCursor cursor(p_document);
  cursor.setPosition(p_start);
  cursor.setPosition(p_end, QTextCursor::KeepAnchor);
  return cursor.selectedText();
}

bool sourceTextMatches(const QTextDocument *p_document, int p_start, const QString &p_text) {
  if (p_start < 0 || p_text.size() > p_document->characterCount() - 1 - p_start) {
    return false;
  }
  for (int i = 0; i < p_text.size(); ++i) {
    if (p_document->characterAt(p_start + i) != p_text.at(i)) {
      return false;
    }
  }
  return true;
}

void mergeSourceRanges(QVector<md::ElementRegion> &p_ranges) {
  std::sort(p_ranges.begin(), p_ranges.end(),
            [](const auto &p_a, const auto &p_b) { return p_a.m_startPos < p_b.m_startPos; });
  int count = 0;
  for (const auto &range : p_ranges) {
    if (count && range.m_startPos <= p_ranges.at(count - 1).m_endPos) {
      p_ranges[count - 1].m_endPos = qMax(p_ranges.at(count - 1).m_endPos, range.m_endPos);
    } else {
      p_ranges[count++] = range;
    }
  }
  p_ranges.resize(count);
}

// The inclusive end is needed for inside affinity. Ordinary span coverage
// checks that same end exclusively, without a second interval lookup.
PersistentConcealSpan persistentConcealClusterAt(const QVector<PersistentConcealSpan> &p_spans,
                                                 int p_position) {
  auto it = std::upper_bound(
      p_spans.cbegin(), p_spans.cend(), p_position,
      [](int p_pos, const PersistentConcealSpan &p_span) { return p_pos < p_span.m_start; });
  if (it == p_spans.cbegin()) {
    return {};
  }
  --it;
  return p_position <= it->m_end ? *it : PersistentConcealSpan{};
}

struct ConcealSourceChange {
  int m_position;
  int m_removed;
  int m_added;
};

void setConcealCachePolicy(QTextLayout *p_layout, BlockLayoutData &p_data, bool p_enabled) {
  if (p_enabled) {
    if (!p_data.m_concealOwnsCache) {
      p_data.m_sourceCacheEnabled = p_layout->cacheEnabled();
      p_data.m_concealOwnsCache = true;
    }
    p_layout->setCacheEnabled(true);
  } else if (p_data.m_concealOwnsCache) {
    p_layout->setCacheEnabled(p_data.m_sourceCacheEnabled);
    p_data.m_concealOwnsCache = false;
  }
}

// Only cached glyphs and temporary line-breaking attributes change. The engine's
// document block, source string, bidi analysis and UTF-16 coordinates stay intact.
class ConcealGlyphAdapter {
public:
  ConcealGlyphAdapter(QTextLayout *p_layout, const QVector<ConcealedRange> &p_ranges,
                      const QVector<QTextLayout::FormatRange> &p_overlays, QPaintDevice *p_device,
                      BlockLayoutData &p_data, int p_sourceLength, bool p_preflight = false,
                      const QVector<md::ElementRegion> &p_forcedBreaks = {})
      : m_engine(p_layout->engine()), m_layout(p_layout) {
    auto combined = sourceFormats(p_layout);
    for (auto overlay : p_overlays) {
      const int end = concealLayoutPosition(p_layout, overlay.start + overlay.length, true);
      overlay.start = concealLayoutPosition(p_layout, overlay.start);
      overlay.length = end - overlay.start;
      combined.append(overlay);
    }
    int identity = 2;
    for (const auto &range : p_ranges) {
      QTextLayout::FormatRange overlay;
      overlay.start = concealLayoutPosition(p_layout, range.m_hiddenStart);
      overlay.length = concealLayoutPosition(p_layout, range.m_hiddenEnd, true) - overlay.start;
      // Unique properties force item boundaries even for adjacent runs with
      // identical source formatting. They never reach the document formats.
      overlay.format.setProperty(c_concealFormatProperty, identity++);
      combined.append(overlay);
    }
    for (const auto &br : p_forcedBreaks) {
      if (br.m_startPos < 0 || br.m_endPos <= br.m_startPos || br.m_endPos >= p_sourceLength) {
        continue;
      }
      QTextLayout::FormatRange overlay;
      overlay.start = concealLayoutPosition(p_layout, br.m_startPos);
      overlay.length = concealLayoutPosition(p_layout, br.m_endPos, true) - overlay.start;
      if (overlay.length > 0) {
        overlay.format.setProperty(c_concealFormatProperty, identity++);
        combined.append(overlay);
      }
    }
    if (combined != p_layout->formats()) {
      m_engine->setFormats(combined);
    }
    p_layout->beginLayout();
    if (p_ranges.isEmpty()) {
      setConcealCachePolicy(p_layout, p_data, false);
      return;
    }
    const bool haveAttributes = m_engine->attributes() != nullptr;
    int glyphCount = 0;
    int hiddenCharacters = 0;
    bool emptyDisplay = true;
    int runIndex = 0;
    for (const auto &range : p_ranges) {
      hiddenCharacters += range.m_hiddenEnd - range.m_hiddenStart;
      emptyDisplay &= range.m_replacement.isEmpty();
      const ConcealPaintData *prepared = nullptr;
      if (!p_preflight && runIndex < p_data.m_concealPreflightMarkers.size()) {
        const auto &candidate = p_data.m_concealPreflightMarkers.at(runIndex);
        if (candidate.m_group == range.m_group && candidate.m_hiddenStart == range.m_hiddenStart &&
            candidate.m_hiddenEnd == range.m_hiddenEnd) {
          prepared = &candidate;
        }
      }
      ++runIndex;
      Patch patch;
      if (!haveAttributes || !prepare(range, p_device, patch, prepared) ||
          patch.m_blankGlyphs.size() >= INT_MAX - glyphCount) {
        m_failedGroups.append(range.m_group);
        continue;
      }
      glyphCount += patch.m_blankGlyphs.size() + 1;
      m_patches.append(std::move(patch));
    }
    if (m_failedGroups.isEmpty() && !m_engine->ensureSpace(glyphCount)) {
      for (const auto &range : p_ranges) {
        m_failedGroups.append(range.m_group);
      }
    }
    if (p_preflight || !m_failedGroups.isEmpty()) {
      if (p_preflight && m_failedGroups.isEmpty()) {
        p_data.m_concealPreflightMarkers.reserve(m_patches.size());
        for (const auto &patch : m_patches) {
          p_data.m_concealPreflightMarkers.append(patch.m_paint);
        }
      }
      m_patches.clear();
      return;
    }
    // The block's source length excludes the synthetic paragraph separator.
    emptyDisplay &= hiddenCharacters == p_sourceLength && p_layout->preeditAreaText().isEmpty();
    p_data.m_concealPreflightMarkers.clear();
    setConcealCachePolicy(p_layout, p_data, true);
    for (auto &patch : m_patches) {
      const auto &range = patch.m_range;
      const auto *attributes = m_engine->attributes();
      patch.m_sourceAttributes.reserve(range.m_hiddenEnd - range.m_hiddenStart);
      for (int pos = range.m_hiddenStart; pos < range.m_hiddenEnd; ++pos) {
        patch.m_sourceAttributes.append(attributes[pos]);
      }
      for (int item = patch.m_firstItem; item <= patch.m_lastItem; ++item) {
        auto &si = m_engine->layoutData->items[item];
        const bool first = item == patch.m_firstItem;
        si.glyph_data_offset = m_engine->layoutData->used;
        si.num_glyphs = first ? 2 : 1;
        m_engine->layoutData->used += si.num_glyphs;
        si.analysis.flags = QScriptAnalysis::None;
        const auto markerLine =
            patch.m_paint.m_layout ? patch.m_paint.m_layout->lineAt(0) : QTextLine();
        si.width = first && markerLine.isValid() ? QFixed::fromReal(markerLine.horizontalAdvance())
                                                 : QFixed();
        si.ascent =
            first && markerLine.isValid() ? QFixed::fromReal(markerLine.ascent()) : QFixed();
        si.descent =
            first && markerLine.isValid() ? QFixed::fromReal(markerLine.descent()) : QFixed();
        si.leading = first && markerLine.isValid()
                         ? QFixed::fromReal(qMax<qreal>(0, markerLine.leading()))
                         : QFixed();
        if ((emptyDisplay || range.m_preserveLineHeight) && first) {
          // A completely hidden paragraph (or a concealed-only line from `<br><br>`)
          // still needs native line metrics so the line does not collapse to 0px.
          auto *fontEngine = m_engine->fontEngine(si);
          si.ascent = fontEngine->ascent();
          si.descent = fontEngine->descent();
          si.leading = fontEngine->leading();
        }
        auto glyphs = m_engine->shapedGlyphs(&si);
        glyphs.clear();
        glyphs.glyphs[0] = patch.m_blankGlyphs.at(item - patch.m_firstItem);
        glyphs.attributes[0].clusterStart = true;
        if (first) {
          // Qt's literal SoftHyphen path reads the leading glyph's advance;
          // reserve replacement width on a continuation of that same cluster.
          glyphs.glyphs[1] = glyphs.glyphs[0];
          glyphs.advances[1] = si.width;
        }
        auto *clusters = m_engine->logClusters(&si);
        std::fill(clusters, clusters + m_engine->length(item), 0);
      }
    }
    suppressBreaks();
  }

  const QVector<int> &failedGroups() const { return m_failedGroups; }

  ~ConcealGlyphAdapter() { restoreAttributes(); }

  void restoreAttributes() {
    if (m_restored || m_patches.isEmpty()) {
      return;
    }
    // Shaping ordinary items can have reallocated the engine buffer.
    auto *attributes = const_cast<QCharAttributes *>(m_engine->attributes());
    for (const auto &patch : m_patches) {
      std::copy(patch.m_sourceAttributes.cbegin(), patch.m_sourceAttributes.cend(),
                attributes + patch.m_range.m_hiddenStart);
    }
    m_restored = true;
  }

  QVector<ConcealPaintData> paintData(QTextLayout *p_layout) {
    QVector<ConcealPaintData> result;
    result.reserve(m_patches.size());
    for (auto &patch : m_patches) {
      const auto line = p_layout->lineForTextPosition(patch.m_range.m_hiddenStart);
      if (!line.isValid()) {
        continue;
      }
      // Reproduce the engine's visual item walk, not cursorToX() at a bidi
      // boundary (which deliberately prefers the paragraph-direction neighbor).
      const auto &sl = m_engine->lines.at(line.lineNumber());
      m_engine->shapeLine(sl);
      const int first = m_engine->findItem(sl.from);
      const int end = sl.from + sl.length + sl.trailingSpaces;
      const int last = m_engine->findItem(end - 1, first);
      QVector<int> order(last - first + 1);
      QVector<quint8> levels(order.size());
      for (int i = 0; i < order.size(); ++i) {
        levels[i] = m_engine->layoutData->items.at(first + i).analysis.bidiLevel;
      }
      QTextEngine::bidiReorder(order.size(), levels.constData(), order.data());
      QFixed x = sl.x + m_engine->alignLine(sl);
      for (int visual : order) {
        const int item = first + visual;
        const auto &si = m_engine->layoutData->items.at(item);
        if (item == patch.m_firstItem) {
          patch.m_paint.m_rect = QRectF(x.toReal(), line.y(), si.width.toReal(), line.height());
          // Give marker selections the whole reserved line-height rectangle.
          // Replacement glyphs retain their font and share the source baseline.
          if (patch.m_paint.m_layout) {
            auto *markerEngine = patch.m_paint.m_layout->engine();
            markerEngine->lines[0].ascent = sl.ascent;
            markerEngine->lines[0].descent = sl.descent;
            markerEngine->lines[0].leading = sl.leading;
          }
          result.append(std::move(patch.m_paint));
          break;
        }
        if (si.analysis.flags >= QScriptAnalysis::TabOrObject) {
          x += si.width;
          continue;
        }
        const int length = m_engine->length(item);
        const int from = qMax(sl.from, si.position) - si.position;
        const int to = qMin(end - si.position, length);
        const auto *clusters = m_engine->logClusters(&si);
        const auto glyphs = m_engine->shapedGlyphs(&si);
        const int glyphEnd = to == length ? si.num_glyphs : clusters[to];
        for (int glyph = clusters[from]; glyph < glyphEnd; ++glyph) {
          x += glyphs.effectiveAdvance(glyph);
        }
      }
    }
    return result;
  }

private:
  struct Patch {
    ConcealedRange m_range;
    ConcealPaintData m_paint;
    int m_firstItem = -1;
    int m_lastItem = -1;
    QVector<glyph_t> m_blankGlyphs;
    QVector<QCharAttributes> m_sourceAttributes;
  };

  bool prepare(const ConcealedRange &p_range, QPaintDevice *p_device, Patch &p_patch,
               const ConcealPaintData *p_prepared) {
    p_patch.m_range = p_range;
    auto &range = p_patch.m_range;
    range.m_hiddenStart = concealLayoutPosition(m_layout, p_range.m_hiddenStart);
    range.m_hiddenEnd = concealLayoutPosition(m_layout, p_range.m_hiddenEnd, true);
    p_patch.m_firstItem = m_engine->findItem(range.m_hiddenStart);
    p_patch.m_lastItem = m_engine->findItem(range.m_hiddenEnd - 1, p_patch.m_firstItem);
    if (p_patch.m_firstItem < 0 || p_patch.m_lastItem < p_patch.m_firstItem ||
        m_engine->layoutData->items.at(p_patch.m_firstItem).position != range.m_hiddenStart ||
        m_engine->layoutData->items.at(p_patch.m_lastItem).position +
                m_engine->length(p_patch.m_lastItem) !=
            range.m_hiddenEnd) {
      return false;
    }
    const auto &first = m_engine->layoutData->items.at(p_patch.m_firstItem);
    QSharedPointer<QTextLayout> marker;
    if (p_prepared) {
      marker = p_prepared->m_layout;
    } else if (!p_range.m_replacement.isEmpty()) {
      const QFont font = m_engine->font(first);
      QTextCharFormat format = m_engine->format(&first);
      format.clearProperty(c_concealFormatProperty);
      format.setFont(font);
      format.setVerticalAlignment(QTextCharFormat::AlignNormal);
      marker = QSharedPointer<QTextLayout>::create(p_range.m_replacement, font, p_device);
      QTextOption option;
      option.setWrapMode(QTextOption::NoWrap);
      option.setTextDirection(first.analysis.bidiLevel % 2 ? Qt::RightToLeft : Qt::LeftToRight);
      marker->setTextOption(option);
      marker->setFormats({{0, int(p_range.m_replacement.size()), format}});
      marker->setCacheEnabled(true);
      marker->beginLayout();
      // Neutral replacement items inherit the source script's fallback font;
      // real scripts in arbitrary replacements keep their own itemization.
      if (first.analysis.script < QChar::ScriptCount) {
        for (auto &item : marker->engine()->layoutData->items) {
          if (item.analysis.script == QChar::Script_Common ||
              item.analysis.script == QChar::Script_Inherited) {
            item.analysis.script = first.analysis.script;
          }
        }
      }
      auto line = marker->createLine();
      if (line.isValid()) {
        line.setNumColumns(p_range.m_replacement.size());
      }
      marker->endLayout();
      if (!line.isValid() || line.textLength() != p_range.m_replacement.size() ||
          !qIsFinite(line.horizontalAdvance()) || line.horizontalAdvance() < 0 ||
          line.horizontalAdvance() >= INT_MAX / 128 || !qIsFinite(line.height()) ||
          line.height() <= 0 || line.height() >= INT_MAX / 128) {
        return false;
      }
    }
    for (int item = p_patch.m_firstItem; item <= p_patch.m_lastItem; ++item) {
      auto &si = m_engine->layoutData->items[item];
      // Use the engine which will paint the synthetic item, not a SmallCaps
      // scaled engine or the source tab/object branch. Keep bidi levels intact.
      const auto flags = si.analysis.flags;
      si.analysis.flags = QScriptAnalysis::None;
      const auto glyph = m_engine->fontEngine(si)->glyphIndex(0x20);
      si.analysis.flags = flags;
      if (!glyph) {
        return false;
      }
      p_patch.m_blankGlyphs.append(glyph);
    }
    p_patch.m_paint.m_group = p_range.m_group;
    p_patch.m_paint.m_hiddenStart = p_range.m_hiddenStart;
    p_patch.m_paint.m_hiddenEnd = p_range.m_hiddenEnd;
    p_patch.m_paint.m_layout = std::move(marker);
    return true;
  }

  void suppressBreaks() {
    auto *attributes = const_cast<QCharAttributes *>(m_engine->attributes());
    for (const auto &patch : m_patches) {
      const auto &range = patch.m_range;
      for (int pos = range.m_hiddenStart; pos < range.m_hiddenEnd; ++pos) {
        // A space at the first hidden position also belongs to the marker,
        // not to Qt's separately accumulated/trimmable whitespace run.
        attributes[pos].whiteSpace = false;
        if (pos > range.m_hiddenStart) {
          attributes[pos].graphemeBoundary = false;
          attributes[pos].lineBreak = false;
          attributes[pos].mandatoryBreak = false;
        }
      }
    }
  }

  QTextEngine *m_engine = nullptr;
  QTextLayout *m_layout = nullptr;
  QVector<Patch> m_patches;
  QVector<int> m_failedGroups;
  bool m_restored = false;
};

// Enforces `<br>` line breaks natively inside Qt's QTextLine::setLineWidth()
// without truncating or reallocating against a shortened string.
//
// Before the first line is laid out:
// 1. `m_engine->attributes()` and `m_engine->shape(i)` run on the COMPLETE
//    string and items, so `haveCharAttributes` and `LayoutData` glyph buffers
//    are sized and populated once for the entire block (no reallocation can
//    occur while a segment boundary is clamped).
// 2. Each `<br>` break position lands on an exact item boundary (guaranteed by
//    `ConcealGlyphAdapter`'s format-boundary overlays installed before
//    `beginLayout()`).
// 3. One O(N) snapshot of the full string and pre-shaped items is taken;
//    `ld->items` then grows monotonically one segment at a time (O(N) total
//    appends across the entire block) while `ld->string` uses a zero-copy
//    `QString::fromRawData` view into `m_savedString`.
class ForcedLineBreakAdapter {
public:
  ForcedLineBreakAdapter(QTextLayout *p_layout, const QVector<md::ElementRegion> &p_breaks,
                         int p_sourceLength)
      : m_engine(p_layout->engine()) {
    if (p_breaks.isEmpty() || p_sourceLength <= 0 || !m_engine || !m_engine->layoutData) {
      return;
    }
    auto *ld = m_engine->layoutData;
    const int layoutLength = ld->string.size();
    m_breakPositions.reserve(p_breaks.size());
    for (const auto &br : p_breaks) {
      if (br.m_startPos < 0 || br.m_endPos <= br.m_startPos || br.m_endPos >= p_sourceLength) {
        continue;
      }
      const int pos = concealLayoutPosition(p_layout, br.m_endPos, true);
      if (pos > 0 && pos < layoutLength) {
        m_breakPositions.append(pos);
      }
    }
    if (m_breakPositions.isEmpty()) {
      return;
    }
    std::sort(m_breakPositions.begin(), m_breakPositions.end());
    m_breakPositions.erase(std::unique(m_breakPositions.begin(), m_breakPositions.end()),
                           m_breakPositions.end());

    // Compute character attributes and shape EVERY item against the COMPLETE
    // string before any segment bounding begins.
    if (!m_engine->attributes()) {
      m_breakPositions.clear();
      return;
    }
    const int totalItems = ld->items.size();
    for (int i = 0; i < totalItems; ++i) {
      m_engine->shape(i);
    }
    // Reserve spare glyph capacity while the complete string is still installed
    // so QTextEngine::shapeLine()'s tab branch (ensureSpace(1)) cannot trigger
    // LayoutData::reallocate() while ld->string is clamped to a segment.
    if (!m_engine->ensureSpace(1)) {
      m_breakPositions.clear();
      return;
    }
    QVector<int> validBreaks;
    QVector<int> breakItems;
    validBreaks.reserve(m_breakPositions.size());
    breakItems.reserve(m_breakPositions.size());
    for (int pos : std::as_const(m_breakPositions)) {
      const int item = m_engine->findItem(pos);
      if (item > 0 && item < totalItems && ld->items[item].position == pos) {
        validBreaks.append(pos);
        breakItems.append(item);
      }
    }
    m_breakPositions = std::move(validBreaks);
    m_breakItems = std::move(breakItems);
    if (m_breakPositions.isEmpty()) {
      return;
    }

    m_savedString = ld->string;
    m_savedItems = ld->items;
    m_active = true;
    m_exposedItems = 0;
    ld->items.clear();
    advanceToSegment(0);
  }

  ~ForcedLineBreakAdapter() { restore(); }

  void layoutLine(QTextLine &p_line, qreal p_availableWidth) {
    if (!m_active) {
      p_line.setLineWidth(p_availableWidth);
      return;
    }
    const int lineStart = p_line.textStart();
    while (m_segmentIdx < m_breakPositions.size() &&
           m_breakPositions.at(m_segmentIdx) <= lineStart) {
      ++m_segmentIdx;
    }
    advanceToSegment(m_segmentIdx);
    p_line.setLineWidth(p_availableWidth);
    // Use QScriptLine::from + length + trailingSpaces (Qt's own createLine()
    // progression) rather than QTextLine::textLength(), which subtracts 1 on
    // the last line when ShowLineAndParagraphSeparators is enabled.
    const auto &sl = m_engine->lines.at(p_line.lineNumber());
    const int consumedEnd = sl.from + sl.length + sl.trailingSpaces;
    if (m_segmentIdx < m_breakPositions.size() &&
        consumedEnd >= m_breakPositions.at(m_segmentIdx)) {
      ++m_segmentIdx;
      advanceToSegment(m_segmentIdx);
    }
  }

  void restore() {
    if (!m_active) {
      return;
    }
    auto *ld = m_engine->layoutData;
    ld->string = m_savedString;
    ld->items = m_savedItems;
    m_active = false;
  }

private:
  void advanceToSegment(int p_segmentIdx) {
    auto *ld = m_engine->layoutData;
    const int targetLen = (p_segmentIdx < m_breakPositions.size())
                              ? m_breakPositions.at(p_segmentIdx)
                              : m_savedString.size();
    const int targetItems =
        (p_segmentIdx < m_breakItems.size()) ? m_breakItems.at(p_segmentIdx) : m_savedItems.size();
    if (targetItems > m_exposedItems) {
      ld->items.reserve(targetItems);
      for (int i = m_exposedItems; i < targetItems; ++i) {
        ld->items.append(m_savedItems.at(i));
      }
      m_exposedItems = targetItems;
    }
    ld->string = QString::fromRawData(m_savedString.constData(), targetLen);
  }

  QTextEngine *m_engine = nullptr;
  QVector<int> m_breakPositions;
  QVector<int> m_breakItems;
  QString m_savedString;
  QScriptItemArray m_savedItems;
  int m_segmentIdx = 0;
  int m_exposedItems = 0;
  bool m_active = false;
};
} // namespace

const int TextDocumentLayout::c_markerThickness = 2;

const int TextDocumentLayout::c_maxInlineImageHeight = 400;

const int TextDocumentLayout::c_imagePadding = 2;

const int TextDocumentLayout::c_cursorGeometryWidth = 4;

const int TextDocumentLayout::c_widgetPreviewPadding = 2;

static bool realEqual(qreal p_a, qreal p_b) { return qAbs(p_a - p_b) < 1e-8; }

TextDocumentLayout::PassGuard::~PassGuard() {
  Q_ASSERT(m_layout->m_passDepth > 0);
  if (--m_layout->m_passDepth > 0) {
    // An outer pass is still running, so the document is still off limits.
    return;
  }

  if (m_layout->m_idleNotificationOwed) {
    m_layout->m_idleNotificationOwed = false;
    // Only arms timers on the other side; see becameIdle()'s contract.
    emit m_layout->becameIdle();
  }
  if (m_layout->m_concealGeometryChanged && m_layout->m_pendingConcealBlocks.isEmpty() &&
      !m_layout->m_hasDeferredConcealment && !m_layout->m_hasDeferredConcealCursor) {
    m_layout->m_concealGeometryChanged = false;
    emit m_layout->concealmentChanged();
  }
}

TextDocumentLayout::TextDocumentLayout(QTextDocument *p_doc, DocumentResourceMgr *p_resourceMgr)
    : QAbstractTextDocumentLayout(p_doc), m_margin(p_doc->documentMargin()),
      m_resourceMgr(p_resourceMgr) {
  m_concealSourceRevision = p_doc->revision();
  m_concealCharacterCount = p_doc->characterCount();
  // Track source before the highlighter can trigger layout with a coalesced
  // formatting change. documentChanged() is too late to map source positions.
  connect(p_doc, &QTextDocument::contentsChange, this, &TextDocumentLayout::updateConcealSource);
  connect(p_doc, &QTextDocument::contentsChanged, this, [this]() { m_concealImeEdit = {}; });

  connect(this, &TextDocumentLayout::becameIdle, this, [this]() {
    if ((m_pendingConcealBlocks.isEmpty() && !m_hasDeferredConcealment &&
         !m_hasDeferredConcealCursor) ||
        m_concealTimerPending) {
      return;
    }
    m_concealTimerPending = true;
    QTimer::singleShot(0, this, [this]() {
      m_concealTimerPending = false;
      flushConcealRelayout();
    });
  });
}

TextDocumentLayout::ConcealSnapshot
TextDocumentLayout::buildConcealSnapshot(QTextDocument *p_doc, const md::ConcealRanges &p_ranges,
                                         const MarkdownConcealRules &p_rules,
                                         const QTextCharFormat &p_compactFormat) {
  ConcealSnapshot snapshot;
  if (!p_doc || p_rules.isEmpty() || p_ranges.isEmpty()) {
    return snapshot;
  }

  const int documentEnd = p_doc->characterCount() - 1;
  snapshot.m_groups.reserve(p_ranges.m_elements.size());
  snapshot.m_runs.reserve(p_ranges.m_spans.size() + p_ranges.m_elements.size());
  std::array<int, static_cast<size_t>(MarkdownConcealElement::Count)> replacementLengths;
  replacementLengths.fill(-1);
  QTextBlock previousBlock;
  QTextBoundaryFinder finder;
  for (const auto &range : p_ranges.m_elements) {
    const auto *rule = p_rules.get(range.m_element);
    if (!rule || range.m_startPos < 0 || range.m_endPos <= range.m_startPos ||
        range.m_endPos > documentEnd) {
      continue;
    }
    ConcealGroup group;
    group.m_start = group.m_revealStart = range.m_startPos;
    group.m_end = group.m_revealEnd = range.m_endPos;
    group.m_firstRun = snapshot.m_runs.size();
    if (const auto *shorten = std::get_if<MarkdownConcealShortenDestination>(rule)) {
      if (shorten->m_keepPrefix < 0 || shorten->m_keepSuffix < 0) {
        continue;
      }
      auto &replacementLength = replacementLengths[static_cast<size_t>(range.m_element)];
      if (replacementLength == -1) {
        replacementLength = 0;
        for (const auto ch : shorten->m_replacement) {
          if (ch.isNull() || ch == QLatin1Char('\n') || ch == QLatin1Char('\r') ||
              ch == QChar::ParagraphSeparator || ch == QChar::LineSeparator) {
            replacementLength = -2;
            break;
          }
        }
        if (replacementLength == 0) {
          QTextBoundaryFinder marker(QTextBoundaryFinder::Grapheme, shorten->m_replacement);
          while (marker.toNextBoundary() >= 0) {
            ++replacementLength;
          }
        }
      }
      if (replacementLength < 0) {
        continue;
      }
      const qint64 minimumLength =
          qMax<qint64>(qMax(0, shorten->m_threshold),
                       qint64(shorten->m_keepPrefix) + shorten->m_keepSuffix + replacementLength);
      if (minimumLength >= range.m_endPos - range.m_startPos) {
        continue;
      }
      const auto block = p_doc->findBlock(range.m_startPos);
      if (!block.isValid() || range.m_endPos - block.position() > block.length() - 1) {
        continue;
      }
      if (block != previousBlock) {
        finder = QTextBoundaryFinder(QTextBoundaryFinder::Grapheme, block.text());
        previousBlock = block;
      }
      const int start = range.m_startPos - block.position();
      const int end = range.m_endPos - block.position();
      finder.setPosition(end);
      if (!finder.isAtBoundary()) {
        continue;
      }
      finder.setPosition(start);
      if (!finder.isAtBoundary()) {
        continue;
      }
      int length = 0;
      while (finder.position() < end && length <= minimumLength) {
        if (finder.toNextBoundary() < 0) {
          break;
        }
        ++length;
      }
      if (length <= minimumLength) {
        continue;
      }
      finder.setPosition(start);
      for (int i = 0; i < shorten->m_keepPrefix; ++i) {
        finder.toNextBoundary();
      }
      const int hiddenStart = block.position() + finder.position();
      finder.setPosition(end);
      for (int i = 0; i < shorten->m_keepSuffix; ++i) {
        finder.toPreviousBoundary();
      }
      snapshot.m_runs.append(
          {hiddenStart, int(block.position() + finder.position()), shorten->m_replacement});
      group.m_format = p_compactFormat;
      group.m_tooltip = true;
    } else {
      if (range.m_firstSpan < 0 || range.m_spanCount <= 0 ||
          range.m_firstSpan > p_ranges.m_spans.size() ||
          range.m_spanCount > p_ranges.m_spans.size() - range.m_firstSpan) {
        continue;
      }
      bool valid = true;
      for (int i = 0; i < range.m_spanCount; ++i) {
        const auto &span = p_ranges.m_spans.at(range.m_firstSpan + i);
        if (span.m_startPos < range.m_startPos || span.m_endPos > range.m_endPos ||
            span.m_endPos <= span.m_startPos) {
          valid = false;
          break;
        }
        snapshot.m_runs.append({span.m_startPos, span.m_endPos, {}});
      }
      if (!valid) {
        snapshot.m_runs.resize(group.m_firstRun);
        continue;
      }
      group.m_revealAtEnd = true;
      group.m_keepHidden = std::get<MarkdownConcealHideSyntax>(*rule).m_keepHidden;
    }
    group.m_runCount = snapshot.m_runs.size() - group.m_firstRun;
    snapshot.m_groups.append(std::move(group));
  }
  return snapshot;
}

void TextDocumentLayout::setConcealment(const ConcealSnapshot &p_snapshot) {
  if (isBusy()) {
    m_deferredConcealment = p_snapshot;
    m_deferredConcealRevision = document()->revision();
    m_hasDeferredConcealment = true;
    requestIdleNotification();
    return;
  }
  ++m_persistentConcealGeneration;
  m_hasDeferredConcealment = false;
  m_deferredConcealment = {};
  m_deferredConcealRevision = -1;
  struct ConcealBlockSignature {
    int m_groupIndex = -1;
    int m_start = 0;
    int m_end = 0;
    int m_revealStart = 0;
    int m_revealEnd = 0;
    bool m_revealAtEnd = false;
    bool m_keepHidden = false;
    bool m_tooltip = false;
    QString m_replacement;
    QTextCharFormat m_format;
    bool operator==(const ConcealBlockSignature &p_other) const {
      return m_groupIndex == p_other.m_groupIndex && m_start == p_other.m_start &&
             m_end == p_other.m_end && m_revealStart == p_other.m_revealStart &&
             m_revealEnd == p_other.m_revealEnd && m_revealAtEnd == p_other.m_revealAtEnd &&
             m_keepHidden == p_other.m_keepHidden && m_tooltip == p_other.m_tooltip &&
             m_replacement == p_other.m_replacement && m_format == p_other.m_format;
    }
  };
  QHash<int, QVector<ConcealBlockSignature>> oldActiveSignatures;
  QVector<TrackedConcealBlock> oldBlocks;
  oldBlocks.reserve(m_concealBlocks.size());
  for (const auto &entry : m_concealBlocks) {
    if (!entry.isLive()) {
      continue;
    }
    oldBlocks.append(entry);
    const int bn = entry.m_block.blockNumber();
    auto &sigs = oldActiveSignatures[bn];
    const auto data = BlockLayoutData::get(entry.m_block);
    for (int gIdx : data->m_concealGroups) {
      const auto &g = m_concealGroups.at(gIdx);
      if (!g.m_valid || !g.m_active) {
        continue;
      }
      for (int r = g.m_spec.m_firstRun; r < g.m_spec.m_firstRun + g.m_spec.m_runCount; ++r) {
        const auto &run = m_concealRuns.at(r);
        if (run.m_block == entry.m_block) {
          sigs.append({gIdx, run.m_range.m_hiddenStart, run.m_range.m_hiddenEnd,
                       g.m_revealStart.position(), g.m_revealEnd.position(), g.m_spec.m_revealAtEnd,
                       g.m_spec.m_keepHidden, g.m_spec.m_tooltip, run.m_range.m_replacement,
                       g.m_spec.m_format});
        }
      }
    }
    data->m_concealGroups.clear();
  }
  m_concealGroups.clear();
  m_concealRuns.clear();
  m_concealDependencies.clear();
  m_concealBlocks.clear();
  const int endOfDocument = document()->characterCount() - 1;
  const auto anchor = [this](int p_position, bool p_end) {
    const auto block = document()->findBlock(p_end && p_position > 0 ? p_position - 1 : p_position);
    return ConcealPosition{
        block, block.isValid() ? BlockLayoutData::get(block) : QSharedPointer<BlockLayoutData>(),
        block.isValid() ? p_position - block.position() : 0};
  };
  QTextBlock cachedBoundaryBlock;
  QString cachedBlockText;
  QTextBoundaryFinder cachedBoundaryFinder;
  const auto blockTextCached = [&](const QTextBlock &p_block) -> const QString & {
    if (p_block != cachedBoundaryBlock) {
      cachedBlockText = p_block.text();
      cachedBoundaryFinder = QTextBoundaryFinder(QTextBoundaryFinder::Grapheme, cachedBlockText);
      cachedBoundaryBlock = p_block;
    }
    return cachedBlockText;
  };
  const auto isGraphemeBoundary = [&](const QTextBlock &p_block, int p_position) {
    if (!p_block.isValid()) {
      return false;
    }
    const int offset = p_position - p_block.position();
    if (offset < 0 || offset >= p_block.length()) {
      return false;
    }
    (void)blockTextCached(p_block);
    cachedBoundaryFinder.setPosition(offset);
    return cachedBoundaryFinder.isAtBoundary();
  };
  for (const auto &spec : p_snapshot.m_groups) {
    if (spec.m_start < 0 || spec.m_end <= spec.m_start || spec.m_end > endOfDocument ||
        spec.m_revealStart < 0 || spec.m_revealEnd < spec.m_revealStart ||
        spec.m_revealEnd > endOfDocument || spec.m_firstRun < 0 || spec.m_runCount <= 0 ||
        spec.m_firstRun > p_snapshot.m_runs.size() ||
        spec.m_runCount > p_snapshot.m_runs.size() - spec.m_firstRun ||
        !isGraphemeBoundary(document()->findBlock(spec.m_start), spec.m_start) ||
        !isGraphemeBoundary(document()->findBlock(spec.m_end), spec.m_end) ||
        !isGraphemeBoundary(document()->findBlock(spec.m_revealStart), spec.m_revealStart) ||
        !isGraphemeBoundary(document()->findBlock(spec.m_revealEnd), spec.m_revealEnd)) {
      continue;
    }
    const int firstRun = m_concealRuns.size();
    const int groupIndex = m_concealGroups.size();
    bool valid = true;
    for (int i = spec.m_firstRun; i < spec.m_firstRun + spec.m_runCount; ++i) {
      const auto &run = p_snapshot.m_runs.at(i);
      const auto block = document()->findBlock(run.m_start);
      if (run.m_start < spec.m_start || run.m_end > spec.m_end || run.m_end <= run.m_start ||
          !block.isValid() || run.m_end > block.position() + block.length() - 1 ||
          !isGraphemeBoundary(block, run.m_start) || !isGraphemeBoundary(block, run.m_end)) {
        valid = false;
        break;
      }
      const auto singleLine = [](const QString &p_text, int p_start, int p_end) {
        for (int position = p_start; position < p_end; ++position) {
          const auto ch = p_text.at(position);
          if (ch == QLatin1Char('\r') || ch == QLatin1Char('\n') || ch == QLatin1Char('\v') ||
              ch == QLatin1Char('\f') || ch.unicode() == 0x85 || ch == QChar::LineSeparator ||
              ch == QChar::ParagraphSeparator) {
            return false;
          }
        }
        return true;
      };
      if ((spec.m_keepHidden && !run.m_replacement.isEmpty()) ||
          run.m_replacement.size() > INT_MAX ||
          !singleLine(run.m_replacement, 0, int(run.m_replacement.size())) ||
          !singleLine(blockTextCached(block), run.m_start - block.position(),
                      run.m_end - block.position())) {
        valid = false;
        break;
      }
      m_concealRuns.append(
          {block,
           BlockLayoutData::get(block),
           {run.m_start - block.position(), run.m_end - block.position(), run.m_replacement,
            groupIndex, run.m_preserveLineHeight},
           run.m_start,
           run.m_end,
           spec.m_keepHidden ? sourceText(document(), run.m_start, run.m_end) : QString()});
    }
    if (!valid) {
      m_concealRuns.resize(firstRun);
      continue;
    }
    LiveConcealGroup group;
    group.m_spec = spec;
    group.m_spec.m_firstRun = firstRun;
    group.m_hasVisibleContent =
        spec.m_allowEmptyDisplay || concealGroupHasVisibleContent(group.m_spec);
    group.m_start = anchor(spec.m_start, false);
    group.m_end = anchor(spec.m_end, true);
    group.m_revealStart = anchor(spec.m_revealStart, false);
    group.m_revealEnd = anchor(spec.m_revealEnd, true);
    group.m_firstDependency = m_concealDependencies.size();
    auto block = document()->findBlock(qMin(spec.m_start, spec.m_revealStart));
    const int revealLast = spec.m_revealEnd - (spec.m_revealAtEnd ? 0 : 1);
    const auto last = document()->findBlock(qMax(spec.m_end - 1, revealLast));
    while (block.isValid()) {
      auto data = BlockLayoutData::get(block);
      m_concealDependencies.append({block, data, block.revision()});
      ++group.m_dependencyCount;
      if (data->m_concealGroups.isEmpty()) {
        m_concealBlocks.append({block, data});
      }
      data->m_concealGroups.append(groupIndex);
      if (block == last) {
        break;
      }
      block = block.next();
    }
    m_concealGroups.append(std::move(group));
  }

  // Compute active states for the new snapshot without queueing unchanged groups.
  refreshConcealGroups(false);

  // Differential invalidation: only queue blocks whose effective active conceal
  // projection changed (or blocks that entered/left active concealment), so
  // single-cell edits in table mode never reshape unrelated concealed cells.
  QSet<int> newBlockNumbers;
  for (const auto &entry : m_concealBlocks) {
    if (!entry.isLive()) {
      continue;
    }
    const int bn = entry.m_block.blockNumber();
    newBlockNumbers.insert(bn);
    QVector<ConcealBlockSignature> newSigs;
    const auto data = BlockLayoutData::get(entry.m_block);
    for (int gIdx : data->m_concealGroups) {
      const auto &g = m_concealGroups.at(gIdx);
      if (!g.m_valid || !g.m_active) {
        continue;
      }
      for (int r = g.m_spec.m_firstRun; r < g.m_spec.m_firstRun + g.m_spec.m_runCount; ++r) {
        const auto &run = m_concealRuns.at(r);
        if (run.m_block == entry.m_block) {
          newSigs.append({gIdx, run.m_range.m_hiddenStart, run.m_range.m_hiddenEnd,
                          g.m_revealStart.position(), g.m_revealEnd.position(),
                          g.m_spec.m_revealAtEnd, g.m_spec.m_keepHidden, g.m_spec.m_tooltip,
                          run.m_range.m_replacement, g.m_spec.m_format});
        }
      }
    }
    auto oldIt = oldActiveSignatures.constFind(bn);
    if (oldIt == oldActiveSignatures.cend()) {
      if (!newSigs.isEmpty()) {
        queueConcealRelayout(entry.m_block);
      }
    } else if (*oldIt != newSigs) {
      queueConcealRelayout(entry.m_block);
    }
  }
  for (const auto &entry : oldBlocks) {
    if (!entry.isLive()) {
      continue;
    }
    const int bn = entry.m_block.blockNumber();
    if (!newBlockNumbers.contains(bn)) {
      auto oldIt = oldActiveSignatures.constFind(bn);
      if (oldIt != oldActiveSignatures.cend() && !oldIt->isEmpty()) {
        queueConcealRelayout(entry.m_block);
      }
    }
  }

  flushConcealRelayout();
}

const QVector<PersistentConcealSpan> &
TextDocumentLayout::persistentConcealSpans(const QTextBlock &p_block) const {
  if (isCollapsedFoldedPreviewHeader(p_block)) {
    static const QVector<PersistentConcealSpan> c_empty;
    return c_empty;
  }
  auto data = BlockLayoutData::get(p_block);
  auto &spans = data->m_persistentConcealSpans;
  if (data->m_persistentConcealGeneration == m_persistentConcealGeneration) {
    return spans;
  }
  // Keep the storage across source edits; cursor-only queries never rebuild it.
  spans.resize(0);
  for (int index : data->m_concealGroups) {
    const auto &group = m_concealGroups.at(index);
    const auto &spec = group.m_spec;
    if (!group.m_active || !spec.m_keepHidden) {
      continue;
    }
    const int lastRun = spec.m_firstRun + spec.m_runCount - 1;
    for (int i = spec.m_firstRun; i <= lastRun; ++i) {
      const auto &run = m_concealRuns.at(i);
      if (run.m_block != p_block) {
        continue;
      }
      const bool closing = i == lastRun && spec.m_runCount >= 2 &&
                           run.m_sourceStart > spec.m_start && run.m_sourceEnd == spec.m_end;
      spans.append({run.m_range.m_hiddenStart, run.m_range.m_hiddenEnd,
                    closing ? run.m_range.m_hiddenStart : -1});
    }
  }
  std::sort(spans.begin(), spans.end(),
            [](const auto &p_a, const auto &p_b) { return p_a.m_start < p_b.m_start; });
  int count = 0;
  for (const auto &span : spans) {
    if (count && span.m_start <= spans.at(count - 1).m_end) {
      auto &merged = spans[count - 1];
      merged.m_end = qMax(merged.m_end, span.m_end);
      if (span.m_firstClosing >= 0) {
        merged.m_firstClosing = merged.m_firstClosing < 0
                                    ? span.m_firstClosing
                                    : qMin(merged.m_firstClosing, span.m_firstClosing);
      }
    } else {
      spans[count++] = span;
    }
  }
  spans.resize(count);
  data->m_persistentConcealGeneration = m_persistentConcealGeneration;
  return spans;
}

bool TextDocumentLayout::hasPersistentConceal(const QTextBlock &p_block) const {
  return p_block.isValid() && !persistentConcealSpans(p_block).isEmpty();
}

bool TextDocumentLayout::persistentConcealSpanAt(int p_position, int &p_start, int &p_end) const {
  const auto block = document()->findBlock(p_position);
  if (!block.isValid()) {
    return false;
  }
  const int blockPosition = block.position();
  const auto span =
      persistentConcealClusterAt(persistentConcealSpans(block), p_position - blockPosition);
  if (span.m_end <= p_position - blockPosition) {
    return false;
  }
  // The merged start is only used for dry backward probing, never installed.
  p_start = blockPosition + span.m_start;
  p_end = blockPosition + span.m_end;
  return true;
}

int TextDocumentLayout::normalizePersistentConcealPosition(int p_position, bool p_onCharacter,
                                                           ConcealCursorAffinity p_affinity) const {
  const auto block = document()->findBlock(p_position);
  if (!block.isValid()) {
    return p_position;
  }
  if (isCollapsedFoldedPreviewHeader(block)) {
    return block.position();
  }
  const int blockPosition = block.position();
  PersistentConcealSpan span;
  {
    const auto &spans = persistentConcealSpans(block);
    if (spans.isEmpty()) {
      return p_position;
    }
    // Copy one cluster; no cache pointers survive cursor writes or callbacks.
    span = persistentConcealClusterAt(spans, p_position - blockPosition);
  }
  const auto *layout = block.layout();
  const bool preferInside = !p_onCharacter && p_affinity == ConcealCursorAffinity::PreferInside &&
                            layout->preeditAreaText().isEmpty();
  // Both ends and interior positions share the first closer for inside affinity.
  if (preferInside && span.m_firstClosing >= 0) {
    return blockPosition + span.m_firstClosing;
  }
  const int end = blockPosition + block.length() - 1;
  if (span.m_end > p_position - blockPosition) {
    if (!p_onCharacter && !preferInside && p_affinity != ConcealCursorAffinity::Skip &&
        span.m_firstClosing == p_position - blockPosition) {
      return p_position;
    }
    p_position = blockPosition + span.m_end;
  }
  int hiddenStart, hiddenEnd;
  // QTextLayout's boundaries include preedit; the cursor and all returned
  // positions remain in the document's UTF-16 source coordinates.
  if (p_position < end && !layout->isValidCursorPosition(
                              concealLayoutPosition(layout, p_position - block.position()))) {
    QTextCursor cursor(document());
    cursor.setPosition(p_position);
    cursor.movePosition(QTextCursor::NextCharacter);
    p_position = qMin(cursor.position(), end);
    if (persistentConcealSpanAt(p_position, hiddenStart, hiddenEnd)) {
      p_position = hiddenEnd;
    }
  }
  if (!p_onCharacter || p_position < end) {
    return p_position;
  }
  QTextCursor cursor(document());
  cursor.setPosition(end);
  while (cursor.position() > block.position() &&
         cursor.movePosition(QTextCursor::PreviousCharacter)) {
    if (!persistentConcealSpanAt(cursor.position(), hiddenStart, hiddenEnd)) {
      return cursor.position();
    }
    cursor.setPosition(hiddenStart);
  }
  // A marker-only line has an insertion caret but no block-character caret.
  return end;
}

bool TextDocumentLayout::movePersistentConcealCursor(QTextCursor &p_cursor,
                                                     QTextCursor::MoveOperation p_operation,
                                                     QTextCursor::MoveMode p_mode,
                                                     int p_count) const {
  if (p_cursor.document() != document() || p_count < 0 ||
      (p_operation != QTextCursor::NextCharacter && p_operation != QTextCursor::PreviousCharacter &&
       p_operation != QTextCursor::Left && p_operation != QTextCursor::Right)) {
    return false;
  }
  auto cursor = p_cursor;
  const bool charOp =
      p_operation == QTextCursor::NextCharacter || p_operation == QTextCursor::PreviousCharacter;
  if (charOp && isCollapsedFoldedPreviewHeader(cursor.block())) {
    return false;
  }
  bool handled =
      hasPersistentConceal(cursor.block()) || isCollapsedFoldedPreviewHeader(cursor.block());
  const int normalized =
      normalizePersistentConcealPosition(cursor.position(), false, ConcealCursorAffinity::Skip);
  if (normalized != cursor.position() ||
      (p_mode == QTextCursor::MoveAnchor && cursor.hasSelection())) {
    // Canonicalization crosses no visible character. Do not start a selection
    // inside hidden closers before applying the requested character step.
    cursor.setPosition(normalized, cursor.hasSelection() ? p_mode : QTextCursor::MoveAnchor);
  }
  auto probe = cursor;
  probe.clearSelection();
  for (int step = 0; step < p_count; ++step) {
    const int origin = cursor.position();
    if (p_operation == QTextCursor::Right && isCollapsedFoldedPreviewHeader(cursor.block())) {
      handled = true;
      QTextBlock next = cursor.block().next();
      while (next.isValid() && !next.isVisible()) {
        next = next.next();
      }
      if (!next.isValid()) {
        break;
      }
      const int target =
          normalizePersistentConcealPosition(next.position(), false, ConcealCursorAffinity::Skip);
      cursor.setPosition(target, p_mode);
      continue;
    }
    if (p_operation == QTextCursor::Left && origin == cursor.block().position()) {
      QTextBlock prev = cursor.block().previous();
      while (prev.isValid() && !prev.isVisible()) {
        prev = prev.previous();
      }
      if (prev.isValid() && isCollapsedFoldedPreviewHeader(prev)) {
        handled = true;
        cursor.setPosition(prev.position(), p_mode);
        continue;
      }
    }
    if (probe.position() != origin) {
      probe.setPosition(origin);
    }
    bool moved = false;
    while (probe.movePosition(p_operation, QTextCursor::MoveAnchor)) {
      handled |=
          hasPersistentConceal(probe.block()) || isCollapsedFoldedPreviewHeader(probe.block());
      const int position =
          normalizePersistentConcealPosition(probe.position(), false, ConcealCursorAffinity::Skip);
      if (position != origin) {
        cursor.setPosition(position, p_mode);
        moved = true;
        break;
      }
      // A logical backward step can jump the whole hidden interval. Visual
      // Left/Right continue native stepping to preserve bidi boundary order.
      int hiddenStart, hiddenEnd;
      if (p_operation == QTextCursor::PreviousCharacter &&
          persistentConcealSpanAt(probe.position(), hiddenStart, hiddenEnd)) {
        probe.setPosition(hiddenStart);
      }
    }
    if (!moved) {
      break;
    }
  }
  if (handled) {
    p_cursor = cursor;
  }
  return handled;
}

bool TextDocumentLayout::expandConcealSelection(int &p_start, int &p_end) const {
  if (p_start < 0 || p_end <= p_start || p_end >= document()->characterCount()) {
    return false;
  }
  struct GroupBounds {
    int m_start = 0;
    int m_end = 0;
    int m_leadingEnd = 0;
    int m_trailingStart = 0;
  };
  QVarLengthArray<int, 16> groupIndices;
  QVarLengthArray<GroupBounds, 16> bounds;
  const auto last = document()->findBlock(p_end - 1);
  for (auto block = document()->findBlock(p_start); block.isValid(); block = block.next()) {
    if (!isCollapsedFoldedPreviewHeader(block)) {
      for (int index : BlockLayoutData::get(block)->m_concealGroups) {
        const auto &group = m_concealGroups.at(index);
        const auto &spec = group.m_spec;
        if (!group.m_active || spec.m_start >= p_end || spec.m_end <= p_start ||
            std::find(groupIndices.cbegin(), groupIndices.cend(), index) != groupIndices.cend()) {
          continue;
        }
        groupIndices.append(index);
        int leadingEnd = spec.m_start;
        bool changed = true;
        while (changed) {
          changed = false;
          for (int i = spec.m_firstRun; i < spec.m_firstRun + spec.m_runCount; ++i) {
            const auto &run = m_concealRuns.at(i);
            if (run.m_range.m_replacement.isEmpty() && run.m_sourceStart <= leadingEnd &&
                run.m_sourceEnd > leadingEnd) {
              leadingEnd = run.m_sourceEnd;
              changed = true;
            }
          }
        }
        int trailingStart = spec.m_end;
        changed = true;
        while (changed) {
          changed = false;
          for (int i = spec.m_firstRun; i < spec.m_firstRun + spec.m_runCount; ++i) {
            const auto &run = m_concealRuns.at(i);
            if (run.m_range.m_replacement.isEmpty() && run.m_sourceEnd >= trailingStart &&
                run.m_sourceStart < trailingStart) {
              trailingStart = run.m_sourceStart;
              changed = true;
            }
          }
        }
        if (leadingEnd < trailingStart &&
            (leadingEnd > spec.m_start || trailingStart < spec.m_end)) {
          bounds.append({spec.m_start, spec.m_end, leadingEnd, trailingStart});
        }
      }
    }
    if (block == last) {
      break;
    }
  }
  if (bounds.isEmpty()) {
    return false;
  }
  const int originalStart = p_start;
  const int originalEnd = p_end;
  bool expanded = true;
  while (expanded) {
    expanded = false;
    for (const auto &g : bounds) {
      if (g.m_leadingEnd > g.m_start && p_start > g.m_start && p_start <= g.m_leadingEnd &&
          p_end > g.m_trailingStart) {
        p_start = g.m_start;
        expanded = true;
      }
      if (g.m_trailingStart < g.m_end && p_end >= g.m_trailingStart && p_end < g.m_end &&
          p_start < g.m_leadingEnd) {
        p_end = g.m_end;
        expanded = true;
      }
    }
  }
  return p_start != originalStart || p_end != originalEnd;
}

bool TextDocumentLayout::persistentConcealRemovalRanges(int p_start, int p_end,
                                                        QVector<md::ElementRegion> &p_ranges,
                                                        int p_insertionPosition) const {
  p_ranges.clear();
  if (p_start < 0 || p_end <= p_start || p_end >= document()->characterCount()) {
    return false;
  }
  QVarLengthArray<int, 16> groups;
  const auto last = document()->findBlock(p_end - 1);
  for (auto block = document()->findBlock(p_start); block.isValid(); block = block.next()) {
    if (!isCollapsedFoldedPreviewHeader(block)) {
      for (int index : BlockLayoutData::get(block)->m_concealGroups) {
        const auto &group = m_concealGroups.at(index);
        if (group.m_active && group.m_spec.m_keepHidden && group.m_spec.m_start < p_end &&
            group.m_spec.m_end > p_start &&
            std::find(groups.cbegin(), groups.cend(), index) == groups.cend()) {
          groups.append(index);
        }
      }
    }
    if (block == last) {
      break;
    }
  }
  if (groups.isEmpty()) {
    return false;
  }
  QVector<md::ElementRegion> hidden;
  for (int index : groups) {
    const auto &spec = m_concealGroups.at(index).m_spec;
    for (int i = spec.m_firstRun; i < spec.m_firstRun + spec.m_runCount; ++i) {
      const auto &run = m_concealRuns.at(i);
      hidden.append({run.m_sourceStart, run.m_sourceEnd});
    }
  }
  mergeSourceRanges(hidden);
  int position = p_start;
  for (const auto &run : hidden) {
    if (run.m_endPos <= position) {
      continue;
    }
    if (run.m_startPos >= p_end) {
      break;
    }
    if (run.m_startPos > position) {
      p_ranges.append({position, run.m_startPos});
    }
    position = qMax(position, run.m_endPos);
  }
  if (position < p_end) {
    p_ranges.append({position, p_end});
  }

  // The merged coverage includes nested and adjacent owners. A group is empty
  // only if every formerly visible gap is selected, and at least one existed.
  for (int index : groups) {
    const auto &spec = m_concealGroups.at(index).m_spec;
    bool removedBody = false;
    bool empty = true;
    int firstVisible = spec.m_end;
    int lastVisible = spec.m_start;
    position = spec.m_start;
    const auto gapRemoved = [&](int p_from, int p_to) {
      if (p_from >= p_to) {
        return true;
      }
      removedBody = true;
      firstVisible = qMin(firstVisible, p_from);
      lastVisible = qMax(lastVisible, p_to);
      return p_start <= p_from && p_end >= p_to;
    };
    for (const auto &run : hidden) {
      if (run.m_endPos <= position) {
        continue;
      }
      if (run.m_startPos >= spec.m_end) {
        break;
      }
      if (!gapRemoved(position, qMin(run.m_startPos, spec.m_end))) {
        empty = false;
        break;
      }
      position = qMax(position, run.m_endPos);
    }
    empty &= gapRemoved(position, spec.m_end);
    const bool replacingBody =
        p_insertionPosition >= firstVisible && p_insertionPosition <= lastVisible;
    if (empty && removedBody && !replacingBody) {
      for (int i = spec.m_firstRun; i < spec.m_firstRun + spec.m_runCount; ++i) {
        const auto &run = m_concealRuns.at(i);
        p_ranges.append({run.m_sourceStart, run.m_sourceEnd});
      }
    }
  }
  mergeSourceRanges(p_ranges);
  return true;
}

void TextDocumentLayout::preparePersistentConcealRemoval(const QVector<md::ElementRegion> &p_ranges,
                                                         int p_insertionPosition,
                                                         const QString &p_insertedText) {
  m_concealRemovalHint = {};
  if (p_ranges.isEmpty() && p_insertedText.isEmpty()) {
    return;
  }
  const int end = document()->characterCount() - 1;
  if (!p_insertedText.isEmpty() && (p_insertionPosition < 0 || p_insertionPosition > end ||
                                    p_insertedText.contains(QLatin1Char('\r')))) {
    return;
  }
  int previousEnd = 0;
  int removed = 0;
  for (const auto &range : p_ranges) {
    if (range.m_startPos < previousEnd || range.m_endPos <= range.m_startPos ||
        range.m_endPos > end) {
      return;
    }
    removed += range.m_endPos - range.m_startPos;
    previousEnd = range.m_endPos;
  }
  auto &hint = m_concealRemovalHint;
  hint.m_ranges = p_ranges;
  hint.m_revision = m_concealSourceRevision;
  hint.m_inserted = int(p_insertedText.size());
  hint.m_characterCount = document()->characterCount() - removed + hint.m_inserted;
  hint.m_start = p_ranges.isEmpty() ? p_insertionPosition : p_ranges.first().m_startPos;
  hint.m_end = p_ranges.isEmpty() ? p_insertionPosition : p_ranges.last().m_endPos;
  if (hint.m_inserted) {
    hint.m_start = qMin(hint.m_start, p_insertionPosition);
    hint.m_end = qMax(hint.m_end, p_insertionPosition);
    hint.m_insertionPosition = p_insertionPosition;
    for (auto it = p_ranges.crbegin(); it != p_ranges.crend(); ++it) {
      if (hint.m_insertionPosition > it->m_startPos) {
        hint.m_insertionPosition -= qMin(hint.m_insertionPosition, it->m_endPos) - it->m_startPos;
      }
    }
  }
  hint.m_expected.reserve(hint.m_end - hint.m_start - removed + hint.m_inserted);
  previousEnd = hint.m_start;
  for (const auto &range : p_ranges) {
    hint.m_expected += sourceText(document(), previousEnd, range.m_startPos);
    previousEnd = range.m_endPos;
  }
  hint.m_expected += sourceText(document(), previousEnd, hint.m_end);
  if (hint.m_inserted) {
    auto inserted = p_insertedText;
    inserted.replace(QLatin1Char('\n'), QChar::ParagraphSeparator);
    hint.m_expected.insert(hint.m_insertionPosition - hint.m_start, inserted);
  }
}

int TextDocumentLayout::concealCursorPosition() const {
  return m_concealCursorAnchor.isLive() ? m_concealCursorAnchor.position() : -1;
}

bool TextDocumentLayout::concealGroupRevealed(const LiveConcealGroup &p_group, int p_cursor) const {
  if (p_group.m_spec.m_keepHidden || p_cursor < 0) {
    return false;
  }
  if (!p_group.m_revealStart.isLive() || !p_group.m_revealEnd.isLive()) {
    return false;
  }
  const int start = p_group.m_revealStart.position();
  const int end = p_group.m_revealEnd.position();
  if (p_cursor >= start && (p_cursor < end || (p_group.m_spec.m_revealAtEnd && p_cursor == end))) {
    return true;
  }
  for (int i = p_group.m_spec.m_firstRun; i < p_group.m_spec.m_firstRun + p_group.m_spec.m_runCount;
       ++i) {
    const auto &run = m_concealRuns.at(i);
    if (!run.isLive()) {
      continue;
    }
    const int column = p_cursor - run.m_block.position();
    if (column >= run.m_range.m_hiddenStart && column < run.m_range.m_hiddenEnd) {
      return true;
    }
  }
  return false;
}

void TextDocumentLayout::queueConcealGroup(const LiveConcealGroup &p_group) {
  // Source rebinds and active/valid transitions arrive here before consumers.
  // Revealable-only caret flips do not change the persistent cursor intervals.
  if (p_group.m_spec.m_keepHidden) {
    ++m_persistentConcealGeneration;
  }
  for (int i = p_group.m_firstDependency; i < p_group.m_firstDependency + p_group.m_dependencyCount;
       ++i) {
    const auto &dependency = m_concealDependencies.at(i);
    if (dependency.isLive()) {
      queueConcealRelayout(dependency.m_block);
    }
  }
}

void TextDocumentLayout::clearConcealState() {
  if (!m_concealGroups.isEmpty() || !m_concealBlocks.isEmpty()) {
    ++m_persistentConcealGeneration;
  }
  m_concealGroups.clear();
  m_concealRuns.clear();
  m_concealDependencies.clear();
  m_concealBlocks.clear();
  m_pendingConcealBlocks.clear();
  m_concealCursorAnchor = {};
  m_concealImeEdit = {};
  m_concealRemovalHint = {};
  m_hasDeferredConcealment = false;
  m_deferredConcealment = {};
  m_deferredConcealRevision = -1;
  m_hasDeferredConcealCursor = false;
  m_deferredConcealCursor = -1;
}

bool TextDocumentLayout::eventFilter(QObject *p_object, QEvent *p_event) {
  if (p_event->type() != QEvent::InputMethod) {
    return false;
  }
  m_concealImeEdit = {};
  const auto *edit = qobject_cast<QTextEdit *>(p_object);
  if (!edit || edit->document() != document() || edit->isReadOnly()) {
    return false;
  }
  const auto *event = static_cast<QInputMethodEvent *>(p_event);
  const auto cursor = edit->textCursor();
  const auto block = cursor.block();
  const auto &commit = event->commitString();
  const bool gettingInput = !commit.isEmpty() || event->replacementLength() > 0 ||
                            event->preeditString() != block.layout()->preeditAreaText();
  if (!gettingInput) {
    return false;
  }
  // Qt merges source edits with a whole-paragraph preedit notification. Retain
  // the event's exact locus, not a text diff (repeated delimiters are ambiguous).
  // Compound/multiblock operations retain conservative source invalidation.
  int selStart = cursor.selectionStart();
  int selEnd = cursor.selectionEnd();
  if (cursor.hasSelection()) {
    expandConcealSelection(selStart, selEnd);
  }
  if (commit.contains(QLatin1Char('\n')) || commit.contains(QLatin1Char('\r')) ||
      commit.contains(QChar::ParagraphSeparator) ||
      (cursor.hasSelection() &&
       (event->replacementStart() != 0 || event->replacementLength() != 0 ||
        !block.contains(selStart) || !block.contains(selEnd)))) {
    return false;
  }
  const qint64 position =
      cursor.hasSelection() ? selStart : qint64(cursor.position()) + event->replacementStart();
  const int removed = cursor.hasSelection() ? selEnd - selStart : event->replacementLength();
  if (position < block.position() || position >= block.position() + block.length() || removed < 0) {
    return false;
  }
  const int offset = int(position - block.position());
  if (removed > block.length() - 1 - offset) {
    return false;
  }
  m_concealImeEdit.m_block = block;
  m_concealImeEdit.m_layoutData = BlockLayoutData::get(block);
  m_concealImeEdit.m_expected = block.text();
  m_concealImeEdit.m_expected.replace(offset, removed, commit);
  m_concealImeEdit.m_revision = m_concealSourceRevision;
  m_concealImeEdit.m_blockPosition = block.position();
  m_concealImeEdit.m_blockLength = block.length();
  m_concealImeEdit.m_position = int(position);
  m_concealImeEdit.m_removed = removed;
  m_concealImeEdit.m_added = commit.size();
  return false;
}

void TextDocumentLayout::updateConcealSource(int p_position, int p_removed, int p_added) {
  auto *doc = document();
  const int prevCharacterCount = m_concealCharacterCount;
  m_concealCharacterCount = doc->characterCount();
  // QTextDocumentPrivate::clear() destroys and shrinks the block map before
  // emitting a synthetic (0, 0, 1) terminal-block insertion (with undo
  // temporarily disabled) and then the full (0, oldChars, 0) removal. Drop all
  // cached handles before any block access or the immediately following
  // documentChanged() pass.
  const bool clearInit = !doc->isUndoRedoEnabled() && p_position == 0 && p_removed == 0 &&
                         p_added == 1 && m_concealCharacterCount == 1;
  const bool cleared = p_position == 0 && p_added == 0 && p_removed > prevCharacterCount - 1 &&
                       m_concealCharacterCount == 1;
  if (clearInit || cleared) {
    clearConcealState();
    m_concealSourceRevision = doc->revision();
    if (cleared && p_removed > 0) {
      const QVector<ConcealCleanup> noCleanup;
      emit persistentConcealSourceChanged(p_position, p_removed, p_added, noCleanup);
    }
    return;
  }
  // Rehighlighting emits replacement-shaped format notifications too.
  if (m_concealSourceRevision == doc->revision()) {
    return;
  }
  const auto ime = std::move(m_concealImeEdit);
  m_concealImeEdit = {};
  if (ime.m_revision == m_concealSourceRevision && !ime.m_layoutData.isNull() &&
      ime.m_block.isValid() && ime.m_block.position() == ime.m_blockPosition &&
      p_position == ime.m_blockPosition && p_removed == ime.m_blockLength &&
      p_added == ime.m_block.length() && ime.m_block.text() == ime.m_expected) {
    p_position = ime.m_position;
    p_removed = ime.m_removed;
    p_added = ime.m_added;
  }
  const int oldRevision = m_concealSourceRevision;
  m_concealSourceRevision = doc->revision();
  if (p_removed == 0 && p_added == 0) {
    return;
  }

  QVarLengthArray<ConcealSourceChange, 4> changes;
  const auto hint = std::move(m_concealRemovalHint);
  m_concealRemovalHint = {};
  if (hint.m_revision == oldRevision && hint.m_characterCount == doc->characterCount() &&
      p_position == hint.m_start && p_removed == hint.m_end - hint.m_start &&
      p_added == hint.m_expected.size() && sourceTextMatches(doc, p_position, hint.m_expected)) {
    for (auto it = hint.m_ranges.crbegin(); it != hint.m_ranges.crend(); ++it) {
      changes.append({it->m_startPos, it->m_endPos - it->m_startPos, 0});
    }
    if (hint.m_inserted) {
      changes.append({hint.m_insertionPosition, 0, hint.m_inserted});
    }
  }
  if (changes.isEmpty()) {
    changes.append({p_position, p_removed, p_added});
  }
  const auto mapPosition = [](int p_pos, const ConcealSourceChange &p_change, bool p_right) {
    const int end = p_change.m_position + p_change.m_removed;
    if (p_pos < p_change.m_position) {
      return p_pos;
    }
    if (p_pos > end || (p_change.m_removed > 0 && p_pos == end)) {
      return p_pos + p_change.m_added - p_change.m_removed;
    }
    return p_change.m_position + (p_right ? p_change.m_added : 0);
  };
  // Intermediate coordinates of an owned edit block do not address the final
  // QTextDocument. Map first, then check its exact markers and grapheme edges.
  QVarLengthArray<int, 8> changedEdges;
  for (int i = 0; i < changes.size(); ++i) {
    int start = changes.at(i).m_position;
    int end = start + changes.at(i).m_added;
    for (int j = i + 1; j < changes.size(); ++j) {
      start = mapPosition(start, changes.at(j), false);
      end = mapPosition(end, changes.at(j), true);
    }
    changedEdges.append(start);
    changedEdges.append(end);
  }
  const auto ownRunsCoverExtent = [this](const ConcealGroup &p_spec) {
    int position = p_spec.m_start;
    while (position < p_spec.m_end) {
      int next = position;
      for (int i = p_spec.m_firstRun; i < p_spec.m_firstRun + p_spec.m_runCount; ++i) {
        const auto &run = m_concealRuns.at(i);
        if (run.m_sourceStart <= position) {
          next = qMax(next, run.m_sourceEnd);
        }
      }
      if (next == position) {
        return false;
      }
      position = next;
    }
    return position == p_spec.m_end;
  };
  QVector<ConcealCleanup> empty;
  for (int index = 0; index < m_concealGroups.size(); ++index) {
    auto &group = m_concealGroups[index];
    if (!group.m_valid) {
      continue;
    }
    bool dependencyChanged = false;
    bool composing = group.m_composing;
    for (int i = group.m_firstDependency; i < group.m_firstDependency + group.m_dependencyCount;
         ++i) {
      const auto &dependency = m_concealDependencies.at(i);
      const bool live = dependency.isLive();
      dependencyChanged |= !live || dependency.m_block.revision() != dependency.m_revision;
      if (live) {
        const auto *layout = dependency.m_block.layout();
        composing |= layout && !layout->preeditAreaText().isEmpty();
      }
    }
    // Preedit/cancellation can advance the document revision without changing
    // its source. The event-reduced source triple above handles ordinary IME.
    if (p_added == p_removed && !dependencyChanged && composing && changes.size() == 1) {
      continue;
    }
    auto &spec = group.m_spec;
    bool changedBody = false;
    bool cleanupCandidate = false;
    int bodyPosition = 0;
    for (const auto &change : changes) {
      const int removedEnd = change.m_position + change.m_removed;
      const int delta = change.m_added - change.m_removed;
      const int first = qMin(spec.m_start, spec.m_revealStart);
      const int last = qMax(spec.m_end, spec.m_revealEnd);
      bool extendsBody =
          spec.m_keepHidden && change.m_removed == 0 && change.m_position == spec.m_end;
      if (extendsBody) {
        const bool leadingOnly =
            spec.m_runCount == 1 && m_concealRuns.at(spec.m_firstRun).m_sourceStart == spec.m_start;
        for (int i = spec.m_firstRun; !leadingOnly && i < spec.m_firstRun + spec.m_runCount; ++i) {
          extendsBody &= m_concealRuns.at(i).m_sourceEnd != spec.m_end;
        }
      }
      const bool invalidateAtEnd = !spec.m_keepHidden && spec.m_invalidateOnEndInsertion &&
                                   change.m_removed == 0 && change.m_position == spec.m_end;
      const bool intersects =
          extendsBody || invalidateAtEnd ||
          (change.m_removed > 0 ? change.m_position < last && removedEnd > first
                                : change.m_position > first && change.m_position < last);
      if (cleanupCandidate) {
        bodyPosition = mapPosition(bodyPosition, change, true);
      }
      if (intersects && !spec.m_keepHidden) {
        group.m_valid = group.m_active = false;
        break;
      }
      if (spec.m_keepHidden) {
        // A body edit may resize the group, but never changes ownership of a
        // marker byte. Even identical marker replacements lose that lineage.
        for (int i = spec.m_firstRun; i < spec.m_firstRun + spec.m_runCount; ++i) {
          const auto &run = m_concealRuns.at(i);
          const bool touches =
              change.m_removed > 0
                  ? change.m_position < run.m_sourceEnd && removedEnd > run.m_sourceStart
                  : change.m_position > run.m_sourceStart && change.m_position < run.m_sourceEnd;
          if (touches) {
            group.m_valid = group.m_active = false;
            break;
          }
        }
        if (!group.m_valid) {
          break;
        }
        if (intersects && change.m_removed > 0 && change.m_added == 0 &&
            !ownRunsCoverExtent(spec)) {
          cleanupCandidate = true;
          bodyPosition = change.m_position;
        }
        changedBody |= intersects;
        const int oldEnd = spec.m_end;
        spec.m_start = mapPosition(spec.m_start, change, true);
        spec.m_end = mapPosition(spec.m_end, change, extendsBody);
        spec.m_revealStart = mapPosition(spec.m_revealStart, change, true);
        spec.m_revealEnd =
            mapPosition(spec.m_revealEnd, change, extendsBody && spec.m_revealEnd == oldEnd);
        for (int i = spec.m_firstRun; i < spec.m_firstRun + spec.m_runCount; ++i) {
          auto &run = m_concealRuns[i];
          const int shift = removedEnd <= run.m_sourceStart ? delta : 0;
          run.m_sourceStart += shift;
          run.m_sourceEnd += shift;
        }
      } else {
        // Edge insertions stay outside ordinary retained elements.
        const int shift = removedEnd <= first ? delta : 0;
        spec.m_start += shift;
        spec.m_end += shift;
        spec.m_revealStart += shift;
        spec.m_revealEnd += shift;
        for (int i = spec.m_firstRun; i < spec.m_firstRun + spec.m_runCount; ++i) {
          m_concealRuns[i].m_sourceStart += shift;
          m_concealRuns[i].m_sourceEnd += shift;
        }
      }
    }
    if (!group.m_valid) {
      queueConcealGroup(group);
      continue;
    }
    // Undo/redo may reuse a block revision. Coordinates and ownership still
    // need rebinding when an edit moved source within (or out of) that block.
    const bool rebind = dependencyChanged || changedBody ||
                        group.m_start.position() != spec.m_start ||
                        group.m_end.position() != spec.m_end ||
                        group.m_revealStart.position() != spec.m_revealStart ||
                        group.m_revealEnd.position() != spec.m_revealEnd ||
                        group.m_start.m_block != doc->findBlock(spec.m_start);
    if (!rebind) {
      continue;
    }
    queueConcealGroup(group);
    auto block = doc->findBlock(qMin(spec.m_start, spec.m_revealStart));
    const auto endBlock =
        doc->findBlock(qMax(spec.m_end - 1, spec.m_revealEnd - (spec.m_revealAtEnd ? 0 : 1)));
    const int dependencyCount = endBlock.blockNumber() - block.blockNumber() + 1;
    if (!block.isValid() || !endBlock.isValid() || spec.m_end <= spec.m_start ||
        (!spec.m_keepHidden && dependencyCount != group.m_dependencyCount)) {
      group.m_valid = group.m_active = false;
      continue;
    }
    for (int i = spec.m_firstRun; i < spec.m_firstRun + spec.m_runCount; ++i) {
      auto &run = m_concealRuns[i];
      run.m_block = doc->findBlock(run.m_sourceStart);
      run.m_layoutData = run.m_block.isValid() ? BlockLayoutData::get(run.m_block)
                                               : QSharedPointer<BlockLayoutData>();
      const bool checkStart = std::find(changedEdges.cbegin(), changedEdges.cend(),
                                        run.m_sourceStart) != changedEdges.cend();
      const bool checkEnd = std::find(changedEdges.cbegin(), changedEdges.cend(),
                                      run.m_sourceEnd) != changedEdges.cend();
      if (!run.m_block.isValid() ||
          run.m_sourceEnd > run.m_block.position() + run.m_block.length() - 1 ||
          (checkStart && !graphemeBoundary(run.m_block, run.m_sourceStart)) ||
          (checkEnd && !graphemeBoundary(run.m_block, run.m_sourceEnd)) ||
          (spec.m_keepHidden && !sourceTextMatches(doc, run.m_sourceStart, run.m_sourceText))) {
        group.m_valid = group.m_active = false;
        break;
      }
      run.m_range.m_hiddenStart = run.m_sourceStart - run.m_block.position();
      run.m_range.m_hiddenEnd = run.m_sourceEnd - run.m_block.position();
    }
    if (!group.m_valid) {
      continue;
    }
    const auto anchor = [doc](int p_pos, bool p_end) {
      const auto owner = doc->findBlock(p_end && p_pos > 0 ? p_pos - 1 : p_pos);
      return ConcealPosition{
          owner, owner.isValid() ? BlockLayoutData::get(owner) : QSharedPointer<BlockLayoutData>(),
          owner.isValid() ? p_pos - owner.position() : 0};
    };
    group.m_start = anchor(spec.m_start, false);
    group.m_end = anchor(spec.m_end, true);
    group.m_revealStart = anchor(spec.m_revealStart, false);
    group.m_revealEnd = anchor(spec.m_revealEnd, true);
    const bool newDependencies = dependencyCount != group.m_dependencyCount;
    if (newDependencies) {
      for (int i = group.m_firstDependency; i < group.m_firstDependency + group.m_dependencyCount;
           ++i) {
        const auto &dependency = m_concealDependencies.at(i);
        if (dependency.isLive()) {
          BlockLayoutData::get(dependency.m_block)->m_concealGroups.removeOne(index);
        }
      }
      if (dependencyCount > group.m_dependencyCount) {
        group.m_firstDependency = m_concealDependencies.size();
        m_concealDependencies.resize(group.m_firstDependency + dependencyCount);
      }
      group.m_dependencyCount = dependencyCount;
    }
    for (int i = group.m_firstDependency; i < group.m_firstDependency + group.m_dependencyCount;
         ++i, block = block.next()) {
      auto &dependency = m_concealDependencies[i];
      auto data = BlockLayoutData::get(block);
      const bool sameDependency = dependency.isLive() && dependency.m_block == block &&
                                  dependency.m_layoutData.toStrongRef() == data;
      if (newDependencies || !sameDependency) {
        if (!newDependencies && dependency.isLive()) {
          BlockLayoutData::get(dependency.m_block)->m_concealGroups.removeOne(index);
        }
        data->m_concealGroups.append(index);
        const bool tracked = std::any_of(
            m_concealBlocks.cbegin(), m_concealBlocks.cend(),
            [&](const TrackedConcealBlock &p_entry) { return p_entry.sameBlock(block, data); });
        if (!tracked) {
          m_concealBlocks.append({block, data});
        }
      }
      dependency = {block, data, block.revision()};
      queueConcealRelayout(block);
    }
    if (changedBody) {
      group.m_hasVisibleContent = concealGroupHasVisibleContent(spec);
    }
    if (cleanupCandidate && ownRunsCoverExtent(spec)) {
      empty.append({spec.m_start, spec.m_end, qBound(spec.m_start, bodyPosition, spec.m_end),
                    sourceText(doc, spec.m_start, spec.m_end)});
    }
  }
  QPointer<TextDocumentLayout> guard(this);
  const QVector<ConcealCleanup> noCleanup;
  for (int i = 0; i < changes.size(); ++i) {
    const auto &change = changes.at(i);
    emit persistentConcealSourceChanged(change.m_position, change.m_removed, change.m_added,
                                        i + 1 == changes.size() ? empty : noCleanup);
    if (!guard) {
      return;
    }
  }
}

bool TextDocumentLayout::concealGroupHasVisibleContent(const ConcealGroup &p_spec) const {
  const int endRun = p_spec.m_firstRun + p_spec.m_runCount;
  for (int i = p_spec.m_firstRun; i < endRun; ++i) {
    if (!QStringView(m_concealRuns.at(i).m_range.m_replacement).trimmed().isEmpty()) {
      return true;
    }
  }
  // Walk the union without changing run order (the final run identifies the closer).
  // Only inspect surviving source, and stop at its first non-whitespace character.
  int position = p_spec.m_start;
  while (position < p_spec.m_end) {
    int coveredEnd = position;
    int nextStart = p_spec.m_end;
    for (int i = p_spec.m_firstRun; i < endRun; ++i) {
      const auto &run = m_concealRuns.at(i);
      if (run.m_sourceStart <= position) {
        coveredEnd = qMax(coveredEnd, run.m_sourceEnd);
      } else {
        nextStart = qMin(nextStart, run.m_sourceStart);
      }
    }
    if (coveredEnd > position) {
      position = coveredEnd;
      continue;
    }
    while (position < nextStart) {
      if (!document()->characterAt(position++).isSpace()) {
        return true;
      }
    }
  }
  return false;
}

void TextDocumentLayout::refreshConcealGroups(bool p_queueTransitions) {
  for (auto &group : m_concealGroups) {
    bool composing = false;
    bool preeditRevealed = false;
    if (group.m_valid) {
      for (int i = group.m_firstDependency; i < group.m_firstDependency + group.m_dependencyCount;
           ++i) {
        const auto &dependency = m_concealDependencies.at(i);
        if (!dependency.isLive() || dependency.m_block.revision() != dependency.m_revision) {
          group.m_valid = false;
          break;
        }
        const auto *layout = dependency.m_block.layout();
        if (layout && !layout->preeditAreaText().isEmpty()) {
          composing = true;
          preeditRevealed |= concealGroupRevealed(group, dependency.m_block.position() +
                                                             layout->preeditAreaPosition());
        }
      }
    }
    group.m_composing = composing;
    group.m_preeditRevealed = preeditRevealed;
    const bool active = group.m_valid && group.m_hasVisibleContent && !preeditRevealed &&
                        !concealGroupRevealed(group, concealCursorPosition());
    if (group.m_active != active) {
      group.m_active = active;
      if (p_queueTransitions) {
        queueConcealGroup(group);
      }
    }
  }
}

void TextDocumentLayout::failConcealGroups(const QVector<int> &p_groups) {
  for (int index : p_groups) {
    auto &group = m_concealGroups[index];
    if (group.m_valid) {
      group.m_valid = group.m_active = false;
      queueConcealGroup(group);
    }
  }
}

void TextDocumentLayout::setConcealCursorPosition(int p_position) {
  if (isBusy()) {
    m_deferredConcealCursor = p_position;
    m_hasDeferredConcealCursor = true;
    requestIdleNotification();
    return;
  }
  const bool wasDeferred = m_hasDeferredConcealCursor;
  m_hasDeferredConcealCursor = false;
  const int oldPosition = concealCursorPosition();
  if (oldPosition == p_position && !wasDeferred) {
    return;
  }
  bool changedGroup = false;
  const auto oldAnchor = m_concealCursorAnchor;
  const auto newBlock = p_position < 0 ? QTextBlock() : document()->findBlock(p_position);
  const auto newData =
      newBlock.isValid() ? BlockLayoutData::get(newBlock) : QSharedPointer<BlockLayoutData>();
  m_concealCursorAnchor = {newBlock, newData,
                           newBlock.isValid() ? p_position - newBlock.position() : 0};
  // Membership includes the visible middle blocks of multi-block groups.
  // Cursor movement never scans the document or unrelated groups.
  const QTextBlock blocks[2] = {oldAnchor.isLive() ? oldAnchor.m_block : QTextBlock(), newBlock};
  for (int i = 0; i < 2; ++i) {
    const auto &block = blocks[i];
    if (block.isValid()) {
      for (int index : BlockLayoutData::get(block)->m_concealGroups) {
        auto &group = m_concealGroups[index];
        if (group.m_valid &&
            concealGroupRevealed(group, oldPosition) != concealGroupRevealed(group, p_position)) {
          const bool active = group.m_hasVisibleContent && !group.m_preeditRevealed &&
                              !concealGroupRevealed(group, p_position);
          if (active != group.m_active) {
            group.m_active = active;
            queueConcealGroup(group);
            changedGroup = true;
          }
        }
      }
    }
    if (i == 0 && blocks[0] == blocks[1]) {
      break;
    }
  }
  QPointer<TextDocumentLayout> guard(this);
  flushConcealRelayout();
  // A geometry callback may destroy the editor or queue a newer caret. The
  // existing idle flush will complete that latest request, even if it stays
  // in the same reveal state. Never turn a passive relayout into navigation.
  if (guard && (changedGroup || wasDeferred) && !m_hasDeferredConcealCursor &&
      concealCursorPosition() == p_position) {
    emit concealCursorSettled();
  }
}

QVector<ConcealedRange>
TextDocumentLayout::concealRunsForBlock(const QTextBlock &p_block,
                                        QVector<int> &p_failedGroups) const {
  QVector<ConcealedRange> runs;
  for (int index : BlockLayoutData::get(p_block)->m_concealGroups) {
    const auto &group = m_concealGroups.at(index);
    if (!group.m_active) {
      continue;
    }
    for (int i = group.m_spec.m_firstRun; i < group.m_spec.m_firstRun + group.m_spec.m_runCount;
         ++i) {
      const auto &run = m_concealRuns.at(i);
      if (run.m_block == p_block) {
        runs.append(run.m_range);
      }
    }
  }
  std::sort(runs.begin(), runs.end(), [this](const ConcealedRange &p_a, const ConcealedRange &p_b) {
    if (p_a.m_hiddenStart != p_b.m_hiddenStart) {
      return p_a.m_hiddenStart < p_b.m_hiddenStart;
    }
    if (p_a.m_hiddenEnd != p_b.m_hiddenEnd) {
      return p_a.m_hiddenEnd > p_b.m_hiddenEnd;
    }
    const auto &a = m_concealGroups.at(p_a.m_group).m_spec;
    const auto &b = m_concealGroups.at(p_b.m_group).m_spec;
    if (a.m_start != b.m_start) {
      return a.m_start < b.m_start;
    }
    return a.m_end != b.m_end ? a.m_end > b.m_end : p_a.m_group < p_b.m_group;
  });
  // Ownership is resolved before conflict detection. A replacement hidden
  // by an active ancestor cannot invalidate another overlapping empty hide.
  // Recompute on reveal so the descendant can return independently.
  QVector<bool> suppressed(runs.size(), false);
  for (int i = 0; i < runs.size(); ++i) {
    const auto &outer = runs.at(i);
    const auto &owner = m_concealGroups.at(outer.m_group).m_spec;
    for (int j = i + 1; j < runs.size(); ++j) {
      const auto &inner = runs.at(j);
      if (inner.m_hiddenStart >= outer.m_hiddenEnd) {
        break;
      }
      const auto &child = m_concealGroups.at(inner.m_group).m_spec;
      if (inner.m_group != outer.m_group && inner.m_hiddenEnd <= outer.m_hiddenEnd &&
          owner.m_start <= child.m_start && owner.m_end >= child.m_end) {
        suppressed[j] = true;
      }
    }
  }
  for (int i = 0; i < runs.size(); ++i) {
    if (suppressed.at(i)) {
      continue;
    }
    const auto &a = runs.at(i);
    for (int j = i + 1; j < runs.size(); ++j) {
      const auto &b = runs.at(j);
      if (b.m_hiddenStart >= a.m_hiddenEnd) {
        break;
      }
      if (!suppressed.at(j) && (!a.m_replacement.isEmpty() || !b.m_replacement.isEmpty())) {
        if (!p_failedGroups.contains(a.m_group)) {
          p_failedGroups.append(a.m_group);
        }
        if (!p_failedGroups.contains(b.m_group)) {
          p_failedGroups.append(b.m_group);
        }
      }
    }
  }
  int count = 0;
  for (int i = 0; i < runs.size(); ++i) {
    const auto &run = runs.at(i);
    if (suppressed.at(i) || p_failedGroups.contains(run.m_group)) {
      continue;
    }
    if (count && run.m_hiddenStart < runs.at(count - 1).m_hiddenEnd) {
      // Only compatible empty overlaps remain after ownership/conflicts.
      runs[count - 1].m_hiddenEnd = qMax(runs.at(count - 1).m_hiddenEnd, run.m_hiddenEnd);
    } else {
      runs[count++] = run;
    }
  }
  runs.resize(count);
  return runs;
}

QVector<QTextLayout::FormatRange>
TextDocumentLayout::concealFormatsForBlock(const QTextBlock &p_block,
                                           const QVector<ConcealedRange> &p_runs) const {
  QVector<QTextLayout::FormatRange> formats;
  const int start = p_block.position();
  const int end = start + p_block.length() - 1;
  for (int index : BlockLayoutData::get(p_block)->m_concealGroups) {
    const auto &group = m_concealGroups.at(index);
    if (!group.m_active || group.m_spec.m_format.isEmpty()) {
      continue;
    }
    const int from = qMax(start, group.m_start.position());
    const int to = qMin(end, group.m_end.position());
    if (from >= to) {
      continue;
    }
    auto format = group.m_spec.m_format;
    format.setProperty(c_concealFormatProperty, 1);
    int cursor = from - start;
    const int limit = to - start;
    for (const auto &run : p_runs) {
      if (run.m_hiddenStart >= limit) {
        break;
      }
      const auto &owner = m_concealGroups.at(run.m_group);
      if (run.m_hiddenEnd <= cursor || run.m_group == index ||
          owner.m_start.position() > group.m_start.position() ||
          owner.m_end.position() < group.m_end.position()) {
        continue;
      }
      // A hidden descendant's style must not leak into its ancestor's
      // replacement. Its visible retained source keeps the group format.
      if (run.m_hiddenStart > cursor) {
        formats.append({cursor, run.m_hiddenStart - cursor, format});
      }
      cursor = qMin(limit, run.m_hiddenEnd);
    }
    if (cursor < limit) {
      formats.append({cursor, limit - cursor, format});
    }
  }
  return formats;
}

void TextDocumentLayout::queueConcealRelayout(const QTextBlock &p_block) {
  if (!p_block.isValid()) {
    return;
  }
  auto data = BlockLayoutData::get(p_block);
  const bool alreadyQueued = std::any_of(
      m_pendingConcealBlocks.cbegin(), m_pendingConcealBlocks.cend(),
      [&](const TrackedConcealBlock &p_entry) { return p_entry.sameBlock(p_block, data); });
  if (!alreadyQueued) {
    m_pendingConcealBlocks.append({p_block, data});
  }
}

void TextDocumentLayout::flushConcealRelayout() {
  if (isBusy()) {
    requestIdleNotification();
    return;
  }
  if (m_hasDeferredConcealCursor) {
    QPointer<TextDocumentLayout> guard(this);
    setConcealCursorPosition(m_deferredConcealCursor);
    if (!guard) {
      return;
    }
  }
  if (m_hasDeferredConcealment) {
    m_hasDeferredConcealment = false;
    auto snapshot = std::move(m_deferredConcealment);
    if (m_deferredConcealRevision != document()->revision()) {
      snapshot = ConcealSnapshot();
    }
    setConcealment(snapshot);
  }
  if (m_pendingConcealBlocks.isEmpty()) {
    return;
  }
  OrderedIntSet blocks;
  for (const auto &entry : m_pendingConcealBlocks) {
    if (entry.isLive()) {
      blocks.insert(entry.m_block.blockNumber(), QMapDummyValue());
    }
  }
  m_pendingConcealBlocks.clear();
  relayout(blocks);
}

void TextDocumentLayout::layoutConcealBlocks(OrderedIntSet &p_blocks) {
  refreshConcealGroups();
  // Formatting or width changes to one run also preflight the other runs of
  // its group. Expanding by group membership, not scanning document text,
  // keeps mixed nested groups in the same atomic geometry transaction.
  QVector<bool> expanded(m_concealGroups.size(), false);
  QVector<QTextBlock> dependencies;
  QSet<int> queuedBlocks;
  dependencies.reserve(m_pendingConcealBlocks.size() + p_blocks.size());
  auto enqueueBlock = [&](const QTextBlock &p_block) {
    if (p_block.isValid()) {
      const int bn = p_block.blockNumber();
      if (!queuedBlocks.contains(bn)) {
        queuedBlocks.insert(bn);
        dependencies.append(p_block);
      }
    }
  };
  for (const auto &entry : m_pendingConcealBlocks) {
    if (entry.isLive()) {
      enqueueBlock(entry.m_block);
    }
  }
  for (auto it = p_blocks.keyBegin(); it != p_blocks.keyEnd(); ++it) {
    enqueueBlock(document()->findBlockByNumber(*it));
  }
  for (int i = 0; i < dependencies.size(); ++i) {
    const auto block = dependencies.at(i);
    p_blocks.insert(block.blockNumber(), QMapDummyValue());
    for (int index : BlockLayoutData::get(block)->m_concealGroups) {
      const auto &group = m_concealGroups.at(index);
      if (expanded.at(index) || !group.m_active) {
        continue;
      }
      expanded[index] = true;
      for (int j = group.m_firstDependency; j < group.m_firstDependency + group.m_dependencyCount;
           ++j) {
        const auto &dependency = m_concealDependencies.at(j);
        if (dependency.isLive()) {
          enqueueBlock(dependency.m_block);
        }
      }
    }
  }
  for (;;) {
    for (const auto &entry : m_pendingConcealBlocks) {
      if (entry.isLive()) {
        p_blocks.insert(entry.m_block.blockNumber(), QMapDummyValue());
      }
    }
    m_pendingConcealBlocks.clear();
    // Preflight on the real source engines, with their document formats and
    // fallback fonts. No group reaches geometry/paint until ALL its runs pass.
    for (auto it = p_blocks.keyBegin(); it != p_blocks.keyEnd(); ++it) {
      auto block = document()->findBlockByNumber(*it);
      if (!block.isValid()) {
        continue;
      }
      clearBlockLayout(block);
      if (block.isVisible() && !isCollapsedFoldedPreviewHeader(block)) {
        block.layout()->setTextOption(blockTextOption(block));
        auto data = BlockLayoutData::get(block);
        QVector<int> failedGroups;
        const auto runs = concealRunsForBlock(block, failedGroups);
        failConcealGroups(failedGroups);
        if (!failedGroups.isEmpty()) {
          continue;
        }
        ConcealGlyphAdapter preflight(block.layout(), runs, concealFormatsForBlock(block, runs),
                                      paintDevice(), *data, block.length() - 1, true);
        failConcealGroups(preflight.failedGroups());
        block.layout()->endLayout();
      }
    }
    if (!m_pendingConcealBlocks.isEmpty()) {
      continue;
    }
    for (auto it = p_blocks.keyBegin(); it != p_blocks.keyEnd(); ++it) {
      auto block = document()->findBlockByNumber(*it);
      if (block.isValid()) {
        qreal width = -1;
        if (m_tableMode) {
          auto originIt = m_tableBlockToOrigin.constFind(block.blockNumber());
          if (originIt != m_tableBlockToOrigin.cend()) {
            const auto &origin = m_tableOrigins.at(*originIt);
            width = tableCellInnerWidth(origin.m_originCol, origin.m_colSpan);
          } else {
            width = 1;
          }
        }
        layoutBlock(block, width);
      }
    }
    // A final allocation failure is still atomic: discard the implicated
    // groups and redo every dependent block before any geometry notification.
    if (m_pendingConcealBlocks.isEmpty()) {
      return;
    }
  }
}

void TextDocumentLayout::setListItemRanges(TimeStamp p_timeStamp,
                                           const QVector<md::ListItemRange> &p_ranges) {
  if (p_timeStamp < m_listItemTimeStamp ||
      (p_timeStamp == m_listItemTimeStamp && m_listItemRanges.constData() == p_ranges.constData() &&
       m_listItemRanges.size() == p_ranges.size())) {
    return;
  }
  const bool wasVisible =
      (m_listGuideForeground.isValid() && !m_listItemRanges.isEmpty()) || m_activeListItem >= 0;
  m_listItemTimeStamp = p_timeStamp;
  m_listItemRanges = p_ranges;
  m_activeListItem = m_activeListBackground.isValid() ? listItemAtPosition(m_listItemCursor) : -1;
  if (wasVisible || (m_listGuideForeground.isValid() && !m_listItemRanges.isEmpty()) ||
      m_activeListItem >= 0) {
    emit update();
  }
}

void TextDocumentLayout::setListItemDecorationColors(const QColor &p_guideForeground,
                                                     const QColor &p_activeBackground) {
  if (p_guideForeground == m_listGuideForeground && p_activeBackground == m_activeListBackground) {
    return;
  }
  const bool guidesChanged =
      p_guideForeground != m_listGuideForeground && !m_listItemRanges.isEmpty();
  const int oldActive = m_activeListItem;
  const bool backgroundChanged = p_activeBackground != m_activeListBackground;
  m_listGuideForeground = p_guideForeground;
  m_activeListBackground = p_activeBackground;
  if (backgroundChanged) {
    m_activeListItem = p_activeBackground.isValid() ? listItemAtPosition(m_listItemCursor) : -1;
  }
  if (guidesChanged || (backgroundChanged && (oldActive >= 0 || m_activeListItem >= 0))) {
    emit update();
  }
}

void TextDocumentLayout::setListItemCursorPosition(int p_position) {
  if (m_listItemCursor == p_position) {
    return;
  }
  m_listItemCursor = p_position;
  if (!m_activeListBackground.isValid()) {
    return;
  }
  const int active = listItemAtPosition(p_position);
  if (active != m_activeListItem) {
    m_activeListItem = active;
    emit update();
  }
}

int TextDocumentLayout::listItemAtPosition(int p_position) const {
  if (p_position < 0 || m_listItemRanges.isEmpty()) {
    return -1;
  }
  const auto block = document()->findBlock(p_position);
  if (!block.isValid()) {
    return -1;
  }
  const int blockNumber = block.blockNumber();
  const int column = p_position - block.position();
  const auto next = std::upper_bound(m_listItemRanges.cbegin(), m_listItemRanges.cend(), column,
                                     [blockNumber](int p_column, const md::ListItemRange &p_range) {
                                       return blockNumber < p_range.m_startBlock ||
                                              (blockNumber == p_range.m_startBlock &&
                                               p_column < p_range.m_markerStart);
                                     });
  int item = static_cast<int>(next - m_listItemRanges.cbegin()) - 1;
  while (item >= 0) {
    const auto &range = m_listItemRanges.at(item);
    if (range.m_startBlock <= blockNumber && blockNumber <= range.m_endBlock &&
        (blockNumber > range.m_startBlock || column >= range.m_markerStart)) {
      return item;
    }
    item = range.m_parent;
  }
  return -1;
}

static void fillBackground(QPainter *p_painter, const QRectF &p_rect, QBrush p_brush,
                           QRectF p_gradientRect = QRectF()) {
  p_painter->save();
  if (p_brush.style() >= Qt::LinearGradientPattern &&
      p_brush.style() <= Qt::ConicalGradientPattern) {
    if (!p_gradientRect.isNull()) {
      QTransform m = QTransform::fromTranslate(p_gradientRect.left(), p_gradientRect.top());
      m.scale(p_gradientRect.width(), p_gradientRect.height());
      p_brush.setTransform(m);
      const_cast<QGradient *>(p_brush.gradient())->setCoordinateMode(QGradient::LogicalMode);
    }
  } else {
    p_painter->setBrushOrigin(p_rect.topLeft());
  }

  p_painter->fillRect(p_rect, p_brush);
  p_painter->restore();
}

void TextDocumentLayout::blockRangeFromRect(const QRectF &p_rect, int &p_first, int &p_last) const {
  if (p_rect.isNull()) {
    p_first = 0;
    p_last = document()->blockCount() - 1;
    return;
  }

  p_first = -1;
  p_last = document()->blockCount() - 1;
  qreal y = p_rect.y();
  QTextBlock block = document()->firstBlock();
  while (block.isValid()) {
    auto info = BlockLayoutData::get(block);
    Q_ASSERT(info->hasOffset());

    if (info->top() == y || (info->top() < y && info->bottom() >= y)) {
      p_first = block.blockNumber();
      break;
    }

    block = block.next();
  }

  if (p_first == -1) {
    p_last = -1;
    return;
  }

  y += p_rect.height();
  while (block.isValid()) {
    auto info = BlockLayoutData::get(block);
    Q_ASSERT(info->hasOffset());

    if (info->bottom() > y) {
      p_last = block.blockNumber();
      break;
    }

    block = block.next();
  }
}

void TextDocumentLayout::blockRangeFromRectBS(const QRectF &p_rect, int &p_first,
                                              int &p_last) const {
  if (p_rect.isNull()) {
    p_first = 0;
    p_last = document()->blockCount() - 1;
    return;
  }

  p_first = findBlockByPosition(p_rect.topLeft());
  if (p_first == -1) {
    p_last = -1;
    return;
  }

  qreal y = p_rect.bottom();
  QTextBlock block = document()->findBlockByNumber(p_first);
  auto info = BlockLayoutData::get(block);
  if (realEqual(info->top(), p_rect.top()) && p_first > 0) {
    --p_first;
  }

  p_last = document()->blockCount() - 1;
  while (block.isValid()) {
    auto tinfo = BlockLayoutData::get(block);
    if (!tinfo->hasOffset()) {
      qWarning() << "block without offset" << block.blockNumber() << tinfo->m_offset
                 << tinfo->m_rect << tinfo->m_rect.isNull();
    }

    Q_ASSERT(tinfo->hasOffset());

    if (tinfo->bottom() > y) {
      p_last = block.blockNumber();
      break;
    }

    block = block.next();
  }
}

int TextDocumentLayout::findBlockByPosition(const QPointF &p_point) const {
  if (m_tableMode) {
    return findTableBlockByPosition(p_point, Qt::FuzzyHit);
  }
  QTextDocument *doc = document();
  int first = 0, last = doc->blockCount() - 1;
  qreal y = p_point.y();
  while (first <= last) {
    int mid = (first + last) / 2;
    QTextBlock blk = doc->findBlockByNumber(mid);
    auto info = BlockLayoutData::get(blk);
    if (!info) {
      return -1;
    }

    Q_ASSERT(info->hasOffset());
    if (info->top() <= y && info->bottom() > y) {
      // Found it.
      return mid;
    } else if (info->top() > y) {
      last = mid - 1;
    } else {
      first = mid + 1;
    }
  }

  QTextBlock blk = doc->lastBlock();
  auto info = BlockLayoutData::get(blk);
  if (y >= info->bottom()) {
    return blk.blockNumber();
  }

  return 0;
}

TextDocumentLayout::ListGuideAnchor TextDocumentLayout::listGuideAnchor(int p_item) const {
  const auto &range = m_listItemRanges.at(p_item);
  const auto block = document()->findBlockByNumber(range.m_startBlock);
  if (!block.isValid() || !block.isVisible()) {
    return {};
  }
  const auto blockData = dynamic_cast<TextBlockData *>(block.userData());
  if (!blockData) {
    return {};
  }
  const auto &data = blockData->getBlockLayoutData();
  const auto layout = block.layout();
  if (!data || !data->hasOffset() || !layout || !layout->preeditAreaText().isEmpty()) {
    return {};
  }
  const int start = range.m_markerStart;
  const int end = range.m_markerEnd;
  if (start < 0 || end <= start || end >= block.length()) {
    return {};
  }
  const auto line = layout->lineForTextPosition(start);
  if (!line.isValid() || end - 1 >= line.textStart() + line.textLength()) {
    return {};
  }
  return {(line.cursorToX(start) + line.cursorToX(end)) / 2,
          data->m_offset + line.y() + line.height(), true};
}

qreal TextDocumentLayout::listDecorationBottom(const QTextBlock &p_block,
                                               const BlockLayoutData &p_data) const {
  qreal bottom = 0;
  const auto layout = p_block.layout();
  for (int i = 0; i < layout->lineCount(); ++i) {
    const auto line = layout->lineAt(i);
    bottom = qMax(bottom, line.y() + line.height());
  }
  for (const auto &image : p_data.m_images) {
    bottom = qMax(bottom, image.m_rect.bottom());
  }
  for (const auto &widget : p_data.m_widgets) {
    bottom = qMax(bottom, widget.m_rect.bottom());
  }
  return qMin(p_data.bottom(), p_data.m_offset + bottom);
}

void TextDocumentLayout::drawActiveListItemBackground(QPainter *p_painter,
                                                      const QTextBlock &p_block,
                                                      const BlockLayoutData &p_data,
                                                      const QRectF &p_clip) const {
  const auto &range = m_listItemRanges.at(m_activeListItem);
  const int number = p_block.blockNumber();
  if (number < range.m_startBlock || number > range.m_endBlock ||
      p_block.layout()->preeditAreaText().size() > 0) {
    return;
  }
  const qreal width =
      document()->pageSize().width() <= 0 ? m_width - 2 * m_margin : availableContentWidth();
  if (width <= 0) {
    return;
  }
  const qreal bottom =
      number == range.m_endBlock ? listDecorationBottom(p_block, p_data) : p_data.bottom();
  QRectF band(m_margin, p_data.top(), width, bottom - p_data.top());
  if (!p_clip.isNull()) {
    band = band.intersected(p_clip);
  }
  if (!band.isEmpty()) {
    p_painter->fillRect(band, m_activeListBackground);
  }
}

void TextDocumentLayout::drawListItemGuides(QPainter *p_painter, const QTextBlock &p_block,
                                            const BlockLayoutData &p_data,
                                            const QVector<ActiveListGuide> &p_active,
                                            const QRectF &p_clip) const {
  const auto layout = p_block.layout();
  if (p_active.isEmpty() || !m_listGuideForeground.isValid() ||
      !layout->preeditAreaText().isEmpty()) {
    return;
  }
  const auto transform = p_painter->deviceTransform();
  bool invertible = false;
  const auto inverse = transform.inverted(&invertible);
  if (!invertible) {
    return;
  }
  // A cosmetic guide occupies one device pixel, not two logical pixels.
  const qreal halfPixel = (qAbs(inverse.m11()) + qAbs(inverse.m21())) / 2;

  // Runs are cached per visual line for all the guides crossing this block.
  // Document-backed QTextLayout::text() may be empty; query only the
  // characters needed for occlusion, without copying the block or document.
  struct WhitespaceRun {
    int m_start;
    int m_end;
    qreal m_left;
    qreal m_right;
    bool m_contiguous;
  };
  const auto doc = document();
  const int blockStart = p_block.position();
  const int blockLength = p_block.length() - 1;
  QVector<QVector<WhitespaceRun>> whitespace(layout->lineCount());
  QVector<QPair<qreal, qreal>> excluded;
  excluded.reserve(layout->lineCount() + p_data.m_images.size() + p_data.m_widgets.size());

  p_painter->save();
  p_painter->setRenderHint(QPainter::Antialiasing, false);
  QPen pen(m_listGuideForeground);
  pen.setWidth(0);
  pen.setCosmetic(true);
  pen.setStyle(Qt::SolidLine);
  pen.setCapStyle(Qt::FlatCap);
  p_painter->setPen(pen);

  for (const auto &guide : p_active) {
    if (!guide.m_anchor.m_valid) {
      continue;
    }
    const auto &range = m_listItemRanges.at(guide.m_item);
    qreal top = qMax(p_data.top(), guide.m_anchor.m_startY);
    qreal bottom = p_block.blockNumber() == range.m_endBlock ? listDecorationBottom(p_block, p_data)
                                                             : p_data.bottom();
    if (!p_clip.isNull()) {
      top = qMax(top, p_clip.top());
      bottom = qMin(bottom, p_clip.bottom());
    }
    if (bottom <= top) {
      continue;
    }
    auto devicePoint = transform.map(QPointF(guide.m_anchor.m_x, top));
    devicePoint.setX(std::floor(devicePoint.x()) + 0.5);
    const qreal x = inverse.map(devicePoint).x();
    if (!p_clip.isNull() && (x < p_clip.left() || x > p_clip.right())) {
      continue;
    }
    excluded.clear();
    for (int i = 0; i < layout->lineCount(); ++i) {
      const auto line = layout->lineAt(i);
      const qreal lineTop = p_data.m_offset + line.y();
      const qreal lineBottom = lineTop + line.height();
      if (lineBottom <= top || lineTop >= bottom) {
        continue;
      }
      const auto occupied = line.naturalTextRect();
      if (x + halfPixel <= occupied.left() || x - halfPixel >= occupied.right()) {
        continue;
      }
      bool clear = false;
      const int character = line.xToCursor(x, QTextLine::CursorOnCharacter);
      const int start = line.textStart();
      const int end = qMin(start + line.textLength(), blockLength);
      if (character >= start && character < end &&
          doc->characterAt(blockStart + character).isSpace()) {
        auto &runs = whitespace[i];
        const WhitespaceRun *run = nullptr;
        for (const auto &cached : runs) {
          if (character >= cached.m_start && character < cached.m_end) {
            run = &cached;
            break;
          }
        }
        if (!run) {
          int begin = character;
          int finish = character + 1;
          while (begin > start && doc->characterAt(blockStart + begin - 1).isSpace()) {
            --begin;
          }
          while (finish < end && doc->characterAt(blockStart + finish).isSpace()) {
            ++finish;
          }
          qreal previous = line.cursorToX(begin);
          qreal left = previous, right = previous;
          int direction = 0;
          bool contiguous = true;
          for (int c = begin + 1; c <= finish; ++c) {
            const qreal edge = line.cursorToX(c);
            const int step = edge > previous ? 1 : (edge < previous ? -1 : 0);
            if (direction && step && direction != step) {
              contiguous = false;
            }
            if (step) {
              direction = step;
            }
            left = qMin(left, edge);
            right = qMax(right, edge);
            previous = edge;
          }
          runs.append({begin, finish, left, right, contiguous});
          run = &runs.constLast();
        }
        clear = run->m_contiguous && x - halfPixel >= run->m_left && x + halfPixel <= run->m_right;
      }
      if (!clear) {
        excluded.append({lineTop, lineBottom});
      }
    }
    const auto excludePreview = [&](const QRectF &p_rect) {
      if (x >= p_rect.left() - halfPixel && x <= p_rect.right() + halfPixel) {
        excluded.append({p_data.m_offset + p_rect.top(), p_data.m_offset + p_rect.bottom()});
      }
    };
    for (const auto &image : p_data.m_images) {
      excludePreview(image.m_rect);
    }
    for (const auto &widget : p_data.m_widgets) {
      excludePreview(widget.m_rect);
    }
    std::sort(excluded.begin(), excluded.end());
    // Union the exclusions while drawing their complement, so adjacent free
    // bands become one segment rather than acquiring a cap at every line.
    for (const auto &interval : excluded) {
      if (interval.second <= top) {
        continue;
      }
      if (interval.first > top) {
        p_painter->drawLine(QPointF(x, top), QPointF(x, qMin(bottom, interval.first)));
      }
      top = qMax(top, interval.second);
      if (top >= bottom) {
        break;
      }
    }
    if (top < bottom) {
      p_painter->drawLine(QPointF(x, top), QPointF(x, bottom));
    }
  }
  p_painter->restore();
}

void TextDocumentLayout::draw(QPainter *p_painter, const PaintContext &p_context) {
  // Conservative: draw() emits nothing today, but it must never become a
  // window in which a widget can mutate the document.
  PassGuard pass(this);

  if (m_tableMode) {
    drawTable(p_painter, p_context);
    return;
  }

  // Find out the blocks.
  int first, last;
  blockRangeFromRectBS(p_context.clip, first, last);
  if (first == -1) {
    return;
  }

  p_painter->setRenderHints(QPainter::SmoothPixmapTransform | QPainter::Antialiasing);

  QTextDocument *doc = document();
  QTextBlock block = doc->findBlockByNumber(first);
  // The left margin is already carried by the position of each QTextLine (see
  // layoutLines()) and by the image/marker rects, so the drawing offset must NOT
  // add it again. Adding it here would paint everything m_margin px to the right
  // of where blockBoundingRect() reports it, which makes the cursor rects Qt
  // computes (QWidgetTextControl::cursorRect()) miss the painted cursor column.
  // The drag&drop feedback cursor repaints exactly that unexpanded rect, so the
  // mismatch made the drop position cursor invisible (#2249).
  QPointF offset(0, 0);
  QTextBlock lastBlock = doc->findBlockByNumber(last);

  const bool guidesEnabled = m_listGuideForeground.isValid() && !m_listItemRanges.isEmpty();
  QVector<ActiveListGuide> activeGuides;
  int nextItem = 0;
  if (guidesEnabled) {
    const auto next = std::lower_bound(m_listItemRanges.cbegin(), m_listItemRanges.cend(), first,
                                       [](const md::ListItemRange &p_range, int p_block) {
                                         return p_range.m_startBlock < p_block;
                                       });
    nextItem = static_cast<int>(next - m_listItemRanges.cbegin());
    for (int item = nextItem - 1; item >= 0; item = m_listItemRanges.at(item).m_parent) {
      if (m_listItemRanges.at(item).m_endBlock >= first) {
        activeGuides.append({item, listGuideAnchor(item)});
      }
    }
    std::reverse(activeGuides.begin(), activeGuides.end());
  }

  QPen oldPen = p_painter->pen();
  p_painter->setPen(p_context.palette.color(QPalette::Text));

  while (block.isValid()) {
    if (guidesEnabled) {
      const int blockNumber = block.blockNumber();
      while (!activeGuides.isEmpty() &&
             m_listItemRanges.at(activeGuides.constLast().m_item).m_endBlock < blockNumber) {
        activeGuides.removeLast();
      }
      while (nextItem < m_listItemRanges.size() &&
             m_listItemRanges.at(nextItem).m_startBlock <= blockNumber) {
        const auto &range = m_listItemRanges.at(nextItem);
        while (!activeGuides.isEmpty() && activeGuides.constLast().m_item != range.m_parent) {
          activeGuides.removeLast();
        }
        activeGuides.append({nextItem, listGuideAnchor(nextItem)});
        ++nextItem;
      }
    }
    auto info = BlockLayoutData::get(block);
    Q_ASSERT(info->hasOffset());

    // Position each block at the offset the rest of the layout publishes for
    // it - the same value blockBoundingRect() returns, and therefore the one
    // the line number border, the hit testing and the preview widget bands are
    // all placed from. Accumulating block heights here instead would make the
    // painted text drift away from all of them as soon as a single height
    // disagreed with the offset chain, drawing the source over the previews
    // until a scroll re-anchored the walk on another block.
    if (layoutGeometryLog().isDebugEnabled() && !realEqual(offset.y(), info->top()) &&
        block.blockNumber() != first) {
      qCDebug(layoutGeometryLog) << "block" << block.blockNumber() << "offset" << info->top()
                                 << "disagrees with the accumulated height chain" << offset.y()
                                 << "by" << (info->top() - offset.y());
    }

    offset.setY(info->top());

    const QRectF &rect = info->m_rect;
    QTextLayout *layout = block.layout();
    if (!block.isVisible()) {
      offset.ry() += rect.height();
      if (block == lastBlock) {
        break;
      }

      block = block.next();
      continue;
    }

    QTextBlockFormat blockFormat = block.blockFormat();
    QBrush bg = blockFormat.background();
    if (bg != Qt::NoBrush) {
      int x = offset.x();
      int y = offset.y();
      fillBackground(p_painter, rect.adjusted(x, y, x, y), bg);
    }

    if (m_activeListBackground.isValid() && m_activeListItem >= 0) {
      drawActiveListItemBackground(p_painter, block, *info, p_context.clip);
    }
    if (guidesEnabled) {
      drawListItemGuides(p_painter, block, *info, activeGuides, p_context.clip);
    }
    drawBlock(p_painter, block, offset, p_context,
              p_context.clip.isValid() ? p_context.clip : QRectF(), true);

    offset.ry() += rect.height();
    if (block == lastBlock) {
      break;
    }

    block = block.next();
  }

  p_painter->setPen(oldPen);
}

QVector<QTextLayout::FormatRange>
TextDocumentLayout::formatRangeFromSelection(const QTextBlock &p_block,
                                             const QVector<Selection> &p_selections) const {
  QVector<QTextLayout::FormatRange> ret;

  int blpos = p_block.position();
  int bllen = p_block.length();
  const auto appendRange = [&](const QTextLayout::FormatRange &p_range) {
    ret.append(p_range);
    if (!p_range.format.boolProperty(c_cursorLineFormatProperty) ||
        p_range.format.background().style() == Qt::NoBrush) {
      return;
    }
    // Qt paints extra-selection backgrounds over syntax backgrounds. Restore
    // real source fills directly after the passive cursor-line fill, so later
    // search, selected-text and other explicit overlays keep their precedence.
    for (const auto &source : p_block.layout()->formats()) {
      const auto background = source.format.background();
      if (background.style() == Qt::NoBrush) {
        continue;
      }
      const int start = qMax(p_range.start, source.start);
      const qint64 end =
          qMin(qint64(p_range.start) + p_range.length, qint64(source.start) + source.length);
      if (start < end) {
        QTextLayout::FormatRange restored;
        restored.start = start;
        restored.length = int(end - start);
        restored.format.setBackground(background);
        ret.append(restored);
      }
    }
  };
  for (int i = 0; i < p_selections.size(); ++i) {
    const QAbstractTextDocumentLayout::Selection &range = p_selections.at(i);
    if (m_tableMode && range.cursor.hasComplexSelection()) {
      continue;
    }
    const int selStart = range.cursor.selectionStart() - blpos;
    const int selEnd = range.cursor.selectionEnd() - blpos;
    if (selStart < bllen && selEnd > 0 && selEnd > selStart) {
      QTextLayout::FormatRange o;
      if (BlockLayoutData::get(p_block)->m_collapsedFoldedHeader) {
        o.start = 0;
        o.length = 1;
      } else {
        o.start = concealLayoutPosition(p_block.layout(), selStart);
        o.length = concealLayoutPosition(p_block.layout(), selEnd, true) - o.start;
      }
      o.format = range.format;
      appendRange(o);
    } else if (!range.cursor.hasSelection() &&
               range.format.hasProperty(QTextFormat::FullWidthSelection) &&
               p_block.contains(range.cursor.position())) {
      // For full width selections we don't require an actual selection, just
      // a position to specify the line. that's more convenience in usage.
      QTextLayout::FormatRange o;
      const bool collapsedHeader = BlockLayoutData::get(p_block)->m_collapsedFoldedHeader;
      QTextLine l = p_block.layout()->lineForTextPosition(
          collapsedHeader ? 0 : range.cursor.position() - blpos);
      if (!l.isValid()) {
        qWarning() << "invalid layout lineForTextPosition" << p_block.blockNumber()
                   << range.cursor.position() << blpos;
        Q_ASSERT(false);
        continue;
      }
      o.start = l.textStart();
      o.length = l.textLength();
      if (o.start + o.length == bllen - 1) {
        ++o.length; // include newline
      }

      o.format = range.format;
      appendRange(o);
    }
  }

  return ret;
}

int TextDocumentLayout::hitTest(const QPointF &p_point, Qt::HitTestAccuracy p_accuracy) const {
  const int bn =
      m_tableMode ? findTableBlockByPosition(p_point, p_accuracy) : findBlockByPosition(p_point);
  if (bn == -1) {
    return -1;
  }

  QTextBlock block = document()->findBlockByNumber(bn);
  Q_ASSERT(block.isValid());
  const auto data = BlockLayoutData::get(block);
  return hitTestBlock(block, p_point - data->origin(), p_accuracy);
}

int TextDocumentLayout::hitTestBlock(const QTextBlock &p_block, const QPointF &p_localPos,
                                     Qt::HitTestAccuracy p_accuracy) const {
  const QTextBlock &block = p_block;
  QTextLayout *layout = block.layout();
  int off = 0;
  const auto data = BlockLayoutData::get(block);
  const QPointF pos = p_localPos;
  if (data->m_collapsedFoldedHeader) {
    if (p_accuracy == Qt::ExactHit) {
      return data->m_collapsedHeaderDotRect.contains(pos) ? block.position() : -1;
    }
    return block.position();
  }
  const auto markerHit = [&](int p_line) {
    for (const auto &marker : data->m_concealMarkers) {
      const int start = concealLayoutPosition(layout, marker.m_hiddenStart);
      if (marker.m_rect.width() > 0 && marker.m_rect.contains(pos) &&
          layout->lineForTextPosition(start).lineNumber() == p_line) {
        return block.position() + start;
      }
    }
    return -1;
  };
  const auto visibleBoundary = [&](const QTextLine &p_line, int p_position) {
    const auto hidden = [&](int p_column) {
      for (const auto &marker : data->m_concealMarkers) {
        if (p_column >= concealLayoutPosition(layout, marker.m_hiddenStart) &&
            p_column < concealLayoutPosition(layout, marker.m_hiddenEnd, true)) {
          return true;
        }
      }
      return false;
    };
    for (const auto &marker : data->m_concealMarkers) {
      const int start = concealLayoutPosition(layout, marker.m_hiddenStart);
      const int end = concealLayoutPosition(layout, marker.m_hiddenEnd, true);
      if (marker.m_rect.width() != 0 || p_position < start || p_position >= end) {
        continue;
      }
      // Probe the visual sides, not logical +/- 1: the neighbor of an empty
      // bidi run can belong to a different embedding level. Reject the native
      // clamped answer when that side has no actual visible source glyph.
      const qreal x = marker.m_rect.x();
      const qreal direction = pos.x() < x ? -1 : 1;
      for (qreal side : {direction, -direction}) {
        const qreal probe = x + side / 64;
        const int neighbor = p_line.xToCursor(probe, QTextLine::CursorOnCharacter);
        if (neighbor < p_line.textStart() || neighbor >= p_line.textStart() + p_line.textLength() ||
            hidden(neighbor)) {
          continue;
        }
        const qreal leading = p_line.cursorToX(neighbor, QTextLine::Leading);
        const qreal trailing = p_line.cursorToX(neighbor, QTextLine::Trailing);
        if (probe > qMin(leading, trailing) && probe < qMax(leading, trailing)) {
          return neighbor;
        }
      }
      return end;
    }
    return p_position;
  };
  if (p_accuracy == Qt::ExactHit) {
    for (int i = 0; i < layout->lineCount(); ++i) {
      QTextLine line = layout->lineAt(i);
      const QRectF lr = line.naturalTextRect();
      if (pos.x() > lr.left() && pos.x() < lr.right() && pos.y() > lr.top() &&
          pos.y() < lr.bottom()) {
        const int concealed = markerHit(i);
        return concealed >= 0
                   ? concealed
                   : block.position() +
                         visibleBoundary(line,
                                         line.xToCursor(pos.x(), QTextLine::CursorOnCharacter));
      }
    }

    return -1;
  }

  // Resolve the line vertically. A block reserves m_leadingSpaceOfLine above
  // every line, so a point may land outside all natural text rects while still
  // being inside the block. In such a gap the x coordinate must still be
  // honored, otherwise the cursor collapses to the line boundary.
  const int lineCount = layout->lineCount();
  if (pos.y() < 0) {
    // Above the whole document. findBlockByPosition() falls back to the first
    // block here, so keep the block start instead of resolving horizontally.
    return block.position();
  }

  int targetLine = -1;
  for (int i = 0; i < lineCount; ++i) {
    QTextLine line = layout->lineAt(i);
    const QRectF lr = line.naturalTextRect();
    if (pos.y() >= lr.bottom()) {
      // Below this line. Keep looking at the following ones.
      continue;
    }

    targetLine = i;
    if (pos.y() < lr.top() && i > 0) {
      // Within the gap above this line. layoutLines() reserves
      // m_leadingSpaceOfLine there plus, when this line owns an inline
      // preview, the image space. Only the plain leading space is shared with
      // the previous line; image space stays with the line owning the image.
      const QTextLine prevLine = layout->lineAt(i - 1);
      const qreal reserved = line.y() - (prevLine.y() + prevLine.height());
      const QRectF prevRect = prevLine.naturalTextRect();
      if (reserved <= m_leadingSpaceOfLine + 1e-6 &&
          pos.y() - prevRect.bottom() < lr.top() - pos.y()) {
        targetLine = i - 1;
      }
    }

    break;
  }

  if (targetLine != -1) {
    const int concealed = markerHit(targetLine);
    if (concealed >= 0) {
      return concealed;
    }
    const auto line = layout->lineAt(targetLine);
    off = line.xToCursor(pos.x(), QTextLine::CursorBetweenCharacters);
    int sourceColumn = off;
    const int preedit = layout->preeditAreaPosition();
    const int preeditLength = layout->preeditAreaText().size();
    if (preeditLength > 0) {
      // Neither composition endpoint may be pulled into an adjacent hidden
      // group, including by visibleBoundary's ordinary zero-width fallback.
      if (off >= preedit && off <= preedit + preeditLength) {
        return block.position() + off;
      }
      if (off > preedit) {
        sourceColumn -= preeditLength;
      }
      if (sourceColumn == preedit) {
        return block.position() + off;
      }
    }
    for (const auto &marker : data->m_concealMarkers) {
      const int start = concealLayoutPosition(layout, marker.m_hiddenStart);
      const int end = concealLayoutPosition(layout, marker.m_hiddenEnd, true);
      if (marker.m_rect.width() != 0 || off < start || off > end ||
          layout->lineForTextPosition(start).lineNumber() != targetLine) {
        continue;
      }
      const int closing =
          persistentConcealClusterAt(persistentConcealSpans(block), sourceColumn).m_firstClosing;
      if (closing >= 0) {
        const int boundary = concealLayoutPosition(layout, closing);
        if (layout->lineForTextPosition(boundary).lineNumber() == targetLine) {
          return block.position() + boundary;
        }
      }
      break;
    }
    off = visibleBoundary(line, off);
  } else if (lineCount > 0) {
    // Below every line of the block, such as the preview image area. Keep the
    // cursor at the end of the block.
    const QTextLine line = layout->lineAt(lineCount - 1);
    off = line.textStart() + line.textLength();
  }

  return block.position() + off;
}

bool TextDocumentLayout::concealedSourceAt(const QPointF &p_point, int &p_start, int &p_end,
                                           QRectF &p_rect) const {
  const int blockNumber = findBlockByPosition(p_point);
  if (blockNumber < 0) {
    return false;
  }
  const auto block = document()->findBlockByNumber(blockNumber);
  const auto data = BlockLayoutData::get(block);
  if (!block.isVisible() || !data->hasOffset() || !block.layout()->preeditAreaText().isEmpty()) {
    return false;
  }
  const QPointF point = p_point - data->origin();
  int position = -1;
  int markerOwner = -1;
  for (const auto &marker : data->m_concealMarkers) {
    if (marker.m_rect.width() > 0 && marker.m_rect.contains(point)) {
      markerOwner = marker.m_group;
      position = block.position() + marker.m_hiddenStart;
      break;
    }
  }
  if (position < 0) {
    for (int i = 0; i < block.layout()->lineCount(); ++i) {
      const auto line = block.layout()->lineAt(i);
      if (!line.naturalTextRect().contains(point)) {
        continue;
      }
      const int column = line.xToCursor(point.x(), QTextLine::CursorOnCharacter);
      if (column < line.textStart() || column >= line.textStart() + line.textLength()) {
        continue;
      }
      bool hidden = false;
      for (const auto &marker : data->m_concealMarkers) {
        hidden |= column >= marker.m_hiddenStart && column < marker.m_hiddenEnd;
      }
      const qreal leading = line.cursorToX(column, QTextLine::Leading);
      const qreal trailing = line.cursorToX(column, QTextLine::Trailing);
      if (!hidden && point.x() >= qMin(leading, trailing) && point.x() < qMax(leading, trailing)) {
        position = block.position() + column;
      }
      break;
    }
  }
  if (position < 0) {
    return false;
  }
  int owner = -1;
  for (int index : data->m_concealGroups) {
    const auto &group = m_concealGroups.at(index);
    if (!group.m_active || !group.m_spec.m_tooltip || position < group.m_start.position() ||
        position >= group.m_end.position() || (markerOwner >= 0 && markerOwner != index)) {
      continue;
    }
    bool compact = false;
    for (int i = group.m_spec.m_firstRun;
         !compact && i < group.m_spec.m_firstRun + group.m_spec.m_runCount; ++i) {
      const auto &run = m_concealRuns.at(i);
      if (run.m_block.isVisible()) {
        for (const auto &marker : BlockLayoutData::get(run.m_block)->m_concealMarkers) {
          compact |= marker.m_group == index;
        }
      }
    }
    if (compact && (owner < 0 || group.m_end.position() - group.m_start.position() <
                                     m_concealGroups.at(owner).m_end.position() -
                                         m_concealGroups.at(owner).m_start.position())) {
      owner = index;
    }
  }
  if (owner < 0) {
    return false;
  }
  const auto &group = m_concealGroups.at(owner);
  p_start = group.m_start.position();
  p_end = group.m_end.position();
  p_rect = sourceTextRect(p_start, p_end);
  return true;
}

int TextDocumentLayout::pageCount() const { return 1; }

QSizeF TextDocumentLayout::documentSize() const { return QSizeF(m_width, m_height); }

QRectF TextDocumentLayout::frameBoundingRect(QTextFrame *p_frame) const {
  if (m_tableMode) {
    ensureTableLayoutValid();
    if (qobject_cast<QTextTable *>(p_frame)) {
      return m_tableRect;
    }
    return QRectF(0, 0, qMax(document()->pageSize().width(), m_width), m_height);
  }
  Q_UNUSED(p_frame);
  return QRectF(0, 0, qMax(document()->pageSize().width(), m_width), qreal(INT_MAX));
}

// Sometimes blockBoundingRect() may be called before documentChanged().
QRectF TextDocumentLayout::blockBoundingRect(const QTextBlock &p_block) const {
  if (!p_block.isValid()) {
    return QRectF();
  }
  PassGuard pass(const_cast<TextDocumentLayout *>(this));

  if (m_tableMode) {
    ensureTableLayoutValid();
    auto info = BlockLayoutData::get(p_block);
    if (!info->hasOffset()) {
      const_cast<TextDocumentLayout *>(this)->layoutTableFull();
    }
    return info->m_rect.translated(info->origin());
  }

  auto info = BlockLayoutData::get(p_block);
  if (!info->hasOffset()) {
    auto self = const_cast<TextDocumentLayout *>(this);
    const bool wasNull = info->isNull();
    if (wasNull) {
      self->layoutBlockAndUpdateOffset(p_block);
    } else {
      self->updateOffset(p_block);
    }

    qCDebug(layoutGeometryLog) << "lazy repair of block" << p_block.blockNumber()
                               << (wasNull ? "(relayout)" : "(offset only)") << "-> offset"
                               << info->m_offset << "height" << info->m_rect.height();

    // Both repairs move the offsets of the following blocks, and this entry
    // point is reached from painting and hit testing, which run no document
    // size pass afterwards. Without republishing here, the reserved bands move
    // with the text while the widgets stay behind and end up drawn on top of
    // the source. The emitter is a no-op when nothing actually moved.
    self->updateWidgetPreviewGeometry();
  }

  return info->m_rect.translated(info->origin());
}

void TextDocumentLayout::documentChanged(int p_from, int p_charsRemoved, int p_charsAdded) {
  PassGuard pass(this);

  QTextDocument *doc = document();
  int newBlockCount = doc->blockCount();
  m_concealBlocks.erase(
      std::remove_if(m_concealBlocks.begin(), m_concealBlocks.end(),
                     [](const TrackedConcealBlock &p_entry) { return !p_entry.isLive(); }),
      m_concealBlocks.end());

  // Update the margin.
  m_margin = doc->documentMargin();

  // Dependency invalidation precedes even lazy bounding-rect repairs. Edits
  // or preedit inside a group must reveal its distant runs, not unrelated groups.
  if (!m_concealGroups.isEmpty()) {
    refreshConcealGroups();
    bool needsGroupLayout = !m_pendingConcealBlocks.isEmpty();
    const auto first = doc->findBlock(p_from);
    const auto last = doc->findBlock(qMin(doc->characterCount() - 1, p_from + p_charsAdded));
    auto block = first;
    while (!needsGroupLayout && block.isValid()) {
      for (int group : BlockLayoutData::get(block)->m_concealGroups) {
        needsGroupLayout |= m_concealGroups.at(group).m_active;
      }
      if (block == last) {
        break;
      }
      block = block.next();
    }
    if (needsGroupLayout) {
      OrderedIntSet affected;
      for (block = first; block.isValid(); block = block.next()) {
        affected.insert(block.blockNumber(), QMapDummyValue());
        if (block == last) {
          break;
        }
      }
      m_blockCount = newBlockCount;
      relayout(affected);
      return;
    }
    // Unrelated edits and edits in already revealed groups retain the ordinary
    // same-height single-block path; merely having a URL elsewhere is not enough.
  }

  if (m_tableMode) {
    const qreal targetWidth = doc->pageSize().width();
    QTextTable *table = findDocumentTable();
    const bool structureIntact = m_tableStructureValid && table && newBlockCount == m_blockCount &&
                                 table->rows() == m_tableRows && table->columns() == m_tableCols &&
                                 realEqual(m_tableLayoutWidth, targetWidth);
    if (structureIntact) {
      OrderedIntSet dirtyBlocks;
      QTextBlock startBlk = doc->findBlock(p_from);
      const int endPos = qMin(qMax(0, doc->characterCount() - 1), p_from + p_charsAdded);
      QTextBlock endBlk = doc->findBlock(endPos);
      bool allKnownOrigins = startBlk.isValid();
      for (QTextBlock b = startBlk; b.isValid(); b = b.next()) {
        if (!m_tableBlockToOrigin.contains(b.blockNumber())) {
          allKnownOrigins = false;
          break;
        }
        dirtyBlocks.insert(b.blockNumber(), QMapDummyValue());
        if (b == endBlk) {
          break;
        }
      }
      if (allKnownOrigins && !dirtyBlocks.isEmpty()) {
        layoutTableIncremental(dirtyBlocks);
        return;
      }
    }
    m_tableStructureValid = false;
    layoutTableFull();
    return;
  }

  int charsChanged = p_charsRemoved + p_charsAdded;

  QTextBlock changeStartBlock = doc->findBlock(p_from);
  // May be an invalid block.
  QTextBlock changeEndBlock;
  if (p_charsRemoved == p_charsAdded && newBlockCount == m_blockCount &&
      changeStartBlock.position() == p_from && changeStartBlock.length() == p_charsAdded) {
    // TODO: we may need one more next block.
    changeEndBlock = changeStartBlock;
  } else {
    changeEndBlock = doc->findBlock(p_from + charsChanged);
  }

  /*
  qDebug() << "documentChanged" << p_from << p_charsRemoved << p_charsAdded
           << m_blockCount << newBlockCount
           << changeStartBlock.blockNumber() << changeEndBlock.blockNumber();
  */

  bool needRelayout = true;
  if (changeStartBlock == changeEndBlock && newBlockCount == m_blockCount) {
    // Change single block internal only.
    QTextBlock block = changeStartBlock;
    if (block.isValid() && block.length()) {
      needRelayout = false;
      QRectF oldBr = blockBoundingRect(block);
      clearBlockLayout(block);
      layoutBlockAndUpdateOffset(block);
      QRectF newBr = blockBoundingRect(block);
      // Only one block is affected.
      if (newBr.height() == oldBr.height()) {
        // Update document size.
        updateDocumentSizeWithOneBlockChanged(block);

        emit updateBlock(block);
        return;
      }
    }
  }

  if (needRelayout) {
    QTextBlock block = changeStartBlock;
    do {
      clearBlockLayout(block);
      layoutBlock(block);
      if (block == changeEndBlock) {
        break;
      }

      block = block.next();
    } while (block.isValid());

    updateOffset(changeStartBlock);
  }

  m_blockCount = newBlockCount;

  updateDocumentSize();

  // TODO: Update the view of all the blocks after changeStartBlock.
  qreal offset = BlockLayoutData::get(changeStartBlock)->m_offset;
  emit update(QRectF(0., offset, 1000000000., 1000000000.));
}

// MUST layout out the block after clearBlockLayout().
// TODO: Do we need to clear all the offset after @p_block?
void TextDocumentLayout::clearBlockLayout(QTextBlock &p_block) {
  p_block.clearLayout();
  auto info = BlockLayoutData::get(p_block);
  m_concealGeometryChanged |= !info->m_concealMarkers.isEmpty();
  info->reset();
}

// From Qt's qguiapplication_p.h.
static Qt::Alignment visualAlignment(Qt::LayoutDirection p_direction, Qt::Alignment p_alignment) {
  if (!(p_alignment & Qt::AlignHorizontal_Mask)) {
    p_alignment |= Qt::AlignLeft;
  }

  if (!(p_alignment & Qt::AlignAbsolute) && (p_alignment & (Qt::AlignLeft | Qt::AlignRight))) {
    if (p_direction == Qt::RightToLeft) {
      p_alignment ^= (Qt::AlignLeft | Qt::AlignRight);
    }

    p_alignment |= Qt::AlignAbsolute;
  }

  return p_alignment;
}

QTextOption TextDocumentLayout::blockTextOption(const QTextBlock &p_block) const {
  auto option = document()->defaultTextOption();
  const auto direction = p_block.textDirection();
  option.setTextDirection(direction);
  auto alignment = option.alignment();
  const auto blockFormat = p_block.blockFormat();
  if (blockFormat.hasProperty(QTextFormat::BlockAlignment)) {
    alignment = blockFormat.alignment();
  }
  option.setAlignment(visualAlignment(direction, alignment));
  return option;
}

void TextDocumentLayout::layoutBlock(const QTextBlock &p_block, qreal p_availableWidth) {
  QTextDocument *doc = document();
  Q_ASSERT(m_margin == doc->documentMargin());

  if (!p_block.isVisible()) {
    // Invisible (folded) blocks get zero height but non-null rect to preserve
    // BlockLayoutData sentinel semantics (isNull() checks width AND height).
    QTextLayout *tl = p_block.layout();
    const auto formats = sourceFormats(tl);
    if (formats != tl->formats()) {
      tl->engine()->setFormats(formats);
    }
    setConcealCachePolicy(tl, *BlockLayoutData::get(p_block), false);
    tl->beginLayout();
    tl->endLayout();
    const_cast<QTextBlock &>(p_block).setLineCount(0);

    auto info = BlockLayoutData::get(p_block);
    info->reset();
    info->m_rect = QRectF(0, 0, m_tableMode ? 1.0 : (m_margin * 2 + c_cursorGeometryWidth), 0);
    return;
  }

  QTextLayout *tl = p_block.layout();
  const auto option = blockTextOption(p_block);
  tl->setTextOption(option);

  int extraMargin = 0;
  if (option.flags() & QTextOption::AddSpaceForLineAndParagraphSeparators) {
    QFontMetrics fm(p_block.charFormat().font());
    extraMargin += fm.horizontalAdvance(QChar(0x21B5));
  }

  qreal availableWidth = p_availableWidth;
  if (availableWidth < 0) {
    availableWidth = doc->pageSize().width();
    if (availableWidth <= 0) {
      availableWidth = qreal(INT_MAX);
    }
    availableWidth -= (2 * m_margin + extraMargin + m_cursorMargin + c_cursorGeometryWidth);
  } else {
    availableWidth = qMax<qreal>(1.0, availableWidth - extraMargin);
  }
  QVector<Marker> markers;
  QVector<ImagePaintData> images;
  QVector<WidgetPaintData> widgets;
  QVector<Marker> widgetMarkers;

  if (isCollapsedFoldedPreviewHeader(p_block)) {
    const auto formats = sourceFormats(tl);
    if (formats != tl->formats()) {
      tl->engine()->setFormats(formats);
    }
    auto info = BlockLayoutData::get(p_block);
    setConcealCachePolicy(tl, *info, false);

    QTextOption dotOption;
    dotOption.setAlignment(Qt::AlignLeft);
    dotOption.setTextDirection(Qt::LeftToRight);
    tl->setTextOption(dotOption);

    tl->beginLayout();
    QTextLine line = tl->createLine();
    if (line.isValid()) {
      line.setNumColumns(0);
      line.setPosition(QPointF(m_margin, m_leadingSpaceOfLine));
    }
    tl->endLayout();

    const QFontMetricsF fm(p_block.charFormat().font());
    const qreal dotWidth = qMax<qreal>(1.0, fm.horizontalAdvance(QString(3, QChar(0x00b7))));
    const qreal dotHeight = line.isValid() && line.height() > 0 ? line.height() : fm.height();
    const QRectF dotRect(m_margin, m_leadingSpaceOfLine, dotWidth, dotHeight);

    const_cast<QTextBlock &>(p_block).setLineCount(tl->lineCount());
    info->m_concealMarkers.clear();
    info->m_concealPreflightMarkers.clear();
    finishBlockLayout(p_block, markers, images, widgets, widgetMarkers, true, dotRect,
                      availableWidth);
    const int cursorPos = concealCursorPosition();
    if (cursorPos > p_block.position() && cursorPos < p_block.position() + p_block.length()) {
      requestIdleNotification();
    }
    return;
  }

  qreal widgetRight = 0;
  layoutLines(p_block, tl, markers, images, widgets, widgetMarkers, availableWidth, 0, widgetRight);

  // Set this block's line count to its layout's line count.
  // That is one block may occupy multiple visual lines.
  const_cast<QTextBlock &>(p_block).setLineCount(p_block.isVisible() ? tl->lineCount() : 0);

  // Update the info about this block.
  finishBlockLayout(p_block, markers, images, widgets, widgetMarkers);
  // A source-aligned inline card may extend beyond the source text in NoWrap
  // mode. Keep its tail reachable through the editor's horizontal scrollbar.
  auto info = BlockLayoutData::get(p_block);
  if (m_tableMode && p_availableWidth >= 0) {
    info->m_rect.setWidth(qMax(info->m_rect.width(), p_availableWidth));
  } else {
    info->m_rect.setWidth(
        qMax(info->m_rect.width(), widgetRight + m_margin + c_cursorGeometryWidth));
  }
}

void TextDocumentLayout::updateOffsetBefore(const QTextBlock &p_block) {
  auto info = BlockLayoutData::get(p_block);
  Q_ASSERT(!info->isNull());

  const int blockNum = p_block.blockNumber();
  if (blockNum == 0) {
    info->m_offset = 0;
  } else {
    QTextBlock blk = p_block.previous();
    while (blk.isValid()) {
      auto pinfo = BlockLayoutData::get(blk);
      if (!pinfo->hasOffset()) {
        int num = blk.blockNumber();
        if (pinfo->isNull()) {
          layoutBlock(blk);
        }

        if (num == 0) {
          pinfo->m_offset = 0;
        } else {
          blk = blk.previous();
          continue;
        }
      }

      // Now we reach a block with offset.
      qreal offset = pinfo->bottom();
      blk = blk.next();
      while (blk.isValid() && blk.blockNumber() <= blockNum) {
        auto ninfo = BlockLayoutData::get(blk);
        Q_ASSERT(!ninfo->isNull());
        ninfo->m_offset = offset;
        offset = ninfo->bottom();
        blk = blk.next();
      }

      break;
    }

    Q_ASSERT(info->hasOffset());
  }
}

// NOTICE: It will skip non-layouted or offset-non-changed blocks.
// So if you relayout separated blocks, you need to updateOffsetAfter() for each
// of them.
void TextDocumentLayout::updateOffsetAfter(const QTextBlock &p_block) {
  auto info = BlockLayoutData::get(p_block);
  Q_ASSERT(info->hasOffset());
  qreal offset = info->bottom();
  QTextBlock blk = p_block.next();
  while (blk.isValid()) {
    auto ninfo = BlockLayoutData::get(blk);
    if (ninfo->isNull()) {
      break;
    }

    if (realEqual(ninfo->m_offset, offset)) {
      break;
    }

    ninfo->m_offset = offset;
    offset = ninfo->bottom();
    blk = blk.next();
  }
}

qreal TextDocumentLayout::layoutLines(const QTextBlock &p_block, QTextLayout *p_tl,
                                      QVector<Marker> &p_markers, QVector<ImagePaintData> &p_images,
                                      QVector<WidgetPaintData> &p_widgets,
                                      QVector<Marker> &p_widgetMarkers, qreal p_availableWidth,
                                      qreal p_height, qreal &p_widgetRight) {
  Q_ASSERT(p_block.isValid());
  p_widgetRight = 0;

  // Handle block inline image.
  QVector<PreviewData *> previewData;
  const QVector<PreviewData *> *pPreviewData = nullptr;
  if (m_previewEnabled) {
    previewData = unclaimedPreviewData(p_block);
    for (auto data : previewData) {
      auto imageData = data ? data->getImageData() : nullptr;
      if (imageData && imageData->m_inline) {
        pPreviewData = &previewData;
        break;
      }
    }
  }

  // Interactive preview widgets placed above their visual line.
  QVector<const WidgetPreviewSpec *> inlineWidgets;
  QVector<bool> inlineWidgetPlaced;
  if (m_previewEnabled) {
    inlineWidgets = widgetSpecsForBlock(p_block, PreviewPlacement::InlineAboveLine);
    inlineWidgetPlaced.fill(false, inlineWidgets.size());
  }

  const int blockPos = p_block.position();

  auto info = BlockLayoutData::get(p_block);
  QVector<int> failedGroups;
  const auto runs = concealRunsForBlock(p_block, failedGroups);
  failConcealGroups(failedGroups);
  const QVector<md::ElementRegion> activeLineBreaks =
      (m_tableMode && info->m_lineBreaksRevision == p_block.revision())
          ? info->m_lineBreaks
          : QVector<md::ElementRegion>();
  ConcealGlyphAdapter concealment(p_tl, runs, concealFormatsForBlock(p_block, runs), paintDevice(),
                                  *info, p_block.length() - 1, false, activeLineBreaks);
  failConcealGroups(concealment.failedGroups());
  ForcedLineBreakAdapter forcedBreaks(p_tl, activeLineBreaks, p_block.length() - 1);

  int imgIdx = 0;
  while (true) {
    QTextLine line = p_tl->createLine();
    if (!line.isValid()) {
      break;
    }

    // Will introduce extra space on macOS.
    // line.setLeadingIncluded(true);
    forcedBreaks.layoutLine(line, p_availableWidth);
    p_height += m_leadingSpaceOfLine;

    if (pPreviewData) {
      QVector<const PreviewImageData *> images;
      QVector<QPair<qreal, qreal>> imageRange;
      const qreal lineMargin = m_tableMode ? 0.0 : m_margin;
      qreal imgHeight =
          fetchInlineImagesForOneLine(*pPreviewData, &line, lineMargin, imgIdx, images, imageRange);
      for (int i = 0; i < images.size(); ++i) {
        const qreal xEnd = imageRange[i].second;
        layoutInlineImage(images[i], p_height, imgHeight, imageRange[i].first, xEnd, p_markers,
                          p_images);
      }

      if (!images.isEmpty()) {
        p_height += imgHeight + c_markerThickness * 2 + c_imagePadding * 2;
      }
    }

    if (!inlineWidgets.isEmpty()) {
      // Reserve one shared band above this visual line for every widget
      // anchored to it, using the same ownership rule as
      // inlinePlacementWidth() so the measured and assigned widths agree.
      QVector<int> onThisLine;
      QVector<QPair<qreal, qreal>> spans;
      qreal bandHeight = 0;
      for (int i = 0; i < inlineWidgets.size(); ++i) {
        if (inlineWidgetPlaced[i]) {
          continue;
        }

        const auto *spec = inlineWidgets[i];
        qreal startX = 0;
        qreal endX = 0;
        if (!lineClaimsRange(line, spec->m_startPos - blockPos, spec->m_endPos - blockPos, false,
                             &startX, &endX)) {
          continue;
        }

        if (spec->m_fullWidth) {
          // Exclusive bands precede the ordinary shared band on this visual
          // line. Content and marker both stay anchored to the source span.
          p_height += c_widgetPreviewPadding;
          WidgetPaintData wpd;
          wpd.m_id = spec->m_id;
          qreal width = qMax<qreal>(0, spec->m_width);
          if (p_tl->textOption().wrapMode() != QTextOption::NoWrap) {
            width = qMin(width, qMax<qreal>(0, p_availableWidth - (startX - m_margin)));
          }
          wpd.m_rect = QRectF(startX, p_height, width, spec->m_height);
          p_widgetRight = qMax(p_widgetRight, wpd.m_rect.right());
          p_widgets.append(wpd);
          p_height += spec->m_height + c_widgetPreviewPadding;
          Marker mk;
          mk.m_start = QPointF(startX, p_height + c_markerThickness);
          mk.m_end = QPointF(endX, p_height + c_markerThickness);
          p_widgetMarkers.append(mk);
          p_height += c_markerThickness * 2;
          inlineWidgetPlaced[i] = true;
          continue;
        }

        onThisLine.append(i);
        spans.append(QPair<qreal, qreal>(startX, endX));
        bandHeight = qMax(bandHeight, spec->m_height);
        inlineWidgetPlaced[i] = true;
      }

      if (!onThisLine.isEmpty() && bandHeight > 0) {
        p_height += c_widgetPreviewPadding;
        for (int i = 0; i < onThisLine.size(); ++i) {
          const auto *spec = inlineWidgets[onThisLine[i]];
          WidgetPaintData wpd;
          wpd.m_id = spec->m_id;
          const qreal spanWidth = spans[i].second - spans[i].first;
          wpd.m_rect = QRectF(spans[i].first, p_height + bandHeight - spec->m_height,
                              qMax<qreal>(0, spanWidth), spec->m_height);
          p_widgets.append(wpd);
        }
        p_height += bandHeight + c_widgetPreviewPadding;

        // Dashed marker right below the band, spanning the claimed text range,
        // mirroring what layoutInlineImage() does for inline images. The rects
        // above are already final, so the extra height must be added only now.
        const qreal mky = p_height + c_markerThickness;
        for (int i = 0; i < onThisLine.size(); ++i) {
          Marker mk;
          mk.m_start = QPointF(spans[i].first, mky);
          mk.m_end = QPointF(spans[i].second, mky);
          p_widgetMarkers.append(mk);
        }

        p_height += c_markerThickness * 2;
      }
    }

    line.setPosition(QPointF(m_tableMode ? 0.0 : m_margin, p_height));
    p_height += line.height();
  }
  forcedBreaks.restore();

  concealment.restoreAttributes();
  p_tl->endLayout();
  info->m_concealMarkers = concealment.paintData(p_tl);
  m_concealGeometryChanged |= !info->m_concealMarkers.isEmpty();

  return p_height;
}

void TextDocumentLayout::layoutInlineImage(const PreviewImageData *p_data, qreal p_heightInBlock,
                                           qreal p_imageSpaceHeight, qreal p_xStart, qreal p_xEnd,
                                           QVector<Marker> &p_markers,
                                           QVector<ImagePaintData> &p_images) {
  Marker mk;
  qreal mky = p_imageSpaceHeight + p_heightInBlock + c_imagePadding * 2 + c_markerThickness;
  mk.m_start = QPointF(p_xStart, mky);
  mk.m_end = QPointF(p_xEnd, mky);
  p_markers.append(mk);

  if (p_data) {
    QSize size = p_data->m_imageSize;
    scaleSize(size, p_xEnd - p_xStart, p_imageSpaceHeight);

    ImagePaintData ipd;
    ipd.m_name = p_data->m_imageName;
    ipd.m_rect = QRectF(
        QPointF(p_xStart, p_heightInBlock + c_imagePadding + p_imageSpaceHeight - size.height()),
        size);
    if (p_data->m_backgroundColor != 0) {
      ipd.m_backgroundColor = QColor(p_data->m_backgroundColor);
    }

    p_images.append(ipd);
  }
}

void TextDocumentLayout::finishBlockLayout(const QTextBlock &p_block,
                                           const QVector<Marker> &p_markers,
                                           const QVector<ImagePaintData> &p_images,
                                           const QVector<WidgetPaintData> &p_widgets,
                                           const QVector<Marker> &p_widgetMarkers,
                                           bool p_collapsedHeader, const QRectF &p_dotRect,
                                           qreal p_availableWidth) {
  Q_ASSERT(p_block.isValid());
  ImagePaintData ipd;
  QVector<WidgetPaintData> blockWidgets;
  auto info = BlockLayoutData::get(p_block);
  Q_ASSERT(info->isNull());
  auto concealMarkers = std::move(info->m_concealMarkers);
  info->reset();
  info->m_concealMarkers = std::move(concealMarkers);
  info->m_collapsedFoldedHeader = p_collapsedHeader;
  info->m_collapsedHeaderDotRect = p_collapsedHeader ? p_dotRect : QRectF();
  info->m_rect = blockRectFromTextLayout(p_block, &ipd, &blockWidgets, p_collapsedHeader, p_dotRect,
                                         p_availableWidth);
  Q_ASSERT(!info->m_rect.isNull());

  bool hasPreview = false;
  if (ipd.isValid()) {
    Q_ASSERT(p_markers.isEmpty());
    Q_ASSERT(p_images.isEmpty());
    info->m_images.append(ipd);
    hasPreview = true;
  } else if (!p_markers.isEmpty()) {
    info->m_markers = p_markers;
    info->m_images = p_images;
    hasPreview = true;
  }

  // Inline widget markers are independent of the painted image branches above,
  // so they are merged after the assertions on p_markers have been evaluated.
  info->m_markers += p_widgetMarkers;

  // Inline bands are reserved during line layout; block bands are appended
  // after the text.
  info->m_widgets = p_widgets;
  info->m_widgets += blockWidgets;

  // Add vertical marker for painted previews as well as interactive preview
  // widgets. info->m_rect.height() already covers the reserved widget bands.
  if (hasPreview || !info->m_widgets.isEmpty()) {
    // Fill the marker.
    // Stored in block coordinates, just like the line positions and the image
    // rects, so that draw() needs no horizontal offset.
    const qreal markerX = m_margin - 1;
    Marker mk;
    mk.m_start = QPointF(markerX, 0);
    mk.m_end = QPointF(markerX, info->m_rect.height());

    info->m_markers.append(mk);
  }
}

void TextDocumentLayout::updateDocumentSize() {
  PassGuard pass(this);

  QTextDocument *doc = document();

  qreal oldHeight = m_height;
  qreal oldWidth = m_width;

  // One forward walk which repairs and measures at the same time.
  //
  // A block can lose its offset when a relayout walk missed it - most visibly
  // when a nested document edit merged into the pending change triple, so
  // documentChanged() was handed a range which no longer described the edit.
  // Repairing in the same forward order the widths are sampled in is safe:
  // every predecessor already has an offset by the time a block is reached, so
  // updateOffsetBefore() never lays an earlier block out again and no width
  // sampled before it can go stale.
  //
  // The repair short-circuits on hasOffset(), so the normal case does no
  // layout work at all. It also converges in one pass: updateOffsetBefore()
  // lays out every null predecessor and leaves the block with an offset, and
  // where updateOffsetAfter() stops early at another null block, this same walk
  // reaches and repairs that block itself.
  int repaired = 0;
  int firstRepaired = -1;

  m_width = 0;
  QTextBlock blk = doc->firstBlock();
  while (blk.isValid()) {
    auto ninfo = BlockLayoutData::get(blk);
    if (!ninfo->hasOffset()) {
      if (firstRepaired < 0) {
        firstRepaired = blk.blockNumber();
      }
      ++repaired;

      if (ninfo->isNull()) {
        // Guarded by isNull(), so finishBlockLayout()'s own assertion holds.
        layoutBlock(blk);
      }

      // Both directions: updateOffsetBefore() alone would leave every later
      // block describing the pre-repair geometry.
      updateOffset(blk);
    }

    Q_ASSERT(ninfo->hasOffset());
    if (m_width < ninfo->m_rect.width()) {
      m_width = ninfo->m_rect.width();
      m_maximumWidthBlockNumber = blk.blockNumber();
    }

    blk = blk.next();
  }

  if (repaired > 0) {
    // One line per pass, not one per block: the degraded case is exactly the
    // one where many blocks are broken at once.
    qCWarning(layoutRepairLog) << "repaired" << repaired
                               << "block(s) which lost their layout offset, from block"
                               << firstRepaired;
  }

  // Sampled after the repair, from the block the walk left with a valid offset.
  m_height = BlockLayoutData::get(doc->lastBlock())->bottom();

  if (!realEqual(oldHeight, m_height) || !realEqual(oldWidth, m_width)) {
    emit documentSizeChanged(documentSize());
  }

  updateWidgetPreviewGeometry();
}

QRectF TextDocumentLayout::blockRectFromTextLayout(const QTextBlock &p_block,
                                                   ImagePaintData *p_image,
                                                   QVector<WidgetPaintData> *p_widgets,
                                                   bool p_collapsedHeader, const QRectF &p_dotRect,
                                                   qreal p_availableWidth) {
  if (p_image) {
    *p_image = ImagePaintData();
  }

  QTextLayout *tl = p_block.layout();
  if (tl->lineCount() < 1) {
    return QRectF();
  }

  QRectF br;
  int maximumImageWidth = 0;
  if (p_collapsedHeader) {
    br = QRectF(0, 0, p_dotRect.right(), p_dotRect.bottom());
    maximumImageWidth =
        p_availableWidth >= qreal(INT_MAX) ? INT_MAX : qMax(0, int(p_availableWidth));
  } else {
    QRectF tlRect = tl->boundingRect();
    br = QRectF(QPointF(0, 0), tlRect.bottomRight());

    // Do not know why. Copied from QPlainTextDocumentLayout.
    if (tl->lineCount() == 1) {
      br.setWidth(qMax(br.width(), tl->lineAt(0).naturalTextWidth()));
    }
    maximumImageWidth = tlRect.width();
  }

  // Handle block non-inline image.
  if (m_previewEnabled) {
    const auto previewData = unclaimedPreviewData(p_block);
    if (previewData.size() == 1) {
      auto data = previewData.first();
      auto img = data ? data->getImageData() : nullptr;
      if (img && !img->m_inline) {
        int padding;
        QSize size;
        adjustImagePaddingAndSize(img, maximumImageWidth, padding, size);
        if (p_image) {
          p_image->m_name = img->m_imageName;
          p_image->m_rect =
              QRectF(padding + m_margin, br.height() + m_leadingSpaceOfLine + c_imagePadding,
                     size.width(), size.height());
          if (img->m_backgroundColor != 0) {
            p_image->m_backgroundColor = QColor(img->m_backgroundColor);
          }
        }

        int dw = padding + size.width() + m_margin - br.width();
        int dh = size.height() + m_leadingSpaceOfLine + c_imagePadding * 2;
        br.adjust(0, 0, dw > 0 ? dw : 0, dh);
      }
    }
  }

  // Reserve the band of every interactive preview widget anchored after this
  // block. Widths are clamped to the available content width.
  if (m_previewEnabled && p_widgets) {
    const auto specs = widgetSpecsForBlock(p_block, PreviewPlacement::BlockAfterSource);
    if (!specs.isEmpty()) {
      const qreal maxWidth = availableContentWidth();
      qreal y = br.height();
      qreal maxRight = 0;
      for (const auto *spec : specs) {
        qreal width = spec->m_width;
        if (maxWidth > 0) {
          width = qMin(width, maxWidth);
        }
        width = qMax<qreal>(0, width);
        const qreal height = qMax<qreal>(0, spec->m_height);

        y += c_widgetPreviewPadding;

        WidgetPaintData wpd;
        wpd.m_id = spec->m_id;
        wpd.m_rect = QRectF(m_margin, y, width, height);
        p_widgets->append(wpd);

        y += height;
        maxRight = qMax(maxRight, m_margin + width);
      }

      y += c_widgetPreviewPadding;
      br.setHeight(y);
      br.setWidth(qMax(br.width(), maxRight));
    }
  }

  // Add the right margin. The left margin is already included in the bounding
  // rect, since every line is positioned at x == m_margin.
  br.adjust(0, 0, m_margin + c_cursorGeometryWidth, 0);

  // Add bottom margin.
  if (!p_block.next().isValid()) {
    br.adjust(0, 0, 0, m_margin);
  }

  return br;
}

void TextDocumentLayout::updateDocumentSizeWithOneBlockChanged(const QTextBlock &p_block) {
  PassGuard pass(this);

  auto info = BlockLayoutData::get(p_block);
  qreal width = info->m_rect.width();
  if (width > m_width) {
    m_width = width;
    m_maximumWidthBlockNumber = p_block.blockNumber();
    emit documentSizeChanged(documentSize());
  } else if (width < m_width && p_block.blockNumber() == m_maximumWidthBlockNumber) {
    // Shrink the longest block.
    updateDocumentSize();
    return;
  }

  updateWidgetPreviewGeometry();
}

void TextDocumentLayout::adjustImagePaddingAndSize(const PreviewImageData *p_data,
                                                   int p_maximumWidth, int &p_padding,
                                                   QSize &p_size) const {
  const int minimumImageWidth = 400;

  p_padding = p_data->m_padding;
  p_size = p_data->m_imageSize;

  if (!m_constrainPreviewWidthEnabled) {
    return;
  }

  int availableWidth = p_maximumWidth - p_data->m_padding;
  if (availableWidth < p_data->m_imageSize.width()) {
    // Need to resize the width.
    if (availableWidth >= minimumImageWidth) {
      p_size.scale(availableWidth, p_size.height(), Qt::KeepAspectRatio);
    } else {
      // Omit the padding.
      p_padding = 0;
      p_size.scale(p_maximumWidth, p_size.height(), Qt::KeepAspectRatio);
    }
  }
}

void TextDocumentLayout::drawPreview(QPainter *p_painter, const QTextBlock &p_block,
                                     const QPointF &p_offset) {
  const QVector<ImagePaintData> &images = BlockLayoutData::get(p_block)->m_images;
  if (images.isEmpty()) {
    return;
  }

  for (auto const &img : images) {
    const QPixmap *image = m_resourceMgr->findImage(img.m_name);
    if (!image) {
      continue;
    }

    QRect targetRect =
        img.m_rect.adjusted(p_offset.x(), p_offset.y(), p_offset.x(), p_offset.y()).toRect();

    // Qt do not render the background of some SVGs.
    // We add a forced background mechanism to complement this.
    if (img.hasForcedBackground()) {
      p_painter->fillRect(targetRect, img.m_backgroundColor);
    }

    p_painter->drawPixmap(targetRect, *image);
  }
}

void TextDocumentLayout::drawPreviewMarker(QPainter *p_painter, const QTextBlock &p_block,
                                           const QPointF &p_offset) {
  const QVector<Marker> &markers = BlockLayoutData::get(p_block)->m_markers;
  if (markers.isEmpty()) {
    return;
  }

  QPen oldPen = p_painter->pen();
  QPen newPen(m_previewMarkerForeground, c_markerThickness, Qt::DashLine);
  p_painter->setPen(newPen);

  for (auto const &mk : markers) {
    p_painter->drawLine(mk.m_start + p_offset, mk.m_end + p_offset);
  }

  p_painter->setPen(oldPen);
}

void TextDocumentLayout::relayout() {
  PassGuard pass(this);

  QTextDocument *doc = document();

  // Update the margin.
  m_margin = doc->documentMargin();

  if (m_tableMode) {
    m_tableStructureValid = false;
    layoutTableFull();
    return;
  }

  QTextBlock block = doc->firstBlock();
  if (!m_concealGroups.isEmpty() || !m_pendingConcealBlocks.isEmpty()) {
    OrderedIntSet blocks;
    while (block.isValid()) {
      blocks.insert(block.blockNumber(), QMapDummyValue());
      block = block.next();
    }
    layoutConcealBlocks(blocks);
  } else {
    while (block.isValid()) {
      clearBlockLayout(block);
      layoutBlock(block);
      block = block.next();
    }
  }

  updateOffset(doc->firstBlock());

  updateDocumentSize();

  emit update(QRectF(0., 0., 1000000000., 1000000000.));
}

void TextDocumentLayout::relayout(const OrderedIntSet &p_blocks) {
  PassGuard pass(this);

  if (m_tableMode) {
    if (!m_tableStructureValid || !realEqual(m_tableLayoutWidth, document()->pageSize().width())) {
      layoutTableFull();
    } else {
      layoutTableIncremental(p_blocks);
    }
    return;
  }

  auto affected = p_blocks;
  if (m_foldingProvider) {
    // when it is hidden. Invalidate the visible band in the same layout pass.
    for (auto block = p_blocks.keyBegin(); block != p_blocks.keyEnd(); ++block) {
      MarkdownFoldingProvider::PreviewRange range;
      if (m_foldingProvider->previewRangeEndingAt(*block, range) &&
          m_foldingProvider->isPreviewFolded(range)) {
        affected.insert(range.m_firstBlock, QMapDummyValue());
      }
    }
  }
  const bool grouped = !m_concealGroups.isEmpty() || !m_pendingConcealBlocks.isEmpty();
  if (grouped) {
    layoutConcealBlocks(affected);
  }
  if (affected.isEmpty()) {
    return;
  }

  QTextDocument *doc = document();

  // Need to relayout and update blocks in ascending order.
  QVector<QTextBlock> blocks;
  blocks.reserve(affected.size());
  for (auto bn = affected.keyBegin(); bn != affected.keyEnd(); ++bn) {
    QTextBlock block = doc->findBlockByNumber(*bn);
    if (block.isValid()) {
      blocks.append(block);
      if (!grouped) {
        clearBlockLayout(block);
        layoutBlock(block);
      }
    }
  }

  if (blocks.isEmpty()) {
    return;
  }

  // Need to update offset for each of these discontinuous blocks, because
  // the offset of the non-touched blocks may be the same but there are still
  // touched blocks after them.
  for (auto &blk : blocks) {
    updateOffset(blk);
  }

  updateDocumentSize();

  qreal offset = BlockLayoutData::get(blocks.first())->m_offset;
  emit update(QRectF(0., offset, 1000000000., 1000000000.));
}

qreal TextDocumentLayout::fetchInlineImagesForOneLine(const QVector<PreviewData *> &p_data,
                                                      const QTextLine *p_line, qreal p_margin,
                                                      int &p_index,
                                                      QVector<const PreviewImageData *> &p_images,
                                                      QVector<QPair<qreal, qreal>> &p_imageRange) {
  qreal maxHeight = 0;
  int start = p_line->textStart();
  int end = p_line->textLength() + start;

  for (int i = 0; i < p_data.size(); ++i) {
    auto data = p_data[i];
    auto img = data ? data->getImageData() : nullptr;
    if (!img || !img->m_inline) {
      continue;
    }

    if (img->m_startPos >= start && img->m_startPos < end) {
      // Start of a new image.
      qreal startX = p_line->cursorToX(img->m_startPos) + p_margin;
      qreal endX;
      if (img->m_endPos <= end) {
        // End an image.
        endX = p_line->cursorToX(img->m_endPos) + p_margin;
        p_images.append(img);
        p_imageRange.append(QPair<qreal, qreal>(startX, endX));
        // Image i has been drawn.
        p_index = i + 1;
      } else {
        // This image cross the line.
        endX = p_line->x() + p_line->width() + p_margin;
        if (end - img->m_startPos >= ((img->m_endPos - img->m_startPos) >> 1)) {
          // Put image at this side.
          p_images.append(img);
          p_imageRange.append(QPair<qreal, qreal>(startX, endX));
          // Image i has been drawn.
          p_index = i + 1;
        } else {
          // Just put a marker here.
          p_images.append(NULL);
          p_imageRange.append(QPair<qreal, qreal>(startX, endX));
        }

        break;
      }
    } else if (img->m_endPos > start && img->m_startPos < start) {
      qreal startX = p_line->x() + p_margin;
      qreal endX = img->m_endPos > end ? p_line->x() + p_line->width() + p_margin
                                       : p_line->cursorToX(img->m_endPos) + p_margin;
      if (p_index <= i) {
        // Image i has not been drawn. Draw it here.
        p_images.append(img);
        p_imageRange.append(QPair<qreal, qreal>(startX, endX));
        // Image i has been drawn.
        p_index = i + 1;
      } else {
        // Image i has been drawn. Just put a marker here.
        p_images.append(NULL);
        p_imageRange.append(QPair<qreal, qreal>(startX, endX));
      }

      if (img->m_endPos >= end) {
        break;
      }
    } else if (img->m_endPos <= start) {
      continue;
    } else {
      break;
    }
  }
  // Normalize visual X bounds so RTL or mixed-direction runs always have first <= second.
  for (auto &range : p_imageRange) {
    if (range.first > range.second) {
      std::swap(range.first, range.second);
    }
  }

  // In table mode, partition available horizontal space in visual X order so
  // single previews use the cell width while adjacent previews (LTR, RTL, or
  // mixed BiDi) never overlap or receive negative widths.
  if (m_tableMode && !p_imageRange.isEmpty()) {
    const qreal lineRight = p_line->x() + p_line->width() + p_margin;
    QVector<int> order(p_imageRange.size());
    for (int i = 0; i < order.size(); ++i) {
      order[i] = i;
    }
    std::stable_sort(order.begin(), order.end(), [&p_imageRange](int p_a, int p_b) {
      return p_imageRange.at(p_a).first < p_imageRange.at(p_b).first;
    });
    for (int k = 0; k < order.size(); ++k) {
      const int idx = order.at(k);
      const qreal nextBound =
          (k + 1 < order.size()) ? p_imageRange.at(order.at(k + 1)).first : lineRight;
      if (k + 1 < order.size()) {
        p_imageRange[idx].second = qMax(p_imageRange[idx].first, qMin(lineRight, nextBound));
      } else {
        p_imageRange[idx].second = qMax(p_imageRange[idx].second, lineRight);
      }
    }
  }

  for (int i = 0; i < p_images.size(); ++i) {
    const auto *img = p_images[i];
    if (!img) {
      continue;
    }
    QSize size = img->m_imageSize;
    const qreal availW = qMax<qreal>(1.0, p_imageRange[i].second - p_imageRange[i].first);
    scaleSize(size, availW, c_maxInlineImageHeight);
    if (size.height() > maxHeight) {
      maxHeight = size.height();
    }
  }

  return maxHeight;
}

int TextDocumentLayout::getTextWidthWithinTextLine(const QTextLayout *p_layout, int p_pos,
                                                   int p_length) {
  QTextLine line = p_layout->lineForTextPosition(p_pos);
  Q_ASSERT(line.isValid());
  Q_ASSERT(p_pos + p_length <= line.textStart() + line.textLength());
  Q_ASSERT(p_pos + p_length >= 0);
  return qAbs(line.cursorToX(p_pos + p_length) - line.cursorToX(p_pos));
}

void TextDocumentLayout::updateBlockByNumber(int p_blockNumber) {
  if (p_blockNumber == -1) {
    return;
  }

  QTextBlock block = document()->findBlockByNumber(p_blockNumber);
  if (block.isValid()) {
    emit updateBlock(block);
  }
}

void TextDocumentLayout::scaleSize(QSize &p_size, int p_width, int p_height) {
  if (p_size.width() > p_width || p_size.height() > p_height) {
    p_size.scale(p_width, p_height, Qt::KeepAspectRatio);
  }
}

void TextDocumentLayout::setCursorWidth(int p_width) {
  if (m_cursorWidth == p_width) {
    return;
  }

  m_cursorWidth = p_width;
  emit update();
}

int TextDocumentLayout::cursorWidth() const { return m_cursorWidth; }

void TextDocumentLayout::layoutBlockAndUpdateOffset(const QTextBlock &p_block) {
  layoutBlock(p_block);
  updateOffset(p_block);
}

void TextDocumentLayout::updateOffset(const QTextBlock &p_block) {
  updateOffsetBefore(p_block);
  updateOffsetAfter(p_block);
}

void TextDocumentLayout::setPreviewMarkerForeground(const QColor &p_color) {
  m_previewMarkerForeground = p_color;
}

void TextDocumentLayout::setCollapseFoldedPreviewHeadersEnabled(bool p_enabled) {
  if (m_collapseFoldedPreviewHeaders == p_enabled) {
    return;
  }
  m_collapseFoldedPreviewHeaders = p_enabled;
  ++m_persistentConcealGeneration;
  relayout();
}

bool TextDocumentLayout::isCollapseFoldedPreviewHeadersEnabled() const {
  return m_collapseFoldedPreviewHeaders;
}

void TextDocumentLayout::setFoldedPreviewHeaderForeground(const QColor &p_color) {
  if (m_foldedPreviewHeaderForeground == p_color) {
    return;
  }
  m_foldedPreviewHeaderForeground = p_color;
  emit update();
}

bool TextDocumentLayout::isCollapsedFoldedPreviewHeader(const QTextBlock &p_block) const {
  if (!m_collapseFoldedPreviewHeaders || !m_previewEnabled || !m_foldingProvider ||
      !p_block.isValid() || !p_block.isVisible() || p_block.length() <= 1) {
    return false;
  }
  if (p_block.layout() && !p_block.layout()->preeditAreaText().isEmpty()) {
    return false;
  }
  MarkdownFoldingProvider::PreviewRange owner;
  if (!m_foldingProvider->previewRangeStartingAt(p_block.blockNumber(), owner) ||
      !m_foldingProvider->isPreviewFolded(owner)) {
    return false;
  }
  if (!widgetSpecsForBlock(p_block, PreviewPlacement::BlockAfterSource).isEmpty()) {
    return true;
  }
  const auto previewData = unclaimedPreviewData(p_block);
  for (const auto *item : previewData) {
    const auto *img = item ? item->getImageData() : nullptr;
    if (img && !img->m_inline) {
      return true;
    }
  }
  return false;
}
void TextDocumentLayout::setConstrainPreviewWidthEnabled(bool p_enabled) {
  if (m_constrainPreviewWidthEnabled == p_enabled) {
    return;
  }

  m_constrainPreviewWidthEnabled = p_enabled;
  relayout();
}

void TextDocumentLayout::setPreviewEnabled(bool p_enabled) {
  if (m_previewEnabled == p_enabled) {
    return;
  }

  m_previewEnabled = p_enabled;
  relayout();
}

qreal TextDocumentLayout::getLeadingSpaceOfLine() const { return m_leadingSpaceOfLine; }

void TextDocumentLayout::setLeadingSpaceOfLine(qreal p_leading) {
  if (p_leading >= 0) {
    m_leadingSpaceOfLine = p_leading;
  }
}

void TextDocumentLayout::ensureWidgetPreviewMap() const {
  const int revision = document()->revision();
  const auto foldRevision = m_foldingProvider ? m_foldingProvider->foldingRevision() : 0;
  if (!m_widgetPreviewMapDirty && revision == m_widgetPreviewMapRevision &&
      foldRevision == m_widgetPreviewFoldRevision) {
    return;
  }

  m_widgetPreviewMapDirty = false;
  m_widgetPreviewMapRevision = revision;
  m_widgetPreviewFoldRevision = foldRevision;
  m_widgetPreviewsByBlock.clear();
  if (m_widgetPreviews.isEmpty()) {
    return;
  }

  for (int i = 0; i < m_widgetPreviews.size(); ++i) {
    const QTextBlock block = blockForSpec(m_widgetPreviews[i]);
    if (!block.isValid()) {
      continue;
    }

    m_widgetPreviewsByBlock[block.blockNumber()].append(i);
  }

  // Stack by source start, then type, then identity.
  const auto &specs = m_widgetPreviews;
  for (auto it = m_widgetPreviewsByBlock.begin(); it != m_widgetPreviewsByBlock.end(); ++it) {
    std::sort(it.value().begin(), it.value().end(), [&specs](int p_a, int p_b) {
      const auto &a = specs[p_a];
      const auto &b = specs[p_b];
      if (a.m_startPos != b.m_startPos) {
        return a.m_startPos < b.m_startPos;
      }
      if (a.m_typeOrder != b.m_typeOrder) {
        return a.m_typeOrder < b.m_typeOrder;
      }
      return a.m_id < b.m_id;
    });
  }
}

QVector<const TextDocumentLayout::WidgetPreviewSpec *>
TextDocumentLayout::widgetSpecsForBlock(const QTextBlock &p_block,
                                        PreviewPlacement p_placement) const {
  QVector<const WidgetPreviewSpec *> result;
  if (m_widgetPreviews.isEmpty()) {
    return result;
  }

  ensureWidgetPreviewMap();

  auto it = m_widgetPreviewsByBlock.constFind(p_block.blockNumber());
  if (it == m_widgetPreviewsByBlock.constEnd()) {
    return result;
  }

  for (int idx : it.value()) {
    const auto &spec = m_widgetPreviews[idx];
    if (spec.m_placement == p_placement) {
      result.append(&spec);
    }
  }

  return result;
}

bool TextDocumentLayout::isPreviewClaimed(int p_start, int p_end, PreviewElementType p_type) const {
  for (const auto &claim : m_claimedPreviews) {
    if (claim.m_startPos >= p_end) {
      // Claims are sorted by start position.
      break;
    }

    if (claim.m_type == p_type && claim.m_endPos > p_start) {
      return true;
    }
  }

  return false;
}

// The painted preview sources map one to one onto the interactive element
// types; a Table claim has no painted counterpart and therefore suppresses
// nothing. The table itself lives in the header, so the folding provider's
// reverse lookup cannot drift away from this one.

QVector<PreviewData *> TextDocumentLayout::unclaimedPreviewData(const QTextBlock &p_block) const {
  const auto &data = BlockPreviewData::get(p_block)->getPreviewData();
  const auto claimed = [this](const PreviewData *p_data, const QTextBlock &p_sourceBlock) {
    const auto image = p_data ? p_data->getImageData() : nullptr;
    PreviewElementType type = PreviewElementType::Image;
    return image && !m_claimedPreviews.isEmpty() &&
           previewSourceToElementType(p_data->source(), &type) &&
           isPreviewClaimed(p_sourceBlock.position() + image->m_startPos,
                            p_sourceBlock.position() + image->m_endPos, type);
  };
  QVector<PreviewData *> result;
  if (m_claimedPreviews.isEmpty()) {
    result = data;
  } else {
    result.reserve(data.size());
    for (auto item : data) {
      if (!claimed(item, p_block)) {
        result.append(item);
      }
    }
  }

  MarkdownFoldingProvider::PreviewRange owner;
  MarkdownFoldingProvider::PreviewRange terminal;
  PreviewData::Source source = PreviewData::ImageLink;
  if (!m_foldingProvider ||
      !m_foldingProvider->previewRangeStartingAt(p_block.blockNumber(), owner) ||
      !m_foldingProvider->isPreviewFolded(owner) ||
      !previewElementTypeToSource(owner.m_type, &source) ||
      !m_foldingProvider->previewRangeEndingAt(owner.m_lastBlock, terminal) ||
      terminal.m_id != owner.m_id) {
    return result;
  }
  const auto sourceBlock = document()->findBlockByNumber(owner.m_lastBlock);
  const auto blockData = static_cast<TextBlockData *>(sourceBlock.userData());
  if (blockData && blockData->getBlockPreviewData()) {
    for (auto item : blockData->getBlockPreviewData()->getPreviewData()) {
      const auto image = item ? item->getImageData() : nullptr;
      if (image && !image->m_inline && item->source() == source && !claimed(item, sourceBlock)) {
        result.append(item);
      }
    }
  }
  return result;
}

const PreviewImageData *TextDocumentLayout::previewImageAt(const QTextBlock &p_block,
                                                           int p_cursorPos,
                                                           const QPointF &p_docPos) const {
  if (!m_previewEnabled || !p_block.isValid() || !p_block.isVisible()) {
    return nullptr;
  }
  const auto previews = unclaimedPreviewData(p_block);
  if (previews.isEmpty()) {
    return nullptr;
  }

  const bool hasPointer = p_docPos.x() >= 0 && p_docPos.y() >= 0;
  if (hasPointer) {
    const auto *blockData = static_cast<TextBlockData *>(p_block.userData());
    const auto layoutData = blockData ? blockData->getBlockLayoutData() : nullptr;
    if (!layoutData || !layoutData->hasOffset()) {
      return nullptr;
    }
    const QRectF blockRect = layoutData->m_rect.translated(layoutData->origin());
    if (!blockRect.contains(p_docPos)) {
      return nullptr;
    }
    const QPointF localPos = p_docPos - layoutData->origin();
    for (const auto &img : layoutData->m_images) {
      if (!img.m_rect.contains(localPos)) {
        continue;
      }
      for (const auto *info : previews) {
        const auto *imageData = info ? info->getImageData() : nullptr;
        if (imageData && imageData->m_imageName == img.m_name) {
          return imageData;
        }
      }
    }
  }

  const int pib = p_cursorPos - p_block.position();
  for (const auto *info : previews) {
    const auto *imageData = info ? info->getImageData() : nullptr;
    if (!imageData) {
      continue;
    }
    if (!imageData->m_inline) {
      return imageData;
    }
    if (imageData->contains(pib) || (imageData->contains(pib - 1) && pib == p_block.length() - 1)) {
      return imageData;
    }
  }
  return nullptr;
}

void TextDocumentLayout::resetWidgetPreviews() {
  // The document itself is being replaced. Do not resolve old positions in
  // the new block map or trigger a nested relayout during Qt's clear().
  m_widgetPreviews.clear();
  m_widgetPreviewsByBlock.clear();
  m_widgetPreviewGeometry.clear();
  m_foldedHeaderWidgetPreviews.clear();
  m_widgetPreviewMapDirty = true;
}

void TextDocumentLayout::rebaseWidgetPreviews(int p_position, int p_removed, int p_added) {
  const int after = p_position + p_removed;
  const int delta = p_added - p_removed;
  for (auto &spec : m_widgetPreviews) {
    if (spec.m_endPos <= p_position) {
      continue;
    }
    // A newline at the start moves the preview with the old source. A newline
    // after its last character belongs to the following block, not the preview.
    if (spec.m_startPos >= after) {
      spec.m_startPos += delta;
    } else if (spec.m_startPos >= p_position) {
      spec.m_startPos = p_position;
    }
    spec.m_endPos = qMax(spec.m_endPos, after) + delta;
    m_widgetPreviewMapDirty = true;
  }
}

void TextDocumentLayout::setWidgetPreviews(const QVector<WidgetPreviewSpec> &p_specs) {
  PassGuard pass(this);

  if (m_widgetPreviews == p_specs) {
    return;
  }

  // Only the specs which actually changed can move any geometry, so relayout
  // their blocks instead of every block holding a reservation.
  OrderedIntSet affectedBlocks;
  collectSpecDeltaBlocks(m_widgetPreviews, p_specs, affectedBlocks);

  m_widgetPreviews = p_specs;
  m_widgetPreviewMapDirty = true;

  if (affectedBlocks.isEmpty()) {
    ensureWidgetPreviewMap();
    updateWidgetPreviewGeometry();
    return;
  }

  relayout(affectedBlocks);
}

// Both vectors are sorted by identity, so one merge walk yields the specs
// present in only one of them or differing between them.
void TextDocumentLayout::collectSpecDeltaBlocks(const QVector<WidgetPreviewSpec> &p_old,
                                                const QVector<WidgetPreviewSpec> &p_new,
                                                OrderedIntSet &p_blocks) {
  int oldIdx = 0;
  int newIdx = 0;
  while (oldIdx < p_old.size() || newIdx < p_new.size()) {
    if (newIdx >= p_new.size()) {
      const auto &retired = p_old[oldIdx++];
      collectBlocksForSpec(retired, p_blocks);
      m_foldedHeaderWidgetPreviews.remove(retired.m_id);
    } else if (oldIdx >= p_old.size()) {
      collectBlocksForSpec(p_new[newIdx++], p_blocks);
    } else if (p_old[oldIdx].m_id < p_new[newIdx].m_id) {
      const auto &retired = p_old[oldIdx++];
      collectBlocksForSpec(retired, p_blocks);
      m_foldedHeaderWidgetPreviews.remove(retired.m_id);
    } else if (p_new[newIdx].m_id < p_old[oldIdx].m_id) {
      collectBlocksForSpec(p_new[newIdx++], p_blocks);
    } else {
      if (p_old[oldIdx] != p_new[newIdx]) {
        collectBlocksForSpec(p_old[oldIdx], p_blocks);
        collectBlocksForSpec(p_new[newIdx], p_blocks);
      }
      ++oldIdx;
      ++newIdx;
    }
  }
}

void TextDocumentLayout::setFoldingProvider(MarkdownFoldingProvider *p_provider) {
  m_foldingProvider = p_provider;
  m_widgetPreviewMapDirty = true;
}

QTextBlock TextDocumentLayout::previewAnchorBlock(int p_startPos, int p_endPos) const {
  const auto doc = document();
  if (!doc || p_startPos < 0 || p_endPos <= p_startPos || p_endPos > doc->characterCount() - 1) {
    return QTextBlock();
  }
  const auto first = doc->findBlock(p_startPos);
  const auto last = doc->findBlock(p_endPos - 1);
  MarkdownFoldingProvider::PreviewRange owner;
  if (m_foldingProvider && m_foldingProvider->previewRangeStartingAt(first.blockNumber(), owner) &&
      owner.m_lastBlock == last.blockNumber() && m_foldingProvider->isPreviewFolded(owner)) {
    return first;
  }
  return last;
}

QTextBlock TextDocumentLayout::blockForSpec(const WidgetPreviewSpec &p_spec) const {
  if (p_spec.m_placement == PreviewPlacement::BlockAfterSource) {
    const auto doc = document();
    if (!doc || p_spec.m_startPos < 0 || p_spec.m_endPos <= p_spec.m_startPos ||
        p_spec.m_endPos > doc->characterCount() - 1) {
      return QTextBlock();
    }
    if (m_foldingProvider && !m_foldingProvider->isFoldingCurrent()) {
      // During QTextDocumentPrivate::finishEdit(), documentChanged() runs while
      // TextFolding::m_contentsChangePending is still true. Preserve only
      // previously confirmed preview-owned folded anchors so a wrapper fold
      // sharing the same start block is never promoted.
      const auto first = doc->findBlock(p_spec.m_startPos);
      const auto last = doc->findBlock(p_spec.m_endPos - 1);
      if (m_foldedHeaderWidgetPreviews.contains(p_spec.m_id) && first.isValid() && last.isValid() &&
          first != last && first.isVisible() && !last.isVisible()) {
        return first;
      }
      return last;
    }
    const auto block = previewAnchorBlock(p_spec.m_startPos, p_spec.m_endPos);
    const auto first = doc->findBlock(p_spec.m_startPos);
    const auto last = doc->findBlock(p_spec.m_endPos - 1);
    if (block.isValid() && first.isValid() && last.isValid() && first != last && block == first) {
      m_foldedHeaderWidgetPreviews.insert(p_spec.m_id);
    } else {
      m_foldedHeaderWidgetPreviews.remove(p_spec.m_id);
    }
    return block;
  }
  const auto doc = document();
  return doc && p_spec.m_startPos >= 0 && p_spec.m_startPos < doc->characterCount()
             ? doc->findBlock(p_spec.m_startPos)
             : QTextBlock();
}

void TextDocumentLayout::collectBlocksForSpec(const WidgetPreviewSpec &p_spec,
                                              OrderedIntSet &p_blocks) {
  const QTextBlock block = blockForSpec(p_spec);
  if (block.isValid()) {
    p_blocks.insert(block.blockNumber(), QMapDummyValue());
  }
}

const QVector<TextDocumentLayout::WidgetPreviewSpec> &TextDocumentLayout::widgetPreviews() const {
  return m_widgetPreviews;
}

void TextDocumentLayout::setPreviewClaims(const QVector<PreviewClaim> &p_claims) {
  PassGuard pass(this);

  if (m_claimedPreviews == p_claims) {
    return;
  }

  // Only the blocks covered by the claim delta can change their painted
  // preview, so removing a claim restores the static fallback immediately
  // without relayouting every claimed block in the document.
  OrderedIntSet affectedBlocks;
  collectClaimDeltaBlocks(m_claimedPreviews, p_claims, affectedBlocks);

  m_claimedPreviews = p_claims;

  if (affectedBlocks.isEmpty()) {
    return;
  }

  relayout(affectedBlocks);
}

// Both vectors are sorted, so one merge walk yields the symmetric difference.
void TextDocumentLayout::collectClaimDeltaBlocks(const QVector<PreviewClaim> &p_old,
                                                 const QVector<PreviewClaim> &p_new,
                                                 OrderedIntSet &p_blocks) {
  int oldIdx = 0;
  int newIdx = 0;
  while (oldIdx < p_old.size() || newIdx < p_new.size()) {
    if (newIdx >= p_new.size()) {
      collectBlocksForClaim(p_old[oldIdx++], p_blocks);
    } else if (oldIdx >= p_old.size()) {
      collectBlocksForClaim(p_new[newIdx++], p_blocks);
    } else if (p_old[oldIdx] < p_new[newIdx]) {
      collectBlocksForClaim(p_old[oldIdx++], p_blocks);
    } else if (p_new[newIdx] < p_old[oldIdx]) {
      collectBlocksForClaim(p_new[newIdx++], p_blocks);
    } else {
      ++oldIdx;
      ++newIdx;
    }
  }
}

void TextDocumentLayout::collectBlocksForClaim(const PreviewClaim &p_claim,
                                               OrderedIntSet &p_blocks) {
  QTextDocument *doc = document();
  const int maxPos = doc->characterCount() - 1;
  const int start = qBound(0, p_claim.m_startPos, maxPos);
  const int end = qBound(start, p_claim.m_endPos, maxPos);
  QTextBlock block = doc->findBlock(start);
  while (block.isValid()) {
    p_blocks.insert(block.blockNumber(), QMapDummyValue());
    if (block.position() + block.length() > end) {
      break;
    }
    block = block.next();
  }
}

QRectF TextDocumentLayout::widgetPreviewRect(quint64 p_id) const {
  return m_widgetPreviewGeometry.value(p_id);
}

qreal TextDocumentLayout::availableContentWidth() const {
  const qreal pageWidth = document()->pageSize().width();
  if (pageWidth <= 0) {
    return 0;
  }

  return qMax<qreal>(0, pageWidth - (2 * m_margin + m_cursorMargin + c_cursorGeometryWidth));
}

QRectF TextDocumentLayout::sourceTextRect(int p_startPos, int p_endPos) const {
  QTextDocument *doc = document();
  if (p_startPos < 0 || p_endPos <= p_startPos) {
    return QRectF();
  }

  const int maxPos = doc->characterCount() - 1;
  if (p_startPos > maxPos) {
    return QRectF();
  }

  QRectF result;
  QTextBlock block = doc->findBlock(p_startPos);
  while (block.isValid() && block.position() < p_endPos) {
    if (!block.isVisible()) {
      block = block.next();
      continue;
    }

    auto info = BlockLayoutData::get(block);
    if (!info->hasOffset()) {
      block = block.next();
      continue;
    }

    QTextLayout *layout = block.layout();
    const int blockPos = block.position();
    const int localStart = qMax(0, p_startPos - blockPos);
    const int localEnd = qMin(block.length() - 1, p_endPos - blockPos);
    for (int i = 0; i < layout->lineCount(); ++i) {
      QTextLine line = layout->lineAt(i);
      const int lineStart = line.textStart();
      const int lineEnd = lineStart + line.textLength();
      if (lineEnd <= localStart || lineStart >= localEnd) {
        continue;
      }

      const qreal x1 = line.cursorToX(qMax(lineStart, localStart));
      const qreal x2 = line.cursorToX(qMin(lineEnd, localEnd));
      QRectF lineRect(qMin(x1, x2) + info->m_xOffset, line.y() + info->m_offset, qAbs(x2 - x1),
                      line.height());
      result = result.isNull() ? lineRect : result.united(lineRect);
    }

    block = block.next();
  }

  return result;
}

bool TextDocumentLayout::lineClaimsRange(const QTextLine &p_line, int p_start, int p_end,
                                         bool p_positioned, qreal *p_startX, qreal *p_endX) const {
  const int lineStart = p_line.textStart();
  const int lineEnd = lineStart + p_line.textLength();
  if (p_end <= lineStart || p_start >= lineEnd) {
    return false;
  }

  const bool startsHere = p_start >= lineStart;
  const bool endsHere = p_end <= lineEnd;
  if (startsHere && !endsHere && lineEnd - p_start < ((p_end - p_start) >> 1)) {
    // The range crosses the line boundary and this side owns less than half of
    // it, so the following line claims it instead.
    return false;
  }

  // While the block is still being laid out QTextLine::x() is 0, so the
  // document margin has to be added by hand; on a finished layout
  // cursorToX() already carries it.
  const qreal margin = p_positioned ? 0 : m_margin;
  const qreal startX = (startsHere ? p_line.cursorToX(p_start) : p_line.x()) + margin;
  const qreal endX = (endsHere ? p_line.cursorToX(p_end) : p_line.x() + p_line.width()) + margin;

  if (p_startX) {
    *p_startX = startX;
  }
  if (p_endX) {
    *p_endX = qMax(startX, endX);
  }

  return true;
}

qreal TextDocumentLayout::inlinePlacementWidth(int p_startPos, int p_endPos,
                                               qreal *p_startX) const {
  if (p_startX) {
    *p_startX = m_margin;
  }
  QTextDocument *doc = document();
  if (p_startPos < 0 || p_endPos <= p_startPos || p_startPos > doc->characterCount() - 1) {
    return 0;
  }

  QTextBlock block = doc->findBlock(p_startPos);
  if (!block.isValid() || !block.isVisible()) {
    return 0;
  }

  QTextLayout *layout = block.layout();
  const int blockPos = block.position();
  const int start = p_startPos - blockPos;
  const int end = p_endPos - blockPos;

  for (int i = 0; i < layout->lineCount(); ++i) {
    qreal startX = 0;
    qreal endX = 0;
    if (lineClaimsRange(layout->lineAt(i), start, end, true, &startX, &endX)) {
      if (p_startX) {
        *p_startX = startX;
      }
      return qMax<qreal>(0, endX - startX);
    }
  }

  return 0;
}

void TextDocumentLayout::updateWidgetPreviewGeometry() {
  // The emitter itself is guarded, not just its callers: setWidgetPreviews()'s
  // empty-delta path calls it directly, outside every other pass scope. This
  // is what makes "every widgetPreviewGeometryChanged() observes isBusy()"
  // true regardless of who called.
  PassGuard pass(this);

  QHash<quint64, QRectF> geometry;
  if (!m_widgetPreviews.isEmpty()) {
    ensureWidgetPreviewMap();

    QTextDocument *doc = document();
    for (auto it = m_widgetPreviewsByBlock.constBegin(); it != m_widgetPreviewsByBlock.constEnd();
         ++it) {
      QTextBlock block = doc->findBlockByNumber(it.key());
      if (!block.isValid() || !block.isVisible()) {
        qCDebug(layoutGeometryLog)
            << "  block" << it.key() << "holds a reservation but is"
            << (block.isValid() ? "folded" : "gone") << "- its widgets are unpublished";
        continue;
      }

      auto info = BlockLayoutData::get(block);
      if (!info->hasOffset() || info->m_widgets.isEmpty()) {
        qCDebug(layoutGeometryLog) << "  block" << it.key() << "holds a reservation but has"
                                   << (info->hasOffset() ? "no reserved band" : "no offset")
                                   << "- its widgets are unpublished";
        continue;
      }

      for (const auto &widget : info->m_widgets) {
        // The rects are already in block coordinates (the left margin is baked
        // into them, like the line positions), so only the vertical block
        // offset is applied here.
        const QRectF docRect = widget.m_rect.translated(0, info->m_offset);
        geometry.insert(widget.m_id, docRect);

        qCDebug(layoutGeometryLog)
            << "  widget" << widget.m_id << "block" << it.key() << "offset" << info->m_offset
            << "blockHeight" << info->m_rect.height() << "band" << widget.m_rect << "->" << docRect;
      }
    }
  }

  if (geometry == m_widgetPreviewGeometry) {
    qCDebug(layoutGeometryLog) << "widget geometry unchanged," << geometry.size() << "entry(ies)";
    return;
  }

  if (layoutGeometryLog().isDebugEnabled()) {
    for (auto it = geometry.constBegin(); it != geometry.constEnd(); ++it) {
      const auto oldIt = m_widgetPreviewGeometry.constFind(it.key());
      if (oldIt == m_widgetPreviewGeometry.constEnd()) {
        qCDebug(layoutGeometryLog) << "widget" << it.key() << "appeared at" << it.value();
      } else if (oldIt.value() != it.value()) {
        qCDebug(layoutGeometryLog)
            << "widget" << it.key() << "moved" << oldIt.value() << "->" << it.value();
      }
    }

    for (auto it = m_widgetPreviewGeometry.constBegin(); it != m_widgetPreviewGeometry.constEnd();
         ++it) {
      if (!geometry.contains(it.key())) {
        qCDebug(layoutGeometryLog) << "widget" << it.key() << "disappeared from" << it.value();
      }
    }
  }

  m_widgetPreviewGeometry = geometry;
  emit widgetPreviewGeometryChanged();
}

void TextDocumentLayout::drawBlock(QPainter *p_painter, const QTextBlock &p_block,
                                   const QPointF &p_offset, const PaintContext &p_context,
                                   const QRectF &p_clip, bool p_allowFullWidthSelection) {
  auto info = BlockLayoutData::get(p_block);
  const QRectF &rect = info->m_rect;
  QTextLayout *layout = p_block.layout();
  auto selections = formatRangeFromSelection(p_block, p_context.selections);

  if (info->m_collapsedFoldedHeader) {
    const QRectF dotRect = info->m_collapsedHeaderDotRect.translated(p_offset);
    QColor dotColor = m_foldedPreviewHeaderForeground.isValid()
                          ? m_foldedPreviewHeaderForeground
                          : p_context.palette.color(QPalette::Text);
    for (const auto &selection : selections) {
      if (p_allowFullWidthSelection &&
          selection.format.hasProperty(QTextFormat::FullWidthSelection)) {
        const QBrush selBg = selection.format.background();
        if (selBg.style() != Qt::NoBrush) {
          const qreal lineWidth =
              qMax(rect.width(), p_clip.isValid() ? p_clip.right() : rect.width());
          p_painter->fillRect(QRectF(p_offset.x(), dotRect.top(), lineWidth, dotRect.height()),
                              selBg);
        }
        if (selection.format.hasProperty(QTextFormat::ForegroundBrush) &&
            !selection.format.boolProperty(c_cursorLineFormatProperty)) {
          dotColor = selection.format.foreground().color();
        }
      } else if (selection.length > 0 && selection.start == 0) {
        const QBrush selBg = selection.format.background();
        if (selBg.style() != Qt::NoBrush) {
          p_painter->fillRect(dotRect, selBg);
        }
        if (selection.format.hasProperty(QTextFormat::ForegroundBrush)) {
          dotColor = selection.format.foreground().color();
        }
      }
    }
    p_painter->save();
    p_painter->setFont(p_block.charFormat().font());
    p_painter->setPen(dotColor);
    p_painter->drawText(dotRect, Qt::AlignLeft | Qt::AlignVCenter, QString(3, QChar(0x00b7)));
    p_painter->restore();
  } else {
    layout->draw(p_painter, p_offset, selections, p_clip);

    for (const auto &marker : info->m_concealMarkers) {
      if (!marker.m_layout) {
        continue;
      }
      QVector<QTextLayout::FormatRange> markerSelections;
      for (const auto &selection : selections) {
        if (selection.length > 0 &&
            selection.start < concealLayoutPosition(layout, marker.m_hiddenEnd, true) &&
            qint64(selection.start) + selection.length >
                concealLayoutPosition(layout, marker.m_hiddenStart)) {
          QTextCharFormat format;
          if (selection.format.boolProperty(c_cursorLineFormatProperty)) {
            if (!selection.format.hasProperty(QTextFormat::ForegroundBrush)) {
              continue;
            }
            format.setForeground(selection.format.foreground());
          } else {
            format = selection.format;
            if (format.hasProperty(QTextFormat::FullWidthSelection)) {
              format.clearProperty(QTextFormat::FullWidthSelection);
            }
          }
          markerSelections.append({0, int(marker.m_layout->text().size()), format});
        }
      }
      marker.m_layout->draw(p_painter, p_offset + marker.m_rect.topLeft(), markerSelections,
                            p_clip);
    }
  }

  drawPreview(p_painter, p_block, p_offset);
  drawPreviewMarker(p_painter, p_block, p_offset);

  if (m_cursorWidth > 0) {
    const int blpos = p_block.position();
    const int bllen = p_block.length();
    const bool drawCursor =
        p_context.cursorPosition >= blpos && p_context.cursorPosition < blpos + bllen;
    if (drawCursor || (p_context.cursorPosition < -1 && !layout->preeditAreaText().isEmpty())) {
      int cursorPosition = p_context.cursorPosition - blpos;
      if (p_context.cursorPosition < -1) {
        cursorPosition = layout->preeditAreaPosition() - (p_context.cursorPosition + 2);
      }
      if (info->m_collapsedFoldedHeader) {
        cursorPosition = 0;
      }
      layout->drawCursor(p_painter, p_offset, cursorPosition, m_cursorWidth);
    }
  }
}

void TextDocumentLayout::setTableModeEnabled(bool p_enabled) {
  if (m_tableMode == p_enabled) {
    return;
  }
  m_tableMode = p_enabled;
  m_tableStructureValid = false;
  m_tableLayoutWidth = -1;
  if (!m_tableMode && m_tableColumnResizeTimer) {
    m_tableColumnResizeTimer->stop();
  }
  relayout();
}

QTextTable *TextDocumentLayout::findDocumentTable() const {
  QTextDocument *doc = document();
  if (!doc || !doc->rootFrame()) {
    return nullptr;
  }
  const auto frames = doc->rootFrame()->childFrames();
  for (QTextFrame *frame : frames) {
    if (auto *table = qobject_cast<QTextTable *>(frame)) {
      return table;
    }
  }
  return nullptr;
}

qreal TextDocumentLayout::tableCellInnerWidth(int p_col, int p_colSpan) const {
  if (p_col < 0 || p_col >= m_tableCols) {
    return 1.0;
  }
  const int endCol = qMin(m_tableCols - 1, p_col + qMax(1, p_colSpan) - 1);
  const qreal spanned = m_colX.at(endCol) + m_colWidth.at(endCol) - m_colX.at(p_col);
  return qMax<qreal>(1.0, spanned - 2.0 * m_tableCellPadding);
}

void TextDocumentLayout::setTableCellLineBreaks(
    const QHash<int, QVector<md::ElementRegion>> &p_breaksByBlock) {
  if (!m_tableMode) {
    return;
  }
  QTextDocument *doc = document();
  if (!doc) {
    return;
  }
  OrderedIntSet dirtyBlocks;
  for (QTextBlock blk = doc->firstBlock(); blk.isValid(); blk = blk.next()) {
    auto info = BlockLayoutData::get(blk);
    const int bn = blk.blockNumber();
    const int rev = blk.revision();
    auto it = p_breaksByBlock.constFind(bn);
    const QVector<md::ElementRegion> nextBreaks =
        (it != p_breaksByBlock.cend()) ? *it : QVector<md::ElementRegion>();
    const bool hadActiveBreaks = info->m_lineBreaksRevision == rev && !info->m_lineBreaks.isEmpty();
    const bool same = info->m_lineBreaksRevision == rev && info->m_lineBreaks == nextBreaks;
    if (!same) {
      const bool changedContent =
          info->m_lineBreaks != nextBreaks || hadActiveBreaks != !nextBreaks.isEmpty();
      info->m_lineBreaks = nextBreaks;
      info->m_lineBreaksRevision = rev;
      if (changedContent && m_tableStructureValid && m_tableBlockToOrigin.contains(bn)) {
        dirtyBlocks.insert(bn, QMapDummyValue());
      }
    }
  }
  if (!dirtyBlocks.isEmpty()) {
    layoutTableIncremental(dirtyBlocks);
  }
}

bool TextDocumentLayout::rebuildTableStructure(QTextTable *p_table) {
  m_tableSlots.clear();
  m_tableOrigins.clear();
  m_tableBlockToOrigin.clear();
  m_tableRows = 0;
  m_tableCols = 0;
  m_tableStructureValid = false;
  if (!p_table || p_table->rows() <= 0 || p_table->columns() <= 0) {
    return false;
  }

  m_tableRows = p_table->rows();
  m_tableCols = p_table->columns();
  const QTextTableFormat fmt = p_table->format().toTableFormat();
  m_tableCellPadding = qMax<qreal>(0.0, fmt.cellPadding());
  m_tableBorder = qMax<qreal>(0.0, fmt.border());
  m_tableBorderCollapse = fmt.borderCollapse();

  m_tableSlots.resize(m_tableRows * m_tableCols);
  m_tableOrigins.reserve(m_tableRows * m_tableCols);
  QTextDocument *doc = document();
  for (int r = 0; r < m_tableRows; ++r) {
    for (int c = 0; c < m_tableCols; ++c) {
      const QTextTableCell cell = p_table->cellAt(r, c);
      if (!cell.isValid()) {
        continue;
      }
      const int originR = cell.row();
      const int originC = cell.column();
      if (originR == r && originC == c) {
        TableCellEntry entry;
        entry.m_originRow = originR;
        entry.m_originCol = originC;
        entry.m_rowSpan = qMax(1, cell.rowSpan());
        entry.m_colSpan = qMax(1, cell.columnSpan());
        // Never call cell.firstCursorPosition() here: constructing a QTextCursor
        // invokes setX() -> blockBoundingRect() -> ensureTableLayoutValid()!
        entry.m_blockNumber = doc->findBlock(cell.firstPosition()).blockNumber();
        const int originIdx = m_tableOrigins.size();
        m_tableOrigins.append(entry);
        if (entry.m_blockNumber >= 0) {
          m_tableBlockToOrigin.insert(entry.m_blockNumber, originIdx);
        }
        m_tableSlots[r * m_tableCols + c] = entry;
      } else {
        m_tableSlots[r * m_tableCols + c] = m_tableSlots[originR * m_tableCols + originC];
      }
    }
  }
  m_tableStructureValid = true;
  return true;
}

void TextDocumentLayout::computeTableColumnWidths(QTextTable *p_table, qreal p_targetWidth) {
  m_colWidth.fill(0.0, m_tableCols);
  m_colX.fill(0.0, m_tableCols);
  if (m_tableCols <= 0 || !p_table) {
    return;
  }

  const qreal borderStep = m_tableBorderCollapse ? m_tableBorder : (m_tableBorder * 2.0);
  const qreal totalBorderW =
      m_tableBorderCollapse ? (m_tableCols + 1) * m_tableBorder : (m_tableCols * 2) * m_tableBorder;
  const qreal effectivePageW = p_targetWidth > 0 ? p_targetWidth : 600.0;
  const qreal usableW =
      qMax<qreal>(m_tableCols * 8.0, effectivePageW - 2.0 * m_margin - totalBorderW);

  const QTextTableFormat fmt = p_table->format().toTableFormat();
  const auto constraints = fmt.columnWidthConstraints();

  // Gather CSS/Qt-style (min-word, max-content) widths from 1-column origin cells so
  // short single-word columns keep their word intact while multi-word columns wrap first.
  QVector<qreal> minWidths(m_tableCols, 0.0);
  QVector<qreal> maxWidths(m_tableCols, 0.0);
  QTextDocument *doc = document();
  const QFontMetricsF defaultFm(doc->defaultFont());
  const qreal baseMinColW = qMin<qreal>(
      usableW / m_tableCols, qMax<qreal>(16.0, defaultFm.horizontalAdvance(QLatin1Char('M')) * 2.0 +
                                                   2.0 * m_tableCellPadding));
  for (const auto &origin : m_tableOrigins) {
    if (origin.m_colSpan != 1 || origin.m_blockNumber < 0) {
      continue;
    }
    const QTextBlock block = doc->findBlockByNumber(origin.m_blockNumber);
    if (!block.isValid()) {
      continue;
    }
    const QString text = block.text();
    const QTextCharFormat cellFmt =
        p_table->cellAt(origin.m_originRow, origin.m_originCol).format();
    const QFontMetricsF fm((cellFmt.hasProperty(QTextFormat::FontWeight) ||
                            cellFmt.hasProperty(QTextFormat::FontPointSize))
                               ? cellFmt.font()
                               : block.charFormat().font());
    const auto blockInfo = BlockLayoutData::get(block);
    const QVector<md::ElementRegion> &breaks = (blockInfo->m_lineBreaksRevision == block.revision())
                                                   ? blockInfo->m_lineBreaks
                                                   : QVector<md::ElementRegion>();
    QVector<int> failedGroups;
    const auto activeConceals = concealRunsForBlock(block, failedGroups);
    int concealIdx = 0;
    auto isBreakConcealed = [&](const md::ElementRegion &p_br) {
      while (concealIdx < activeConceals.size() &&
             activeConceals.at(concealIdx).m_hiddenEnd <= p_br.m_startPos) {
        ++concealIdx;
      }
      for (int k = concealIdx;
           k < activeConceals.size() && activeConceals.at(k).m_hiddenStart <= p_br.m_startPos;
           ++k) {
        const auto &run = activeConceals.at(k);
        if (run.m_hiddenEnd >= p_br.m_endPos && run.m_replacement.isEmpty()) {
          return true;
        }
      }
      return false;
    };

    qreal maxSegmentWidth = 0.0;
    qreal longestWord = 0.0;
    auto measureSegment = [&](int p_segStart, int p_segEnd) {
      if (p_segEnd <= p_segStart) {
        return;
      }
      maxSegmentWidth =
          qMax(maxSegmentWidth, fm.horizontalAdvance(text.mid(p_segStart, p_segEnd - p_segStart)));
      int pos = p_segStart;
      while (pos < p_segEnd) {
        while (pos < p_segEnd && text.at(pos).isSpace()) {
          ++pos;
        }
        const int start = pos;
        while (pos < p_segEnd && !text.at(pos).isSpace()) {
          ++pos;
        }
        if (pos > start) {
          longestWord = qMax(longestWord, fm.horizontalAdvance(text.mid(start, pos - start)));
        }
      }
    };

    int segStart = 0;
    const int len = text.size();
    for (const auto &br : breaks) {
      if (br.m_startPos < segStart || br.m_endPos <= br.m_startPos || br.m_endPos > len) {
        continue;
      }
      const int segEnd = isBreakConcealed(br) ? br.m_startPos : br.m_endPos;
      measureSegment(segStart, segEnd);
      segStart = br.m_endPos;
    }
    measureSegment(segStart, len);

    const qreal cellMax = maxSegmentWidth + 2.0 * m_tableCellPadding + 8.0;
    maxWidths[origin.m_originCol] = qMax(maxWidths[origin.m_originCol], cellMax);
    const qreal cellMin = qMin(longestWord + 2.0 * m_tableCellPadding + 4.0, usableW * 0.5);
    minWidths[origin.m_originCol] = qMax(minWidths[origin.m_originCol], cellMin);
  }

  qreal fixedSum = 0.0;
  qreal varMinSum = 0.0;
  qreal varMaxSum = 0.0;
  QVector<bool> isFixed(m_tableCols, false);
  for (int c = 0; c < m_tableCols; ++c) {
    if (c < constraints.size()) {
      const QTextLength &len = constraints.at(c);
      if (len.type() == QTextLength::FixedLength && len.rawValue() > 0) {
        m_colWidth[c] = len.rawValue();
        isFixed[c] = true;
        fixedSum += m_colWidth[c];
        continue;
      } else if (len.type() == QTextLength::PercentageLength && len.rawValue() > 0) {
        m_colWidth[c] = usableW * (len.rawValue() / 100.0);
        isFixed[c] = true;
        fixedSum += m_colWidth[c];
        continue;
      }
    }
    minWidths[c] = qMax(minWidths[c], baseMinColW);
    maxWidths[c] = qMax(maxWidths[c], minWidths[c]);
    varMinSum += minWidths[c];
    varMaxSum += maxWidths[c];
  }

  const qreal remainingW = qMax<qreal>(0.0, usableW - fixedSum);
  if (varMaxSum > 0.0 && remainingW > 0.0) {
    if (varMaxSum <= remainingW) {
      const qreal scale = remainingW / varMaxSum;
      for (int c = 0; c < m_tableCols; ++c) {
        if (!isFixed[c]) {
          m_colWidth[c] = qMax<qreal>(4.0, maxWidths[c] * scale);
        }
      }
    } else if (varMinSum <= remainingW) {
      const qreal surplus = remainingW - varMinSum;
      const qreal excessSum = varMaxSum - varMinSum;
      for (int c = 0; c < m_tableCols; ++c) {
        if (!isFixed[c]) {
          const qreal extra = excessSum > 0.0
                                  ? surplus * ((maxWidths[c] - minWidths[c]) / excessSum)
                                  : surplus * (minWidths[c] / varMinSum);
          m_colWidth[c] = qMax<qreal>(4.0, minWidths[c] + extra);
        }
      }
    } else {
      const qreal scale = remainingW / varMinSum;
      for (int c = 0; c < m_tableCols; ++c) {
        if (!isFixed[c]) {
          m_colWidth[c] = qMax<qreal>(4.0, minWidths[c] * scale);
        }
      }
    }
  }

  qreal x = m_margin + m_tableBorder;
  for (int c = 0; c < m_tableCols; ++c) {
    m_colX[c] = x;
    x += m_colWidth[c] + borderStep;
  }
}

void TextDocumentLayout::layoutEmptyTableDocument() {
  QTextDocument *doc = document();
  m_tableRows = 0;
  m_tableCols = 0;
  m_tableSlots.clear();
  m_tableOrigins.clear();
  m_tableBlockToOrigin.clear();
  m_colX.clear();
  m_colWidth.clear();
  m_rowY.clear();
  m_rowHeight.clear();
  m_tableRect = QRectF();
  m_tableStructureValid = true;
  m_tableLayoutWidth = doc->pageSize().width();
  m_blockCount = doc->blockCount();

  for (QTextBlock blk = doc->firstBlock(); blk.isValid(); blk = blk.next()) {
    auto info = BlockLayoutData::get(blk);
    info->reset();
    info->m_rect = QRectF(0, 0, 1.0, 0.0);
    info->m_xOffset = m_margin;
    info->m_offset = m_margin;
  }

  const qreal oldW = m_width;
  const qreal oldH = m_height;
  m_width = 0.0;
  m_height = 0.0;
  if (!realEqual(oldW, m_width) || !realEqual(oldH, m_height)) {
    emit documentSizeChanged(documentSize());
  }
}

void TextDocumentLayout::recomputeTableRowGeometry(QTextTable *p_table) {
  Q_UNUSED(p_table);
  QTextDocument *doc = document();
  const qreal borderStep = m_tableBorderCollapse ? m_tableBorder : (m_tableBorder * 2.0);
  const qreal minRowH =
      qMax<qreal>(1.0, QFontMetricsF(doc->defaultFont()).height() + 2.0 * m_tableCellPadding);

  m_rowHeight.fill(minRowH, m_tableRows);

  // Pass 1: single-row origins determine independent single-row minima.
  QVector<int> multiRowOrigins;
  for (int i = 0; i < m_tableOrigins.size(); ++i) {
    const auto &origin = m_tableOrigins.at(i);
    if (origin.m_blockNumber < 0) {
      continue;
    }
    if (origin.m_rowSpan > 1) {
      multiRowOrigins.append(i);
      continue;
    }
    const QTextBlock block = doc->findBlockByNumber(origin.m_blockNumber);
    if (!block.isValid()) {
      continue;
    }
    const qreal cellH = BlockLayoutData::get(block)->m_rect.height() + 2.0 * m_tableCellPadding;
    m_rowHeight[origin.m_originRow] = qMax(m_rowHeight[origin.m_originRow], cellH);
  }

  // Pass 2: multi-row spans ordered by ending row so overlapping spans distribute
  // deficits cleanly on both growth and shrinkage.
  std::sort(multiRowOrigins.begin(), multiRowOrigins.end(), [this](int p_a, int p_b) {
    const auto &a = m_tableOrigins.at(p_a);
    const auto &b = m_tableOrigins.at(p_b);
    const int endA = a.m_originRow + a.m_rowSpan - 1;
    const int endB = b.m_originRow + b.m_rowSpan - 1;
    if (endA != endB) {
      return endA < endB;
    }
    return a.m_originRow < b.m_originRow;
  });
  for (int idx : multiRowOrigins) {
    const auto &origin = m_tableOrigins.at(idx);
    const QTextBlock block = doc->findBlockByNumber(origin.m_blockNumber);
    if (!block.isValid()) {
      continue;
    }
    const qreal cellH = BlockLayoutData::get(block)->m_rect.height() + 2.0 * m_tableCellPadding;
    const int endRow = qMin(m_tableRows - 1, origin.m_originRow + origin.m_rowSpan - 1);
    qreal coveredH = 0.0;
    for (int r = origin.m_originRow; r <= endRow; ++r) {
      coveredH += m_rowHeight.at(r);
    }
    coveredH += (endRow - origin.m_originRow) * borderStep;
    if (cellH > coveredH) {
      m_rowHeight[endRow] += (cellH - coveredH);
    }
  }

  m_rowY.resize(m_tableRows);
  qreal y = m_margin + m_tableBorder;
  for (int r = 0; r < m_tableRows; ++r) {
    m_rowY[r] = y;
    y += m_rowHeight.at(r) + borderStep;
  }
  const qreal tableBottom =
      m_tableRows > 0 ? (m_rowY.last() + m_rowHeight.last() + m_tableBorder) : m_margin;
  const qreal tableRight =
      m_tableCols > 0 ? (m_colX.last() + m_colWidth.last() + m_tableBorder) : m_margin;
  m_tableRect = QRectF(m_margin, m_margin, qMax<qreal>(0.0, tableRight - m_margin),
                       qMax<qreal>(0.0, tableBottom - m_margin));

  // Assign origin offsets to every origin cell block and zero-height non-null
  // sentinel rects to root-frame boundary blocks.
  const int firstOriginBn = m_tableOrigins.isEmpty() ? 0 : m_tableOrigins.first().m_blockNumber;
  for (QTextBlock blk = doc->firstBlock(); blk.isValid(); blk = blk.next()) {
    const int bn = blk.blockNumber();
    auto info = BlockLayoutData::get(blk);
    auto it = m_tableBlockToOrigin.constFind(bn);
    if (it != m_tableBlockToOrigin.cend()) {
      const auto &origin = m_tableOrigins.at(*it);
      info->m_xOffset = m_colX.at(origin.m_originCol) + m_tableCellPadding;
      info->m_offset = m_rowY.at(origin.m_originRow) + m_tableCellPadding;
    } else {
      if (info->isNull()) {
        info->m_rect = QRectF(0, 0, 1.0, 0.0);
      } else {
        info->m_rect.setHeight(0.0);
      }
      info->m_xOffset = m_margin;
      info->m_offset = bn < firstOriginBn ? m_margin : m_tableRect.bottom();
    }
  }

  const qreal oldW = m_width;
  const qreal oldH = m_height;
  m_width = m_tableRect.right() + m_margin;
  m_height = m_tableRect.bottom() + m_margin;
  if (!realEqual(oldW, m_width) || !realEqual(oldH, m_height)) {
    emit documentSizeChanged(documentSize());
  }
}

void TextDocumentLayout::layoutTableFull() {
  if (m_tableColumnResizeTimer) {
    m_tableColumnResizeTimer->stop();
  }
  PassGuard pass(this);
  QTextDocument *doc = document();
  m_margin = doc->documentMargin();
  QTextTable *table = findDocumentTable();
  if (!table || !rebuildTableStructure(table)) {
    layoutEmptyTableDocument();
    emit update(QRectF(0., 0., 1000000000., 1000000000.));
    return;
  }

  m_tableLayoutWidth = doc->pageSize().width();
  m_blockCount = doc->blockCount();
  computeTableColumnWidths(table, m_tableLayoutWidth);

  if (!m_concealGroups.isEmpty() || !m_pendingConcealBlocks.isEmpty()) {
    OrderedIntSet originBlocks;
    for (const auto &origin : m_tableOrigins) {
      if (origin.m_blockNumber >= 0) {
        originBlocks.insert(origin.m_blockNumber, QMapDummyValue());
      }
    }
    layoutConcealBlocks(originBlocks);
  } else {
    for (const auto &origin : m_tableOrigins) {
      if (origin.m_blockNumber < 0) {
        continue;
      }
      QTextBlock block = doc->findBlockByNumber(origin.m_blockNumber);
      if (block.isValid()) {
        clearBlockLayout(block);
        layoutBlock(block, tableCellInnerWidth(origin.m_originCol, origin.m_colSpan));
      }
    }
  }

  recomputeTableRowGeometry(table);
  emit update(QRectF(0., 0., 1000000000., 1000000000.));
}

void TextDocumentLayout::layoutTableIncremental(const OrderedIntSet &p_dirtyBlocks) {
  PassGuard pass(this);
  QTextDocument *doc = document();
  QTextTable *table = findDocumentTable();
  if (!m_tableStructureValid || !table || table->rows() != m_tableRows ||
      table->columns() != m_tableCols || !realEqual(m_tableLayoutWidth, doc->pageSize().width())) {
    layoutTableFull();
    return;
  }

  auto affected = p_dirtyBlocks;
  const bool grouped = !m_concealGroups.isEmpty() || !m_pendingConcealBlocks.isEmpty();
  if (grouped) {
    layoutConcealBlocks(affected);
  }
  if (affected.isEmpty()) {
    return;
  }

  int minRow = m_tableRows;
  QVector<QTextBlock> shapedBlocks;
  shapedBlocks.reserve(affected.size());
  for (auto it = affected.keyBegin(); it != affected.keyEnd(); ++it) {
    auto originIt = m_tableBlockToOrigin.constFind(*it);
    if (originIt == m_tableBlockToOrigin.cend()) {
      layoutTableFull();
      return;
    }
    const auto &origin = m_tableOrigins.at(*originIt);
    minRow = qMin(minRow, origin.m_originRow);
    QTextBlock block = doc->findBlockByNumber(*it);
    if (block.isValid()) {
      if (!grouped) {
        clearBlockLayout(block);
        layoutBlock(block, tableCellInnerWidth(origin.m_originCol, origin.m_colSpan));
      }
      shapedBlocks.append(block);
    }
  }

  const QVector<qreal> oldRowHeight = m_rowHeight;
  recomputeTableRowGeometry(table);

  if (shapedBlocks.size() == 1 && m_rowHeight == oldRowHeight) {
    emit updateBlock(shapedBlocks.first());
  } else {
    const qreal dirtyTop = (minRow >= 0 && minRow < m_rowY.size())
                               ? qMax<qreal>(0.0, m_rowY.at(minRow) - m_tableBorder)
                               : 0.0;
    emit update(QRectF(0., dirtyTop, 1000000000., 1000000000.));
  }
  scheduleTableColumnRebalance();
}

void TextDocumentLayout::scheduleTableColumnRebalance() {
  if (!m_tableMode) {
    return;
  }
  if (!m_tableColumnResizeTimer) {
    m_tableColumnResizeTimer = new QTimer(this);
    m_tableColumnResizeTimer->setSingleShot(true);
    m_tableColumnResizeTimer->setInterval(1000);
    connect(m_tableColumnResizeTimer, &QTimer::timeout, this,
            &TextDocumentLayout::rebalanceTableColumns);
  }
  m_tableColumnResizeTimer->start();
}

void TextDocumentLayout::rebalanceTableColumns() {
  if (!m_tableMode || !m_tableStructureValid) {
    return;
  }
  if (isBusy()) {
    scheduleTableColumnRebalance();
    return;
  }
  QTextDocument *doc = document();
  QTextTable *table = findDocumentTable();
  if (!doc || !table || table->rows() != m_tableRows || table->columns() != m_tableCols) {
    return;
  }
  // Defer while any cell has an active IME preedit so clearBlockLayout() never drops composition.
  for (const auto &origin : m_tableOrigins) {
    if (origin.m_blockNumber < 0) {
      continue;
    }
    const QTextBlock block = doc->findBlockByNumber(origin.m_blockNumber);
    if (block.isValid() && block.layout() && !block.layout()->preeditAreaText().isEmpty()) {
      scheduleTableColumnRebalance();
      return;
    }
  }
  const QVector<qreal> oldColWidth = m_colWidth;
  const QVector<qreal> oldColX = m_colX;
  computeTableColumnWidths(table, m_tableLayoutWidth);
  bool changed = (oldColWidth.size() != m_colWidth.size());
  if (!changed) {
    for (int c = 0; c < m_colWidth.size(); ++c) {
      if (!realEqual(oldColWidth.at(c), m_colWidth.at(c))) {
        changed = true;
        break;
      }
    }
  }
  if (!changed) {
    m_colX = oldColX;
    return;
  }
  layoutTableFull();
}

void TextDocumentLayout::ensureTableLayoutValid() const {
  QTextDocument *doc = document();
  if (!doc) {
    return;
  }
  QTextTable *table = findDocumentTable();
  const bool needFull =
      !m_tableStructureValid || doc->blockCount() != m_blockCount ||
      !realEqual(m_tableLayoutWidth, doc->pageSize().width()) ||
      (table && (table->rows() != m_tableRows || table->columns() != m_tableCols)) ||
      (!table && (m_tableRows > 0 || m_tableCols > 0));
  if (needFull) {
    const_cast<TextDocumentLayout *>(this)->layoutTableFull();
  }
}

int TextDocumentLayout::findTableBlockByPosition(const QPointF &p_point,
                                                 Qt::HitTestAccuracy p_accuracy) const {
  ensureTableLayoutValid();
  if (m_tableRows <= 0 || m_tableCols <= 0 || m_rowY.isEmpty() || m_colX.isEmpty()) {
    return -1;
  }
  if (p_accuracy == Qt::ExactHit && !m_tableRect.contains(p_point)) {
    return -1;
  }
  if (p_point.y() > m_tableRect.bottom()) {
    const QTextBlock last = document()->lastBlock();
    return last.isValid() ? last.blockNumber() : -1;
  }

  // Binary search row by Y.
  int row = m_tableRows - 1;
  if (p_point.y() <= m_rowY.first()) {
    row = 0;
  } else if (p_point.y() < m_rowY.last() + m_rowHeight.last()) {
    auto it = std::upper_bound(m_rowY.cbegin(), m_rowY.cend(), p_point.y());
    row = qBound(0, int(it - m_rowY.cbegin()) - 1, m_tableRows - 1);
  }

  // Binary search column by X.
  int col = m_tableCols - 1;
  if (p_point.x() <= m_colX.first()) {
    col = 0;
  } else if (p_point.x() < m_colX.last() + m_colWidth.last()) {
    auto it = std::upper_bound(m_colX.cbegin(), m_colX.cend(), p_point.x());
    col = qBound(0, int(it - m_colX.cbegin()) - 1, m_tableCols - 1);
  }

  return m_tableSlots.at(row * m_tableCols + col).m_blockNumber;
}

void TextDocumentLayout::drawTable(QPainter *p_painter, const PaintContext &p_context) {
  ensureTableLayoutValid();
  QTextTable *table = findDocumentTable();
  if (!table || m_tableRows <= 0 || m_tableCols <= 0 || m_rowY.isEmpty() || m_colX.isEmpty()) {
    return;
  }

  const QRectF clip = p_context.clip;
  int firstRow = 0;
  int lastRow = m_tableRows - 1;
  if (clip.isValid()) {
    auto itFirst = std::upper_bound(m_rowY.cbegin(), m_rowY.cend(), clip.top());
    firstRow = qBound(0, int(itFirst - m_rowY.cbegin()) - 1, m_tableRows - 1);
    auto itLast = std::upper_bound(m_rowY.cbegin(), m_rowY.cend(), clip.bottom());
    lastRow = qBound(firstRow, int(itLast - m_rowY.cbegin()) - 1, m_tableRows - 1);
  }

  struct TableSelectionRect {
    int m_firstRow = 0;
    int m_lastRow = -1;
    int m_firstCol = 0;
    int m_lastCol = -1;
    QBrush m_bg;
  };
  QVector<TableSelectionRect> complexSelections;
  for (const auto &sel : p_context.selections) {
    if (!sel.cursor.hasComplexSelection()) {
      continue;
    }
    int sr = -1, nr = 0, sc = -1, nc = 0;
    sel.cursor.selectedTableCells(&sr, &nr, &sc, &nc);
    if (sr >= 0 && nr > 0 && sc >= 0 && nc > 0) {
      QBrush bg = sel.format.background();
      if (bg.style() == Qt::NoBrush) {
        bg = p_context.palette.brush(QPalette::Highlight);
      }
      complexSelections.append({sr, sr + nr - 1, sc, sc + nc - 1, bg});
    }
  }

  const QTextTableFormat tableFmt = table->format().toTableFormat();
  const QBrush borderBrush = tableFmt.borderBrush().style() != Qt::NoBrush
                                 ? tableFmt.borderBrush()
                                 : p_context.palette.brush(QPalette::Text);
  const QPen borderPen(borderBrush, m_tableBorder);

  p_painter->setRenderHints(QPainter::SmoothPixmapTransform | QPainter::Antialiasing);
  QPen oldPen = p_painter->pen();
  p_painter->setPen(p_context.palette.color(QPalette::Text));

  QTextDocument *doc = document();
  for (const auto &origin : m_tableOrigins) {
    const int r = origin.m_originRow;
    const int c = origin.m_originCol;
    const int endR = qMin(m_tableRows - 1, r + origin.m_rowSpan - 1);
    const int endC = qMin(m_tableCols - 1, c + origin.m_colSpan - 1);
    if (endR < firstRow || r > lastRow) {
      continue;
    }

    const qreal left = m_colX.at(c);
    const qreal top = m_rowY.at(r);
    const qreal right = m_colX.at(endC) + m_colWidth.at(endC);
    const qreal bottom = m_rowY.at(endR) + m_rowHeight.at(endR);
    const QRectF cellRect(left, top, right - left, bottom - top);

    const QTextTableCell cell = table->cellAt(r, c);
    QBrush cellBg = cell.format().background();
    if (cellBg.style() == Qt::NoBrush && origin.m_blockNumber >= 0) {
      cellBg = doc->findBlockByNumber(origin.m_blockNumber).blockFormat().background();
    }
    if (cellBg.style() != Qt::NoBrush) {
      p_painter->fillRect(cellRect, cellBg);
    }

    for (const auto &cs : complexSelections) {
      if (r <= cs.m_lastRow && endR >= cs.m_firstRow && c <= cs.m_lastCol &&
          endC >= cs.m_firstCol) {
        p_painter->fillRect(cellRect, cs.m_bg);
        break;
      }
    }

    if (m_tableBorder > 0.0) {
      p_painter->save();
      p_painter->setPen(borderPen);
      p_painter->setBrush(Qt::NoBrush);
      const qreal half = m_tableBorder * 0.5;
      p_painter->drawRect(cellRect.adjusted(-half, -half, half, half));
      p_painter->restore();
    }

    if (origin.m_blockNumber >= 0) {
      const QTextBlock block = doc->findBlockByNumber(origin.m_blockNumber);
      if (block.isValid() && block.isVisible()) {
        auto info = BlockLayoutData::get(block);
        if (info->hasOffset()) {
          p_painter->save();
          p_painter->setClipRect(cellRect, Qt::IntersectClip);
          p_painter->setPen(p_context.palette.color(QPalette::Text));
          const QRectF effectiveClip = clip.isValid() ? clip.intersected(cellRect) : cellRect;
          drawBlock(p_painter, block, info->origin(), p_context, effectiveClip, false);
          p_painter->restore();
        }
      }
    }
  }

  p_painter->setPen(oldPen);
}

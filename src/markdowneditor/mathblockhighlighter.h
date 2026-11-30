#ifndef MATHBLOCKHIGHLIGHTER_H
#define MATHBLOCKHIGHLIGHTER_H

#include <QObject>
#include <QSharedPointer>
#include <QVector>

#include <vtextedit/global.h>
#include <vtextedit/lrucache.h>
#include <vtextedit/markdownhighlighterdata.h>
#include <vtextedit/syntaxhighlighting.h>

namespace vte {
// Native display-math source highlighting. Code and math share an editor-owned
// catalog/context, but each operation starts independent grammar line state.
class MathBlockHighlighter : public QObject {
  Q_OBJECT
public:
  typedef QVector<QVector<md::HLUnitStyle>> HighlightStyles;

  struct HighlightResult {
    HighlightResult() = default;

    HighlightResult(TimeStamp p_timeStamp, int p_index, int p_startBlock)
        : m_timeStamp(p_timeStamp), m_index(p_index), m_startBlock(p_startBlock) {}

    TimeStamp m_timeStamp = 0;

    // Index in the display math blocks passed to highlight().
    int m_index = 0;

    // First block number of the display math range.
    int m_startBlock = -1;

    // Highlight styles for each line (block) within the display math range in
    // order.
    HighlightStyles m_highlights;
  };

  MathBlockHighlighter(const QSharedPointer<SyntaxHighlighting> &p_context, const QString &p_syntax,
                       QObject *p_parent);

  // @p_mathBlocks: display math blocks only (m_previewedAsBlock == true).
  void highlight(TimeStamp p_timeStamp, const QVector<md::MathBlock> &p_mathBlocks);

  void invalidateHighlightCache();

  bool setConfiguration(const QSharedPointer<SyntaxHighlighting> &p_context,
                        const QString &p_syntax);

signals:

  void mathHighlightCompleted(const MathBlockHighlighter::HighlightResult &p_result);

private:
  struct CacheEntry {
    CacheEntry() = default;

    CacheEntry(TimeStamp p_timeStamp, const HighlightStyles &p_highlights)
        : m_timeStamp(p_timeStamp), m_highlights(p_highlights) {}

    bool isNull() const { return m_timeStamp == 0; }

    TimeStamp m_timeStamp = 0;
    HighlightStyles m_highlights;
  };

  // Compute the first block number of a display math block whose m_blockNumber
  // is the last block of the range.
  static int startBlockOf(const md::MathBlock &p_block);

  QSharedPointer<SyntaxHighlighting> m_context;
  QString m_syntax;

  // Exact physical source is the key; theme/syntax changes invalidate the cache.
  LruCache<QString, CacheEntry> m_cache;
};
} // namespace vte

#endif // MATHBLOCKHIGHLIGHTER_H

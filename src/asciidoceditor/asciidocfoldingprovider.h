#ifndef VTE_ASCIIDOCFOLDINGPROVIDER_H
#define VTE_ASCIIDOCFOLDINGPROVIDER_H

#include <QObject>
#include <QSet>
#include <texteditor/textfolding.h>
#include <vtextedit/asciidocdocument.h>

namespace vte {
class AsciiDocFoldingProvider final : public QObject {
public:
  AsciiDocFoldingProvider(TextFolding *p_textFolding, QTextDocument *p_document);

  void update(const AsciiDocDocumentPtr &p_document, const QSet<int> &p_autoFoldLines,
              int p_cursorLine);
  // Unlike update(..., {}, ...), an empty preview pass retires automatic folds.
  void autoFold(const QSet<int> &p_autoFoldLines, int p_cursorLine);
  void clear();

private:
  enum class FoldState { Undecided, Automatic, Settled };

  struct Entry {
    adoc::BlockKind m_kind;
    int m_level;
    qint64 m_id = TextFolding::InvalidRangeId;
    FoldState m_state = FoldState::Undecided;
  };

  bool liveRange(qint64 p_id, TextFolding::RangeSpec &p_range) const;
  void publish(QVector<TextFolding::RangeSpec> &p_ranges, bool p_changed,
               const QSet<int> *p_autoFoldLines, int p_cursorLine);

  TextFolding *m_textFolding;
  QTextDocument *m_document;
  QVector<Entry> m_entries;
  bool m_hasAutomaticFolds = false;
};
} // namespace vte

#endif // VTE_ASCIIDOCFOLDINGPROVIDER_H

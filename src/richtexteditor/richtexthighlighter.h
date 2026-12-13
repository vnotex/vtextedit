#ifndef RICHTEXTHIGHLIGHTER_H
#define RICHTEXTHIGHLIGHTER_H

#include <vtextedit/syntaxhighlighting.h>
#include <vtextedit/vsyntaxhighlighter.h>

#include <QHash>
#include <QString>
#include <QTextCharFormat>
#include <QVector>

#include <memory>

namespace vte {
// Layout-only highlighter for VRichTextEditor:
//   - Code blocks: highlights contiguous runs sharing a language via SyntaxHighlighting
//     with O(N) cached group tokenization and document-owned pending rehighlight flags.
//   - Non-code blocks: spell-check underlines skipping inline-code spans.
// Never mutates QTextDocument formatting, toHtml(), or undo history.
class RichTextHighlighter : public VSyntaxHighlighter {
  Q_OBJECT
public:
  RichTextHighlighter(QTextDocument *p_doc, const QString &p_syntaxTheme, bool p_darkTheme = false);

  ~RichTextHighlighter() Q_DECL_OVERRIDE = default;

  void setSyntaxTheme(const QString &p_syntaxTheme, bool p_darkTheme = false);

  void invalidateCodeGroups();

  // Diagnostic counter for tests: number of SyntaxHighlighting::highlight() calls performed.
  quint64 codeGroupHighlightCount() const { return m_highlightCallCount; }
  void resetCodeGroupHighlightCount() { m_highlightCallCount = 0; }

protected:
  void highlightBlock(const QString &p_text) Q_DECL_OVERRIDE;

private slots:
  void onContentsChange(int p_position, int p_charsRemoved, int p_charsAdded);

  void flushPendingRehighlights();

private:
  struct BlockToken {
    int m_offset = 0;
    int m_length = 0;
    int m_styleIndex = 0;
  };

  struct CachedCodeGroup {
    int m_startBlock = -1;
    int m_blockCount = 0;
    QString m_language;
    quint64 m_themeGeneration = 0;
    quint64 m_validatedDocGeneration = 0;
    quint64 m_contentHash = 0;
    QVector<QTextCharFormat> m_styles;
    QVector<QVector<BlockToken>> m_perBlockTokens;
  };

  void rebuildGroupIndexIfNeeded();
  void ensureGroupHighlighted(int p_groupStart);
  void schedulePendingRehighlightFlush();
  void highlightCodeBlock(const QTextBlock &p_block);
  void highlightSpellCheck(const QTextBlock &p_block, const QString &p_text);

  QString m_syntaxTheme;
  bool m_darkTheme = false;
  quint64 m_themeGeneration = 1;
  quint64 m_docGeneration = 1;
  quint64 m_indexedGeneration = 0;
  quint64 m_highlightCallCount = 0;

  std::unique_ptr<SyntaxHighlighting> m_syntaxHighlighting;

  // Map from any code block number -> start block number of its contiguous group.
  QHash<int, int> m_blockToGroupStart;

  // Map from group start block number -> cached group tokenization.
  QHash<int, CachedCodeGroup> m_codeGroups;

  bool m_rehighlightFlushScheduled = false;
  bool m_inFlush = false;
};
} // namespace vte

#endif // RICHTEXTHIGHLIGHTER_H

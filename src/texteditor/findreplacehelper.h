#ifndef FINDREPLACEHELPER_H
#define FINDREPLACEHELPER_H

#include <QList>
#include <QRegularExpressionMatch>
#include <QStringList>
#include <QTextCursor>
#include <functional>

#include <vtextedit/global.h>

namespace vte {
class ExtraSelectionMgr;
class VTextEdit;

class FindReplaceHelper {
public:
  FindReplaceHelper(VTextEdit *p_textEdit, ExtraSelectionMgr *p_extraSelectionMgr,
                    int p_incrementalSearchSelection, int p_searchSelection,
                    int p_searchUnderCursorSelection);

  void setRevealBlockCallback(std::function<void(const QTextBlock &)> p_callback) {
    m_revealBlockCallback = std::move(p_callback);
  }
  void peekText(const QString &p_text, FindFlags p_flags);

  FindResult findText(const QStringList &p_texts, FindFlags p_flags, int p_start = 0,
                      int p_end = -1, int p_currentMatchLine = -1);

  FindResult replaceText(const QString &p_text, FindFlags p_flags, const QString &p_replaceText,
                         int p_start = 0, int p_end = -1);

  FindResult replaceAll(const QString &p_text, FindFlags p_flags, const QString &p_replaceText,
                        int p_start = 0, int p_end = -1);

  void clearIncrementalSearchHighlight();

  void clearSearchHighlight();

  void clearCache();

private:
  struct FindResultCache {
    void clear();

    bool matched(const QStringList &p_texts, FindFlags p_flags, int p_start, int p_end) const;

    void update(const QStringList &p_texts, FindFlags p_flags, int p_start, int p_end,
                const QList<QTextCursor> &p_result,
                const QList<QRegularExpressionMatch> &p_regExpMatches);

    int m_start = -1;
    int m_end = -1;

    QStringList m_texts;

    FindFlags m_flags = FindFlag::None;

    QList<QTextCursor> m_result;

    QList<QRegularExpressionMatch> m_regExpMatches;
  };

  FindResult findTextHelper(const QStringList &p_texts, FindFlags p_flags, int p_start, int p_end,
                            bool p_skipCurrent, QTextCursor &p_cursor);

  const QList<QTextCursor> &findAllText(const QStringList &p_texts, FindFlags p_flags, int p_start,
                                        int p_end);

  void highlightSearch(const QList<QTextCursor> &p_results, int p_currentIdx);

  static QString expandRegularExpressionReplacement(const QString &p_replaceText,
                                                    const QRegularExpressionMatch &p_match);

  static int selectCursor(const QList<QTextCursor> &p_cursors, int p_pos, bool p_skipCurrent,
                          bool p_forward, bool &p_isWrapped);

  VTextEdit *m_textEdit = nullptr;

  ExtraSelectionMgr *m_extraSelectionMgr = nullptr;

  int m_incrementalSearchExtraSelection = -1;
  int m_searchExtraSelection = -1;
  int m_searchUnderCursorExtraSelection = -1;

  FindResultCache m_findResultCache;
  std::function<void(const QTextBlock &)> m_revealBlockCallback;
};
} // namespace vte

#endif // FINDREPLACEHELPER_H

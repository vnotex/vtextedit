#include "findreplacehelper.h"

#include "extraselectionmgr.h"
#include <vtextedit/texteditutils.h>
#include <vtextedit/vtextedit.h>

#include <QTextBlock>
#include <QTextDocument>
#include <QToolTip>
#include <QVector>

#include <algorithm>

using namespace vte;

namespace {
struct Replacement {
  int m_start;
  int m_end;
  QString m_text;
};
} // namespace

void FindReplaceHelper::FindResultCache::clear() {
  m_start = -1;
  m_end = -1;

  m_texts.clear();
  m_flags = FindFlag::None;
  m_result.clear();
  m_regExpMatches.clear();
}

bool FindReplaceHelper::FindResultCache::matched(const QStringList &p_texts, FindFlags p_flags,
                                                 int p_start, int p_end) const {
  return (m_flags & ~FindFlag::FindBackward) == (p_flags & ~FindFlag::FindBackward) &&
         m_start == p_start && m_end == p_end && m_texts == p_texts;
}

void FindReplaceHelper::FindResultCache::update(
    const QStringList &p_texts, FindFlags p_flags, int p_start, int p_end,
    const QList<QTextCursor> &p_result, const QList<QRegularExpressionMatch> &p_regExpMatches) {
  m_texts = p_texts;
  m_flags = p_flags;
  m_start = p_start;
  m_end = p_end;
  m_result = p_result;
  m_regExpMatches = p_regExpMatches;
}

FindReplaceHelper::FindReplaceHelper(VTextEdit *p_textEdit, ExtraSelectionMgr *p_extraSelectionMgr,
                                     int p_incrementalSearchSelection, int p_searchSelection,
                                     int p_searchUnderCursorSelection)
    : m_textEdit(p_textEdit), m_extraSelectionMgr(p_extraSelectionMgr),
      m_incrementalSearchExtraSelection(p_incrementalSearchSelection),
      m_searchExtraSelection(p_searchSelection),
      m_searchUnderCursorExtraSelection(p_searchUnderCursorSelection) {}

void FindReplaceHelper::peekText(const QString &p_text, FindFlags p_flags) {
  if (p_text.isEmpty()) {
    clearIncrementalSearchHighlight();
    return;
  }
  int start = m_textEdit->textCursor().position();
  int skipPosition = start;

  while (true) {
    auto cursor = m_textEdit->findText(p_text, p_flags, start);
    if (cursor.isNull()) {
      break;
    }

    if (!(p_flags & FindFlag::FindBackward) && cursor.selectionStart() == skipPosition) {
      skipPosition = -1;
      start = cursor.selectionEnd();
      continue;
    }
    const QTextBlock matchBlock = m_textEdit->document()->findBlock(cursor.selectionStart());
    if (m_revealBlockCallback && matchBlock.isValid() && !matchBlock.isVisible()) {
      m_revealBlockCallback(matchBlock);
    }
    TextEditUtils::ensureBlockVisible(m_textEdit, matchBlock.blockNumber());
    QList<QTextCursor> selections;
    selections.append(cursor);
    m_extraSelectionMgr->setSelections(m_incrementalSearchExtraSelection, selections);
    return;
  }

  clearIncrementalSearchHighlight();
}

FindResult FindReplaceHelper::findText(const QStringList &p_texts, FindFlags p_flags, int p_start,
                                       int p_end, int p_currentMatchLine) {
  auto cursor = m_textEdit->textCursor();
  bool skipCurrent = true;
  if (p_currentMatchLine > -1) {
    int pos = m_textEdit->document()->findBlockByNumber(p_currentMatchLine).position();
    cursor.setPosition(pos);
    skipCurrent = false;
  }
  auto result = findTextHelper(p_texts, p_flags, p_start, p_end, skipCurrent, cursor);
  if (!cursor.isNull()) {
    cursor.setPosition(cursor.selectionStart());
    const QTextBlock matchBlock = cursor.block();
    if (m_revealBlockCallback && matchBlock.isValid() && !matchBlock.isVisible()) {
      m_revealBlockCallback(matchBlock);
    }
    m_textEdit->setTextCursor(cursor);
  }
  return result;
}

FindResult FindReplaceHelper::findTextHelper(const QStringList &p_texts, FindFlags p_flags,
                                             int p_start, int p_end, bool p_skipCurrent,
                                             QTextCursor &p_cursor) {
  clearIncrementalSearchHighlight();

  FindResult result;
  if (p_texts.isEmpty() || (p_texts.size() == 1 && p_texts[0].isEmpty()) ||
      (p_start >= p_end && p_end >= 0)) {
    clearSearchHighlight();
    p_cursor = QTextCursor();
    return result;
  }

  const auto &allResults = findAllText(p_texts, p_flags, p_start, p_end);
  if (!allResults.isEmpty()) {
    bool wrapped = false;
    int idx = selectCursor(allResults, p_cursor.position(), p_skipCurrent,
                           !(p_flags & FindFlag::FindBackward), wrapped);
    Q_ASSERT(idx != -1);
    p_cursor = allResults[idx];

    highlightSearch(allResults, idx);

    result.m_totalMatches = allResults.size();
    result.m_currentMatchIndex = idx;
    result.m_wrapped = wrapped;
  } else {
    clearSearchHighlight();
    p_cursor = QTextCursor();
  }

  return result;
}

FindResult FindReplaceHelper::replaceText(const QString &p_text, FindFlags p_flags,
                                          const QString &p_replaceText, int p_start, int p_end) {
  if (m_textEdit->isReadOnly()) {
    return FindResult();
  }
  auto cursor = m_textEdit->textCursor();
  auto result = findTextHelper(QStringList(p_text), p_flags, p_start, p_end, false, cursor);
  if (result.m_totalMatches > 0) {
    Q_ASSERT(!cursor.isNull());
    const auto text =
        (p_flags & FindFlag::RegularExpression)
            ? expandRegularExpressionReplacement(
                  p_replaceText, m_findResultCache.m_regExpMatches.at(result.m_currentMatchIndex))
            : p_replaceText;
    if (m_revealBlockCallback && cursor.block().isValid() && !cursor.block().isVisible()) {
      m_revealBlockCallback(cursor.block());
    }
    cursor.insertText(text);
    m_textEdit->setTextCursor(cursor);
    result.m_totalMatches = 1;
    clearSearchHighlight();
  }
  return result;
}

FindResult FindReplaceHelper::replaceAll(const QString &p_text, FindFlags p_flags,
                                         const QString &p_replaceText, int p_start, int p_end) {
  if (m_textEdit->isReadOnly()) {
    return FindResult();
  }
  clearIncrementalSearchHighlight();

  FindResult result;
  QVector<Replacement> replacements;
  {
    const auto &matches = findAllText(QStringList(p_text), p_flags, p_start, p_end);
    replacements.reserve(matches.size());
    for (int idx = 0; idx < matches.size(); ++idx) {
      const auto text = (p_flags & FindFlag::RegularExpression)
                            ? expandRegularExpressionReplacement(
                                  p_replaceText, m_findResultCache.m_regExpMatches.at(idx))
                            : p_replaceText;
      replacements.append({matches[idx].selectionStart(), matches[idx].selectionEnd(), text});
    }
  }

  if (!replacements.isEmpty()) {
    result.m_totalMatches = replacements.size();
    auto doc = m_textEdit->document();
    QTextCursor finalCursor(doc);
    finalCursor.setPosition(replacements.constLast().m_end);
    QTextCursor cursor(doc);
    cursor.beginEditBlock();
    for (auto it = replacements.crbegin(); it != replacements.crend(); ++it) {
      cursor.setPosition(it->m_start);
      cursor.setPosition(it->m_end, QTextCursor::KeepAnchor);
      cursor.insertText(it->m_text);
    }
    cursor.endEditBlock();
    if (m_revealBlockCallback && finalCursor.block().isValid() &&
        !finalCursor.block().isVisible()) {
      m_revealBlockCallback(finalCursor.block());
    }
    m_textEdit->setTextCursor(finalCursor);
  }

  clearSearchHighlight();
  return result;
}

void FindReplaceHelper::clearIncrementalSearchHighlight() {
  m_extraSelectionMgr->setSelections(m_incrementalSearchExtraSelection, QList<QTextCursor>());
}

void FindReplaceHelper::clearSearchHighlight() {
  m_extraSelectionMgr->setSelections(m_searchExtraSelection, QList<QTextCursor>());
  m_extraSelectionMgr->setSelections(m_searchUnderCursorExtraSelection, QList<QTextCursor>());
}

void FindReplaceHelper::clearCache() { m_findResultCache.clear(); }

const QList<QTextCursor> &FindReplaceHelper::findAllText(const QStringList &p_texts,
                                                         FindFlags p_flags, int p_start,
                                                         int p_end) {
  if (p_texts.isEmpty() || (p_texts.size() == 1 && p_texts[0].isEmpty())) {
    m_findResultCache.clear();
    return m_findResultCache.m_result;
  }

  if (m_findResultCache.matched(p_texts, p_flags, p_start, p_end)) {
    return m_findResultCache.m_result;
  }

  int cnt = 0;
  QList<QTextCursor> results;
  QList<QRegularExpressionMatch> regExpMatches;
  const bool captureMatches = p_texts.size() == 1 && (p_flags & FindFlag::RegularExpression);
  for (const auto &text : p_texts) {
    if (text.isEmpty()) {
      continue;
    }

    ++cnt;
    results.append(m_textEdit->findAllText(text, p_flags, p_start, p_end,
                                           captureMatches ? &regExpMatches : nullptr));
  }

  if (cnt > 1) {
    std::sort(results.begin(), results.end());
  }

  m_findResultCache.update(p_texts, p_flags, p_start, p_end, results, regExpMatches);

  return m_findResultCache.m_result;
}

int FindReplaceHelper::selectCursor(const QList<QTextCursor> &p_cursors, int p_pos,
                                    bool p_skipCurrent, bool p_forward, bool &p_isWrapped) {
  p_isWrapped = false;
  int first = 0;
  int last = p_cursors.size() - 1;
  int lastMatch = -1;

  while (first <= last) {
    int mid = (first + last) / 2;
    const auto &cur = p_cursors[mid];
    if (p_forward) {
      if (cur.selectionStart() < p_pos) {
        first = mid + 1;
      } else if (cur.selectionStart() == p_pos) {
        if (!p_skipCurrent) {
          lastMatch = mid;
        } else if (mid < p_cursors.size() - 1) {
          lastMatch = mid + 1;
        } else {
          lastMatch = 0;
          p_isWrapped = true;
        }
        break;
      } else {
        if (lastMatch == -1 || mid < lastMatch) {
          lastMatch = mid;
        }
        last = mid - 1;
      }
    } else {
      if (cur.selectionStart() > p_pos) {
        last = mid - 1;
      } else if (cur.selectionStart() == p_pos) {
        if (!p_skipCurrent) {
          lastMatch = mid;
        } else if (mid > 0) {
          lastMatch = mid - 1;
        } else {
          lastMatch = p_cursors.size() - 1;
          p_isWrapped = true;
        }
        break;
      } else {
        if (lastMatch == -1 || mid > lastMatch) {
          lastMatch = mid;
        }
        first = mid + 1;
      }
    }
  }

  if (lastMatch == -1) {
    p_isWrapped = true;
    lastMatch = p_forward ? 0 : (p_cursors.size() - 1);
  }

  return lastMatch;
}

void FindReplaceHelper::highlightSearch(const QList<QTextCursor> &p_results, int p_currentIdx) {
  Q_ASSERT(!p_results.isEmpty() && p_currentIdx >= 0);
  m_extraSelectionMgr->setSelections(m_searchExtraSelection, p_results);

  QList<QTextCursor> searchUnderCursor;
  searchUnderCursor << p_results[p_currentIdx];
  m_extraSelectionMgr->setSelections(m_searchUnderCursorExtraSelection, searchUnderCursor);

  const int selStart = p_results[p_currentIdx].selectionStart();
  if (selStart == p_results[p_currentIdx].selectionEnd()) {
    const auto rect = m_textEdit->cursorRect(p_results[p_currentIdx]);
    QToolTip::hideText();
    QToolTip::showText(m_textEdit->viewport()->mapToGlobal(rect.topLeft()),
                       VTextEditTranslate::tr("Zero-length match"), m_textEdit);
  }
}

QString
FindReplaceHelper::expandRegularExpressionReplacement(const QString &p_replaceText,
                                                      const QRegularExpressionMatch &p_match) {
  const int firstEscape = p_replaceText.indexOf(QLatin1Char('\\'));
  if (firstEscape < 0) {
    return p_replaceText;
  }
  QString text;
  text.reserve(p_replaceText.size());
  text.append(p_replaceText.constData(), firstEscape);
  const int captureCount = p_match.regularExpression().captureCount();
  for (int idx = firstEscape; idx < p_replaceText.size(); ++idx) {
    const auto ch = p_replaceText.at(idx);
    if (ch != QLatin1Char('\\') || idx + 1 == p_replaceText.size()) {
      text.append(ch);
      continue;
    }
    const auto escaped = p_replaceText.at(idx + 1);
    if (escaped == QLatin1Char('n')) {
      text.append(QLatin1Char('\n'));
    } else if (escaped == QLatin1Char('t')) {
      text.append(QLatin1Char('\t'));
    } else if (escaped == QLatin1Char('\\')) {
      text.append(QLatin1Char('\\'));
    } else if (escaped >= QLatin1Char('1') && escaped <= QLatin1Char('9')) {
      int capture = escaped.unicode() - '0';
      if (idx + 2 < p_replaceText.size()) {
        const auto second = p_replaceText.at(idx + 2);
        const int twoDigits = capture * 10 + second.unicode() - '0';
        if (second >= QLatin1Char('0') && second <= QLatin1Char('9') && twoDigits <= captureCount) {
          capture = twoDigits;
          ++idx;
        }
      }
      if (capture <= captureCount) {
        text.append(p_match.captured(capture));
      } else {
        text.append(ch);
        text.append(escaped);
      }
    } else {
      text.append(ch);
      text.append(escaped);
    }
    ++idx;
  }
  return text;
}

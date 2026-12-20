#include "texteditinputmode.h"

#include <algorithm>
#include <utility>

#include <QApplication>
#include <QClipboard>
#include <QDebug>
#include <QEvent>
#include <QFutureWatcher>
#include <QPromise>
#include <QRegularExpression>
#include <QScrollBar>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextLayout>
#include <QThreadPool>
#include <QTimer>

#include <inputmode/abstractinputmode.h>
#include <vtextedit/texteditutils.h>
#include <vtextedit/textutils.h>
#include <vtextedit/vtextedit.h>

#define EDITOR_NIY                                                                                 \
  do {                                                                                             \
    qDebug() << __func__ << ": not implemented yet";                                               \
  } while (0)

using namespace vte;

TextEditInputMode::TextEditInputMode(VTextEdit *p_textEdit) : m_textEdit(p_textEdit) {
  Q_ASSERT(m_textEdit);
  // Observe-only filter, used to publish focus signals.
  m_textEdit->installEventFilter(this);
}

bool TextEditInputMode::eventFilter(QObject *p_obj, QEvent *p_event) {
  if (p_obj == m_textEdit) {
    if (p_event->type() == QEvent::FocusIn) {
      emit textEditFocusIn();
    } else if (p_event->type() == QEvent::FocusOut) {
      emit textEditFocusOut();
    }
  }

  // Always observe only.
  return QObject::eventFilter(p_obj, p_event);
}

QTextCursor TextEditInputMode::textCursor() const { return m_textEdit->textCursor(); }

void TextEditInputMode::setCaretStyle(CaretStyle p_style) {
  const bool asBlock = p_style == CaretStyle::Block || p_style == CaretStyle::Half;
  m_textEdit->setDrawCursorAsBlock(asBlock, p_style == CaretStyle::Half);
}

void TextEditInputMode::clearSelection() {
  auto cursor = textCursor();
  if (cursor.hasSelection()) {
    cursor.clearSelection();
    m_textEdit->setTextCursor(cursor);
  }

  m_textEdit->clearOverriddenSelection();
}

void TextEditInputMode::notifyEditorModeChanged(EditorMode p_mode) {
  if (m_mode != p_mode) {
    m_mode = p_mode;

    emit editorModeChanged();
  }
}

void TextEditInputMode::copyToClipboard(const QString &p_text) {
  auto clipboard = QApplication::clipboard();
  clipboard->setText(p_text, QClipboard::Clipboard);
}

// FIXME: Qt Bug: if we insert a new block within edit session, Qt may set
// the vertical scrollbar to 0.
// We do a hack here to restore the vertical scrollbar if in need.
void TextEditInputMode::editStart() {
  if (m_editSessionCount == 0) {
    auto vbar = m_textEdit->verticalScrollBar();
    m_verticalScrollBarValue = vbar ? vbar->value() : 0;
  }
  ++m_editSessionCount;
  if (m_mergeAllEditsEnabled && !m_firstEditSessionInMerge) {
    textCursor().joinPreviousEditBlock();
  } else {
    m_firstEditSessionInMerge = false;
    textCursor().beginEditBlock();
  }
}

void TextEditInputMode::editEnd() {
  --m_editSessionCount;
  Q_ASSERT(m_editSessionCount >= 0);
  textCursor().endEditBlock();

  if (m_editSessionCount == 0) {
    auto vbar = m_textEdit->verticalScrollBar();
    if (vbar && vbar->value() == 0 && m_verticalScrollBarValue != 0) {
      vbar->setValue(m_verticalScrollBarValue);
      m_textEdit->ensureCursorVisible();
    }
  }
}

bool TextEditInputMode::removeLine(int p_line) {
  if (isReadOnly()) {
    return false;
  }
  auto block = document()->findBlockByNumber(p_line);
  if (block.isValid()) {
    TextEditUtils::removeBlock(block);

    // Move it to the right block after removal.
    auto cursor = textCursor();
    // Will be one line above.
    if (cursor.blockNumber() < p_line) {
      cursor.movePosition(QTextCursor::NextBlock);
      m_textEdit->setTextCursor(cursor);
    }
    return true;
  }

  return false;
}

void TextEditInputMode::connectSelectionChanged(std::function<void()> p_slot) {
  connect(m_textEdit, &QTextEdit::selectionChanged, this, p_slot);
}

void TextEditInputMode::connectTextInserted(std::function<void(const KateViI::Range &)> p_slot) {
  connect(document(), &QTextDocument::contentsChange, this,
          [this, p_slot](int p_position, int p_charsRemoved, int p_charsAdded) {
            if (p_charsAdded > 0) {
              KateViI::Range range(toKateViCursor(p_position),
                                   toKateViCursor(p_position + p_charsAdded));
              p_slot(range);
            }
          });
}

void TextEditInputMode::setSelection(int p_startLine, int p_startColumn, int p_endLine,
                                     int p_endColumn) {
  clearSelection();
  auto cursor = textCursor();
  auto startBlock = document()->findBlockByNumber(p_startLine);
  if (startBlock.isValid()) {
    cursor.setPosition(startBlock.position() + p_startColumn);
    auto endBlock = document()->findBlockByNumber(p_endLine);
    if (endBlock.isValid()) {
      cursor.setPosition(endBlock.position() + p_endColumn, QTextCursor::KeepAnchor);
    } else {
      cursor.setPosition(startBlock.position() + startBlock.length(), QTextCursor::KeepAnchor);
    }
  }
  m_textEdit->setTextCursor(cursor);
}

void TextEditInputMode::setSelection(const KateViI::Range &p_range) {
  if (!p_range.isValid()) {
    clearSelection();
    return;
  }

  // For KateVi, we need to make the selection without changing the cursor
  // position.
  auto cursor = textCursor();
  const int pos = cursor.position();
  int startPos = kateViCursorToPosition(p_range.start());
  int endPos = kateViCursorToPosition(p_range.end());

  if (startPos < 0 || endPos < startPos) {
    clearSelection();
    return;
  }
  if (pos == kateViCursorToPosition(moveCharacters(p_range.end(), -1))) {
    if (pos != startPos) {
      cursor.setPosition(startPos);
      cursor.setPosition(pos, QTextCursor::KeepAnchor);
      m_textEdit->setTextCursor(cursor);
    }
  } else if (startPos == pos) {
    cursor.setPosition(endPos);
    cursor.setPosition(startPos, QTextCursor::KeepAnchor);
    m_textEdit->setTextCursor(cursor);
  } else {
    // Need to check which end does the cursor locate at.
    int cline = cursor.block().blockNumber();
    if (p_range.onSingleLine() || cline == p_range.end().line()) {
      cursor.setPosition(startPos);
      cursor.setPosition(endPos, QTextCursor::KeepAnchor);
    } else {
      cursor.setPosition(endPos);
      cursor.setPosition(startPos, QTextCursor::KeepAnchor);
    }
    m_textEdit->setTextCursor(cursor);
  }

  // Set the overridden selection.
  m_textEdit->setOverriddenSelection(startPos, endPos);
}

void TextEditInputMode::setBlockSelection(bool p_enabled) {
  EDITOR_NIY;
  Q_ASSERT(!p_enabled);
}

int TextEditInputMode::lineLength(int p_line) const {
  auto block = document()->findBlockByNumber(p_line);
  return block.length() - 1;
}

KateViI::Cursor TextEditInputMode::cursorPosition() const {
  auto cursor = textCursor();
  return KateViI::Cursor(cursor.block().blockNumber(), cursor.positionInBlock());
}

KateViI::Cursor TextEditInputMode::markPosition(const QTextCursor &p_cursor) const {
  return !p_cursor.isNull() && p_cursor.document() == document() ? toKateViCursor(p_cursor)
                                                                 : KateViI::Cursor::invalid();
}

KateViI::Cursor TextEditInputMode::moveCharacters(const KateViI::Cursor &p_cursor,
                                                  int p_count) const {
  const auto block = document()->findBlockByNumber(p_cursor.line());
  if (!p_cursor.isValid() || !block.isValid()) {
    return p_cursor;
  }
  const int length = block.length() - 1;
  // Use Qt's existing layout boundaries when available. Unlaid-out blocks and projected
  // cells must not depend on whether their text has been painted yet.
  if (!m_textEdit->isCursorProjectionEnabled() || p_count == 0) {
    const auto *layout = block.layout();
    if (!layout || !layout->lineCount()) {
      return KateViI::KateViEditorInterface::moveCharacters(p_cursor, p_count);
    }
    int column = qMin(p_cursor.column(), length);
    if (p_count == 0 && !layout->isValidCursorPosition(column)) {
      column = layout->previousCursorPosition(column);
    }
    while (p_count > 0 && column < length) {
      column = layout->nextCursorPosition(column);
      --p_count;
    }
    while (p_count < 0 && column > 0) {
      column = layout->previousCursorPosition(column);
      ++p_count;
    }
    return {p_cursor.line(), column};
  }
  QTextCursor cursor(block);
  cursor.setPosition(block.position() + qBound(0, p_cursor.column(), length));
  const int count = qAbs(qBound(-length, p_count, length));
  const auto operation = p_count < 0 ? QTextCursor::PreviousCharacter : QTextCursor::NextCharacter;
  for (int step = 0; step < qMax(1, count); ++step) {
    const int previousPosition = cursor.position();
    if (!m_textEdit->moveCursorInProjection(cursor, operation, QTextCursor::MoveAnchor,
                                            count == 0 ? 0 : 1)) {
      return KateViI::KateViEditorInterface::moveCharacters(p_cursor, p_count);
    }
    const int position = qBound(block.position(), cursor.position(), block.position() + length);
    if (position != cursor.position()) {
      cursor.setPosition(position);
      m_textEdit->moveCursorInProjection(cursor, operation, QTextCursor::MoveAnchor, 0);
      break;
    }
    if (cursor.position() == previousPosition) {
      break;
    }
  }
  return toKateViCursor(cursor);
}

int TextEditInputMode::lines() const { return document()->blockCount(); }

void TextEditInputMode::removeSelection() { clearSelection(); }

KateViI::Range TextEditInputMode::selectionRange() const {
  if (m_textEdit->hasSelection()) {
    const auto &selection = m_textEdit->getSelection();
    return KateViI::Range(toKateViCursor(selection.start()), toKateViCursor(selection.end()));
  }

  return KateViI::Range::invalid();
}

static FindFlags searchFlags(KateViI::SearchOptions p_options) {
  FindFlags flags = FindFlag::None;
  if (p_options & KateViI::Regex) {
    flags |= FindFlag::RegularExpression;
  }
  if (!(p_options & KateViI::CaseInsensitive)) {
    flags |= FindFlag::CaseSensitive;
  }
  if (p_options & KateViI::WholeWords) {
    flags |= FindFlag::WholeWordOnly;
  }
  return flags;
}

QPair<int, int> TextEditInputMode::searchOffsets(QString p_content, int p_origin,
                                                 const QString &p_pattern,
                                                 KateViI::SearchOptions p_options, int p_count,
                                                 bool &p_wrapped) {
  p_wrapped = false;
  if (p_origin < 0 || p_origin > p_content.size() || p_count < 1) {
    return {-1, -1};
  }
  const auto flags = searchFlags(p_options);

  const bool backwards = p_options & KateViI::Backwards;
  QPair<int, int> result{-1, -1};
  qint64 total = 0;
  qint64 prefix = 0;
  // Start at zero even for forward searches: starting the regex at the origin can
  // change the non-overlapping match sequence. Compare starts, not match ends.
  const auto visit = [&](const QRegularExpressionMatch &p_match) {
    const int start = p_match.capturedStart();
    if (backwards ? start < p_origin : start <= p_origin) {
      ++prefix;
    } else if (backwards && prefix >= p_count) {
      // Enough matches before the origin; the suffix cannot affect the answer.
      return false;
    }
    ++total;
    const bool found = !backwards && total - prefix == p_count;
    // A single step needs only the first (forward wrap) or latest (backward) match.
    if (found || (p_count == 1 && (backwards || total == 1))) {
      result = {start, p_match.capturedEnd()};
    }
    return !found;
  };
  TextUtils::forEachSearchMatch(p_count == 1 ? std::move(p_content) : p_content, p_pattern, flags,
                                0, -1, visit);
  p_wrapped = total > 0 && (backwards ? prefix : total - prefix) < p_count;
  if (result.first >= 0 || total == 0) {
    return result;
  }

  // Revisit just the required ordinal instead of buffering matches or looping per wrap.
  auto index =
      backwards ? (prefix + total - p_count % total) % total : (prefix + p_count - 1) % total;
  TextUtils::forEachSearchMatch(std::move(p_content), p_pattern, flags, 0, -1,
                                [&](const QRegularExpressionMatch &p_match) {
                                  if (index-- > 0) {
                                    return true;
                                  }
                                  result = {p_match.capturedStart(), p_match.capturedEnd()};
                                  return false;
                                });
  return result;
}

KateViI::Range TextEditInputMode::searchText(const KateViI::Cursor &p_origin,
                                             const QString &p_pattern,
                                             KateViI::SearchOptions p_options, int p_count,
                                             bool &p_wrapped) const {
  const auto block = document()->findBlockByNumber(p_origin.line());
  if (!block.isValid() || !p_origin.isValid() || p_origin.column() >= block.length()) {
    return KateViI::Range::invalid();
  }
  const auto [start, end] =
      searchOffsets(document()->toRawText(), block.position() + p_origin.column(), p_pattern,
                    p_options, p_count, p_wrapped);
  return start < 0 ? KateViI::Range::invalid()
                   : KateViI::Range(toKateViCursor(start), toKateViCursor(end));
}

TextEditInputMode::SearchSnapshot TextEditInputMode::searchSnapshot() const {
  return {document()->toRawText(), 0, {}};
}

QPair<int, int> TextEditInputMode::searchPositions(const KateViI::Range &p_range) const {
  return {kateViCursorToPosition(p_range.start()), kateViCursorToPosition(p_range.end())};
}

// The motion and its primary decoration are synchronous. Only the optional all-match
// pass runs on a worker. The worker never accesses an editor, document or command bar.
class TextEditInputMode::SearchHighlights : public QObject {
  using Span = QPair<int, int>;
  using Matches = QList<Span>;
  struct Query {
    QString pattern;
    FindFlags flags;
    int buffer = -1;
    QTextCursor anchor;
    std::function<void(int, int)> report;
    Span current{-1, -1};
  };
  struct Preview {
    Query query;
    Matches matches;
    int revision = -1;
  };

public:
  explicit SearchHighlights(TextEditInputMode *p_owner) : QObject(p_owner), m_owner(p_owner) {
    m_timer.setSingleShot(true);
    m_timer.setInterval(80);
    connect(&m_timer, &QTimer::timeout, this, &SearchHighlights::scan);
    connect(p_owner->m_textEdit, &VTextEdit::documentAboutToChange, this, [this]() {
      clear();
      m_saved = {};
    });
    // VTextEdit reconnects this signal when its backing document changes.
    connect(p_owner->m_textEdit, &VTextEdit::contentsChanged, this, [this]() {
      if (!m_query.pattern.isEmpty()) {
        invalidate();
        m_timer.start();
      }
    });
    connect(p_owner->m_textEdit, &QTextEdit::cursorPositionChanged, this, [this]() {
      if (!m_query.pattern.isEmpty() && (m_query.buffer != m_owner->searchBuffer() ||
                                         m_query.anchor.document() != m_owner->document())) {
        clear();
        m_saved = {};
      }
    });
  }

  ~SearchHighlights() override {
    if (m_pending) {
      m_pending->cancel();
    }
  }

  void save() {
    // The list is implicitly shared, so Escape can restore a completed pass without
    // copying every match, scanning again, or blinking off for the debounce interval.
    m_saved = {m_query, m_matches, m_owner->document()->revision()};
  }

  void finish(bool p_accepted) {
    auto saved = std::exchange(m_saved, Preview{});
    if (p_accepted) {
      return;
    }
    clear();
    if (saved.query.pattern.isEmpty() || saved.query.buffer != m_owner->searchBuffer() ||
        saved.query.anchor.document() != m_owner->document()) {
      return;
    }
    m_query = std::move(saved.query);
    if (saved.revision == m_owner->document()->revision()) {
      m_matches = std::move(saved.matches);
      m_owner->m_textEdit->setViSearchMatches(m_query.current, m_matches);
      if (!m_matches.isEmpty()) {
        m_revision = saved.revision;
        return;
      }
    }
    m_timer.start();
  }

  void clear() {
    invalidate();
    m_query = {};
  }

  void show(const QString &p_pattern, FindFlags p_flags, Span p_span,
            std::function<void(int, int)> p_report) {
    const int buffer = m_owner->searchBuffer();
    auto *doc = m_owner->document();
    if (buffer < 0 || p_span.first < 0 || p_span.second < p_span.first ||
        p_span.second >= doc->characterCount()) {
      clear();
      return;
    }
    const bool reuse = m_query.pattern == p_pattern && m_query.flags == p_flags &&
                       m_query.buffer == buffer && m_query.anchor.document() == doc &&
                       m_revision == doc->revision();
    if (!reuse) {
      invalidate();
    }
    m_query = {p_pattern, p_flags, buffer, QTextCursor(doc), std::move(p_report), p_span};
    m_query.anchor.setPosition(p_span.first);
    if (reuse && !m_matches.isEmpty()) {
      publish();
      return;
    }
    m_owner->m_textEdit->setViSearchMatches(p_span, {});
    if (!m_pending) {
      m_timer.start();
    }
  }

private:
  void invalidate() {
    m_timer.stop();
    if (m_pending) {
      m_pending->cancel();
      m_pending->deleteLater();
      m_pending = nullptr;
    }
    m_matches.clear();
    m_query.current = {-1, -1};
    m_revision = -1;
    m_owner->m_textEdit->setViSearchMatches({-1, -1}, {});
    if (m_query.report) {
      m_query.report(0, 0);
    }
  }

  void publish() {
    const auto it =
        std::lower_bound(m_matches.cbegin(), m_matches.cend(), m_query.anchor.position(),
                         [](const Span &span, int pos) { return span.first < pos; });
    const bool found = it != m_matches.cend() && it->first == m_query.anchor.position();
    m_query.current = found ? *it : Span{-1, -1};
    m_owner->m_textEdit->setViSearchMatches(m_query.current, m_matches);
    m_query.report(found ? int(it - m_matches.cbegin()) + 1 : 0, m_matches.size());
  }

  void scan() {
    auto *doc = m_owner->document();
    if (m_query.anchor.document() != doc || m_query.buffer != m_owner->searchBuffer()) {
      clear();
      return;
    }
    m_revision = doc->revision();
    auto *watcher = new QFutureWatcher<Matches>(this);
    m_pending = watcher;
    connect(watcher, &QFutureWatcher<Matches>::finished, this, [this, watcher]() {
      watcher->deleteLater();
      // The watcher is the generation token. Never publish an older snapshot even
      // when the user typed a new query and then returned to the original pattern.
      if (m_pending != watcher) {
        return;
      }
      m_pending = nullptr;
      if (m_query.anchor.document() != m_owner->document() ||
          m_query.buffer != m_owner->searchBuffer()) {
        clear();
        return;
      }
      if (m_revision != m_owner->document()->revision()) {
        m_timer.start();
        return;
      }
      m_matches = watcher->future().takeResult();
      publish();
    });
    QPromise<Matches> promise;
    promise.start();
    watcher->setFuture(promise.future());
    QThreadPool::globalInstance()->start(
        [promise = std::move(promise), snapshot = m_owner->searchSnapshot(),
         pattern = m_query.pattern, flags = m_query.flags]() mutable {
          Matches matches;
          int skipped = 0;
          if (!promise.isCanceled()) {
            TextUtils::forEachSearchMatch(std::move(snapshot.text), pattern, flags, 0, -1,
                                          [&](const QRegularExpressionMatch &match) {
                                            if (promise.isCanceled()) {
                                              return false;
                                            }
                                            const int start = match.capturedStart();
                                            const int end = match.capturedEnd();
                                            while (skipped < snapshot.previews.size() &&
                                                   snapshot.previews.at(skipped) <= start) {
                                              ++skipped;
                                            }
                                            const int first = snapshot.first + start + skipped;
                                            while (skipped < snapshot.previews.size() &&
                                                   snapshot.previews.at(skipped) < end) {
                                              ++skipped;
                                            }
                                            matches.append({first, snapshot.first + end + skipped});
                                            return true;
                                          });
            promise.addResult(std::move(matches));
          }
          promise.finish();
        });
  }

  TextEditInputMode *m_owner;
  QTimer m_timer;
  QFutureWatcher<Matches> *m_pending = nullptr;
  int m_revision = -1;
  Query m_query;
  Preview m_saved;
  Matches m_matches;
};

void TextEditInputMode::beginSearchPreview() {
  if (m_highlights) {
    m_highlights->save();
  }
}

void TextEditInputMode::endSearchPreview(bool p_accepted) {
  if (m_highlights) {
    m_highlights->finish(p_accepted);
  }
}

void TextEditInputMode::clearSearchHighlights() {
  if (m_highlights) {
    m_highlights->clear();
  }
}

void TextEditInputMode::setSearchHighlights(const QString &p_pattern,
                                            KateViI::SearchOptions p_options,
                                            const KateViI::Range &p_current,
                                            std::function<void(int, int)> p_report) {
  if (!m_highlights) {
    m_highlights = new SearchHighlights(this);
  }
  m_highlights->show(p_pattern, searchFlags(p_options), searchPositions(p_current),
                     std::move(p_report));
}

KateViI::Cursor TextEditInputMode::documentEnd() const {
  auto block = document()->lastBlock();
  return KateViI::Cursor(block.blockNumber(), block.length() - 1);
}

void TextEditInputMode::setUndoMergeAllEdits(bool p_merge) {
  if (m_mergeAllEditsEnabled != p_merge) {
    m_mergeAllEditsEnabled = p_merge;
    if (m_mergeAllEditsEnabled) {
      m_firstEditSessionInMerge = true;
    }
  }
}

bool TextEditInputMode::isUndoMergeAllEditsEnabled() const { return m_mergeAllEditsEnabled; }

void TextEditInputMode::notifyViewModeChanged(KateViI::ViewMode p_mode) {
  notifyEditorModeChanged(static_cast<EditorMode>(p_mode));
  m_textEdit->normalizeCursorInProjection();
}

KateViI::ViewMode TextEditInputMode::viewMode() const {
  auto mode = m_textEdit->getInputMode();
  if (!mode) {
    // The input mode is not installed yet (during its construction).
    return static_cast<KateViI::ViewMode>(m_mode);
  }
  return static_cast<KateViI::ViewMode>(mode->editorMode());
}

void TextEditInputMode::cursorPrevChar(bool p_selection) {
  auto cursor = textCursor();
  const auto block = cursor.block();
  const auto mode = p_selection ? QTextCursor::KeepAnchor : QTextCursor::MoveAnchor;
  if (!m_textEdit->moveCursorInProjection(cursor, QTextCursor::PreviousCharacter, mode)) {
    cursor.movePosition(QTextCursor::PreviousCharacter, mode);
  } else if (cursor.position() < block.position()) {
    // Insert exit must not cross a line merely because its first visible character
    // follows hidden source characters.
    cursor.setPosition(block.position(), mode);
    m_textEdit->moveCursorInProjection(cursor, QTextCursor::NextCharacter, mode, 0);
  }
  m_textEdit->setTextCursor(cursor);
  m_textEdit->normalizeCursorInProjection();
}

void TextEditInputMode::update() { m_textEdit->update(); }

QString TextEditInputMode::currentTextLine() const {
  auto cursor = textCursor();
  return cursor.block().text();
}

QString TextEditInputMode::line(int p_line) const {
  auto block = document()->findBlockByNumber(p_line);
  return block.text();
}

QTextDocument *TextEditInputMode::document() const { return m_textEdit->document(); }

void TextEditInputMode::updateCursor(int p_line, int p_column) {
  auto block = document()->findBlockByNumber(p_line);
  Q_ASSERT(block.isValid() && block.isVisible());
  if (block.isValid()) {
    if (p_column >= block.length()) {
      p_column = block.length() - 1;
    }
    auto cursor = m_textEdit->textCursor();
    cursor.setPosition(block.position() + p_column);
    m_textEdit->setTextCursor(cursor);
    // KateVi may just have clamped EOL to a raw source column inside hidden markers.
    m_textEdit->normalizeCursorInProjection();
  }
}

int TextEditInputMode::toVirtualColumn(int p_line, int p_column, int p_tabWidth) const {
  if (p_column < 0) {
    return 0;
  }

  auto block = document()->findBlockByNumber(p_line);
  if (!block.isValid()) {
    return 0;
  }
  const auto text = block.text();

  int x = 0;
  const int zmax = qMin(p_column, text.length());
  const QChar *unicode = text.unicode();
  for (int z = 0; z < zmax; ++z) {
    if (unicode[z] == QLatin1Char('\t')) {
      x += p_tabWidth - (x % p_tabWidth);
    } else {
      x++;
    }
  }

  return x + p_column - zmax;
}

int TextEditInputMode::fromVirtualColumn(int p_line, int p_virtualColumn, int p_tabWidth) const {
  if (p_virtualColumn < 0) {
    return 0;
  }

  auto block = document()->findBlockByNumber(p_line);
  if (!block.isValid()) {
    return 0;
  }
  const auto text = block.text();

  const int zmax = qMin(text.length(), p_virtualColumn);
  const QChar *unicode = text.unicode();
  int x = 0;
  int z = 0;
  for (; z < zmax; ++z) {
    int diff = 1;
    if (unicode[z] == QLatin1Char('\t')) {
      diff = p_tabWidth - (x % p_tabWidth);
    }

    if (x + diff > p_virtualColumn) {
      break;
    }
    x += diff;
  }

  return z + qMax(p_virtualColumn - x, 0);
}

int TextEditInputMode::endLine() const {
  return TextEditUtils::lastVisibleBlock(m_textEdit).blockNumber();
}

int TextEditInputMode::linesDisplayed() {
  auto fb = TextEditUtils::firstVisibleBlock(m_textEdit);
  auto lb = TextEditUtils::lastVisibleBlock(m_textEdit);
  return lb.blockNumber() - fb.blockNumber() + 1;
}

KateViI::Cursor TextEditInputMode::goVisualLineUpDownDry(int p_lines, bool &p_succeed) {
  p_succeed = true;
  if (p_lines == 0) {
    return cursorPosition();
  }

  auto cursor = textCursor();
  p_succeed = cursor.movePosition(p_lines > 0 ? QTextCursor::Down : QTextCursor::Up,
                                  QTextCursor::MoveAnchor, qAbs(p_lines));
  return toKateViCursor(cursor);
}

KateViI::Cursor TextEditInputMode::toKateViCursor(const QTextCursor &p_cursor) const {
  return KateViI::Cursor(p_cursor.block().blockNumber(), p_cursor.positionInBlock());
}

KateViI::Cursor TextEditInputMode::toKateViCursor(int p_position) const {
  auto block = document()->findBlock(p_position);
  if (!block.isValid()) {
    return KateViI::Cursor::invalid();
  }

  return KateViI::Cursor(block.blockNumber(), p_position - block.position());
}

QChar TextEditInputMode::characterAt(const KateViI::Cursor &p_cursor) const {
  auto block = document()->findBlockByNumber(p_cursor.line());
  if (block.isValid()) {
    if (p_cursor.column() >= 0 && p_cursor.column() < block.length() - 1) {
      return block.text().at(p_cursor.column());
    }
  }

  return QChar();
}

int TextEditInputMode::lineToVisibleLine(int p_line) const { return p_line; }

int TextEditInputMode::visibleLineToLine(int p_line) const { return p_line; }

bool TextEditInputMode::removeText(const KateViI::Range &p_range, bool p_blockWise) {
  if (isReadOnly()) {
    return false;
  }

  auto doc = document();
  const int lastLine = doc->blockCount() - 1;
  if (p_range.start().line() > lastLine) {
    return false;
  }

  editStart();

  if (!p_blockWise) {
    auto cursor = kateViRangeToTextCursor(p_range);
    if (cursor.hasSelection()) {
      int start = cursor.selectionStart();
      int end = cursor.selectionEnd();
      if (m_textEdit->expandSelectionInProjection(start, end)) {
        cursor.setPosition(start);
        cursor.setPosition(end, QTextCursor::KeepAnchor);
      }
      if (!m_textEdit->replaceTextInProjection(cursor, {})) {
        cursor.removeSelectedText();
      }
      m_textEdit->setTextCursor(cursor);
    }
  } else {
    EDITOR_NIY;
  }

  editEnd();
  return true;
}

int TextEditInputMode::kateViCursorToPosition(const KateViI::Cursor &p_cursor) const {
  if (!p_cursor.isValid()) {
    return -1;
  }

  auto doc = document();
  auto block = doc->findBlockByNumber(p_cursor.line());
  if (block.isValid()) {
    // TODO: Do we need to minus 1 here? If minus 1, setSelection() will break
    // since we may select the end of the block.
    int col = qMin(block.length(), p_cursor.column());
    return qMin(block.position() + col, doc->characterCount() - 1);
  }

  return -1;
}

QTextCursor TextEditInputMode::kateViCursorToTextCursor(const KateViI::Cursor &p_cursor) const {
  int pos = kateViCursorToPosition(p_cursor);
  if (pos == -1) {
    return QTextCursor();
  } else {
    auto cursor = textCursor();
    cursor.setPosition(pos);
    return cursor;
  }
}

QTextCursor TextEditInputMode::kateViRangeToTextCursor(const KateViI::Range &p_range) const {
  auto cursor = textCursor();
  cursor.clearSelection();
  if (p_range.isValid()) {
    auto startPos = kateViCursorToPosition(p_range.start());
    auto endPos = kateViCursorToPosition(p_range.end());
    if (startPos > -1 && endPos > -1) {
      cursor.setPosition(startPos);
      cursor.setPosition(endPos, QTextCursor::KeepAnchor);
    }
  }
  return cursor;
}

QStringList TextEditInputMode::textLines(const KateViI::Range &p_range, bool p_blockWise) const {
  QStringList ret;

  if (!p_range.isValid()) {
    return ret;
  }

  if (p_blockWise && (p_range.start().column() > p_range.end().column())) {
    return ret;
  }

  if (p_range.onSingleLine()) {
    auto text = line(p_range.start().line());
    ret << text.mid(p_range.start().column(), p_range.columnWidth());
  } else {
    const int endLine = qMin(p_range.end().line(), lines() - 1);
    for (int i = p_range.start().line(); i <= endLine; ++i) {
      auto text = line(i);
      if (!p_blockWise) {
        if (i == p_range.start().line()) {
          text = text.mid(p_range.start().column());
        } else if (i == p_range.end().line()) {
          text = text.mid(0, p_range.end().column());
        }
        ret << text;
      } else {
        EDITOR_NIY;
      }
    }
  }

  return ret;
}

QString TextEditInputMode::getText(const KateViI::Range &p_range, bool p_blockWise) const {
  if (!p_range.isValid()) {
    return QString();
  }

  if (p_blockWise) {
    EDITOR_NIY;
    return QString();
  } else {
    auto cursor = kateViRangeToTextCursor(p_range);
    if (cursor.hasSelection()) {
      int start = cursor.selectionStart();
      int end = cursor.selectionEnd();
      if (m_textEdit->expandSelectionInProjection(start, end)) {
        cursor.setPosition(start);
        cursor.setPosition(end, QTextCursor::KeepAnchor);
      }
    }
    auto text = cursor.selectedText();
    text.replace(QChar::ParagraphSeparator, QLatin1Char('\n'));
    return text;
  }
}

int TextEditInputMode::firstChar(int p_line) const {
  auto text = line(p_line);
  return TextUtils::firstNonSpace(text);
}

void TextEditInputMode::joinLines(uint p_first, uint p_last, bool p_trimSpace) {
  if (isReadOnly() || p_first >= p_last) {
    return;
  }

  auto doc = document();
  if (p_last >= (uint)doc->blockCount()) {
    p_last = doc->blockCount() - 1;
    if (p_first >= p_last) {
      return;
    }
  }

  editStart();

  auto block = doc->findBlockByNumber(p_first);
  Q_ASSERT(block.isValid());
  auto text = block.text();

  block = block.next();
  while ((uint)block.blockNumber() <= p_last) {
    Q_ASSERT(block.isValid());
    auto blockText = block.text();
    if (p_trimSpace) {
      // Skip empty or all-space block.
      if (!blockText.trimmed().isEmpty()) {
        // Check if there exists space at the end of last block.
        if (!text.isEmpty() && !text.back().isSpace()) {
          text += QLatin1Char(' ');
        }

        // Remove the indentation space.
        int idx = TextUtils::firstNonSpace(blockText);
        text += blockText.mid(idx);
      } else if (block.blockNumber() == static_cast<int>(p_last)) {
        // If the last block is empty, we need to add additional space at the
        // end.
        if (!text.isEmpty() && !text.back().isSpace()) {
          text += QLatin1Char(' ');
        }
        break;
      }
    } else {
      text += blockText;
    }

    block = block.next();
  }

  auto cursor = textCursor();
  cursor.setPosition(doc->findBlockByNumber(p_first).position());

  auto lastBlock = doc->findBlockByNumber(p_last);
  cursor.setPosition(lastBlock.position() + lastBlock.length() - 1, QTextCursor::KeepAnchor);

  cursor.insertText(text);
  m_textEdit->setTextCursor(cursor);

  editEnd();
}

int TextEditInputMode::undoCount() const { return document()->isUndoAvailable() ? 1 : 0; }

void TextEditInputMode::undo() {
  if (!isReadOnly()) {
    m_textEdit->undo();
  }
}

int TextEditInputMode::redoCount() const { return document()->isRedoAvailable() ? 1 : 0; }

void TextEditInputMode::redo() {
  if (!isReadOnly()) {
    m_textEdit->redo();
  }
}

int TextEditInputMode::lastLine() const { return lines() - 1; }

bool TextEditInputMode::replaceText(const KateViI::Range &p_range, const QString &p_text,
                                    bool p_blockWise) {
  if (isReadOnly()) {
    return false;
  }
  if (p_blockWise) {
    EDITOR_NIY;
  } else {
    auto cursor = kateViRangeToTextCursor(p_range);
    if (cursor.hasSelection()) {
      if (!m_textEdit->replaceTextInProjection(cursor, p_text)) {
        cursor.insertText(p_text);
      }
      m_textEdit->setTextCursor(cursor);
      return true;
    }
  }
  return false;
}

bool TextEditInputMode::replaceSourceText(const KateViI::Range &p_range, const QString &p_text) {
  if (isReadOnly() || !p_range.isValid()) {
    return false;
  }
  if (p_range.start() == p_range.end()) {
    return insertText(p_range.start(), p_text, false);
  }
  auto cursor = kateViRangeToTextCursor(p_range);
  if (!cursor.hasSelection()) {
    return false;
  }
  cursor.insertText(p_text);
  m_textEdit->setTextCursor(cursor);
  return true;
}

bool TextEditInputMode::selection() const { return m_textEdit->hasSelection(); }

bool TextEditInputMode::insertText(const KateViI::Cursor &p_position, const QString &p_text,
                                   bool p_blockWise) {
  if (isReadOnly()) {
    return false;
  }

  if (p_text.isEmpty()) {
    return true;
  }

  if (p_blockWise) {
    EDITOR_NIY;
  } else {
    auto cursor = kateViCursorToTextCursor(p_position);
    if (cursor.isNull()) {
      return false;
    }

    cursor.insertText(p_text);
    m_textEdit->setTextCursor(cursor);
  }

  return true;
}

void TextEditInputMode::connectMarkChanged(
    std::function<void(KateViI::KateViEditorInterface *p_editorInterface, KateViI::Mark p_mark,
                       KateViI::MarkInterface::MarkChangeAction p_action)>
        p_slot) {
  EDITOR_NIY;
}

void TextEditInputMode::removeMark(int line, uint markType) { EDITOR_NIY; }

void TextEditInputMode::indent(const KateViI::Range &p_range, int p_changes) {
  if (isReadOnly()) {
    return;
  }
  bool isIndent = p_changes > 0;
  if (!isIndent) {
    p_changes = -p_changes;
  }

  // Check if we need to indent the end line by column.
  int lineCnt = p_range.end().line() - p_range.start().line();
  if (p_range.end().column() > 0) {
    ++lineCnt;
  }
  auto startBlock = document()->findBlockByNumber(p_range.start().line());
  TextEditUtils::indentBlocks(!m_textEdit->isTabExpanded(), m_textEdit->getTabStopWidthInSpaces(),
                              startBlock, lineCnt, isIndent, p_changes);
}

void TextEditInputMode::pageDown(bool p_half) {
  const int blockStep = p_half ? blockCountOfOnePageStep() / 2 : blockCountOfOnePageStep();
  auto cursor = textCursor();
  int block = cursor.block().blockNumber();
  block = qMin(block + blockStep, document()->blockCount() - 1);
  cursor.setPosition(document()->findBlockByNumber(block).position());
  m_textEdit->setTextCursor(cursor);
}

void TextEditInputMode::pageUp(bool p_half) {
  const int blockStep = p_half ? blockCountOfOnePageStep() / 2 : blockCountOfOnePageStep();
  auto cursor = textCursor();
  int block = cursor.block().blockNumber();
  block = qMax(block - blockStep, 0);
  cursor.setPosition(document()->findBlockByNumber(block).position());
  m_textEdit->setTextCursor(cursor);
}

int TextEditInputMode::blockCountOfOnePageStep() const {
  int lineCount = document()->blockCount();
  auto bar = m_textEdit->verticalScrollBar();
  int steps = (bar->maximum() - bar->minimum() + bar->pageStep());
  return steps > 0 ? int(qint64(lineCount) * bar->pageStep() / steps) : 0;
}

void TextEditInputMode::scrollInPage(const KateViI::Cursor &p_pos, KateViI::PagePosition p_dest) {
  TextEditUtils::PagePosition pp = TextEditUtils::PagePosition::Top;
  switch (p_dest) {
  case KateViI::PagePosition::Top:
    pp = TextEditUtils::PagePosition::Top;
    break;

  case KateViI::PagePosition::Center:
    pp = TextEditUtils::PagePosition::Center;
    break;

  case KateViI::PagePosition::Bottom:
    pp = TextEditUtils::PagePosition::Bottom;
    break;
  }

  TextEditUtils::scrollBlockInPage(m_textEdit, p_pos.line(), pp);
}

void TextEditInputMode::align(const KateViI::Range &p_range) {
  if (isReadOnly()) {
    return;
  }
  auto startBlock = document()->findBlockByNumber(p_range.start().line());
  int lineCnt = p_range.end().line() - p_range.start().line() + 1;
  TextEditUtils::align(startBlock, lineCnt);
}

void TextEditInputMode::align() {
  const int line = cursorPosition().line();
  KateViI::Range alignRange(KateViI::Cursor(line, 0), KateViI::Cursor(line, 0));
  if (selection()) {
    alignRange = selectionRange();
  }

  align(alignRange);
}

void TextEditInputMode::clearOverriddenSelection() { m_textEdit->clearOverriddenSelection(); }

void TextEditInputMode::backspace() {
  if (isReadOnly()) {
    return;
  }
  // Let Qt handle the Key_Backspace event (for auto bracket).
  // We don't see the need to handle it by ourselves.
  Q_ASSERT(false);

  editStart();

  auto cursor = textCursor();
  cursor.deletePreviousChar();
  m_textEdit->setTextCursor(cursor);

  editEnd();
}

void TextEditInputMode::abortCompletion() {}

void TextEditInputMode::newLine(KateViI::NewLineIndent p_indent,
                                KateViI::NewLinePosition p_position) {
  if (isReadOnly()) {
    return;
  }
  editStart();

  const auto placement = p_position == KateViI::NewLinePosition::Above
                             ? VTextEdit::BlockInsertion::Above
                             : VTextEdit::BlockInsertion::Below;
  m_textEdit->openLine(placement, p_indent == KateViI::NewLineIndent::Indent);

  editEnd();
}

bool TextEditInputMode::setCursorPosition(KateViI::Cursor p_position) {
  auto block = document()->findBlockByNumber(p_position.line());
  if (block.isValid()) {
    updateCursor(p_position.line(), p_position.column());
    return true;
  }
  return false;
}

bool TextEditInputMode::insertLine(int p_line, const QString &p_str) {
  if (isReadOnly()) {
    return false;
  }

  const int blockCount = lines();
  if (p_line < 0 || p_line > blockCount) {
    return false;
  }

  editStart();

  auto cursor = textCursor();
  if (blockCount == p_line) {
    // Insert a new line after the last line.
    cursor.movePosition(QTextCursor::End);
  } else {
    auto block = document()->findBlockByNumber(p_line);
    Q_ASSERT(block.isValid());
    cursor.setPosition(block.position());
  }

  int pos = cursor.position();
  // After insertBlock(), the cursor is right behind the new block.
  cursor.insertBlock();
  cursor.setPosition(pos);
  cursor.insertText(p_str);
  m_textEdit->setTextCursor(cursor);

  editEnd();

  return true;
}

void TextEditInputMode::setOverwriteMode(bool p_enabled) {
  m_textEdit->setOverwriteMode(p_enabled);
}

QWidget *TextEditInputMode::focusProxy() const { return m_textEdit; }

bool TextEditInputMode::isCompletionActive() const { return false; }

void TextEditInputMode::completionNext(bool p_reversed) { Q_UNUSED(p_reversed); }

// When generating selection items, whether do it reversedly or not.
void TextEditInputMode::userInvokedCompletion(bool p_reversed) { Q_UNUSED(p_reversed); }

void TextEditInputMode::completionExecute() {}

void TextEditInputMode::connectFocusIn(std::function<void()> p_slot) {
  connect(this, &TextEditInputMode::textEditFocusIn, this, p_slot);
}

void TextEditInputMode::connectFocusOut(std::function<void()> p_slot) {
  connect(this, &TextEditInputMode::textEditFocusOut, this, p_slot);
}

QString TextEditInputMode::wordAt(const KateViI::Cursor &cursor) const {
  if (!cursor.isValid() || cursor.line() >= lines()) {
    return {};
  }
  // Consult the logical line, not the backing document (a table cell may be projected).
  const auto text = line(cursor.line());
  static const QRegularExpression word(QStringLiteral("[\\p{L}\\p{M}\\p{N}_]+"));
  auto matches = word.globalMatch(text);
  while (matches.hasNext()) {
    const auto match = matches.next();
    if (match.capturedStart() > cursor.column()) {
      break;
    }
    if (match.capturedEnd() > cursor.column()) {
      return match.captured();
    }
  }
  return {};
}

bool TextEditInputMode::isReadOnly() const { return m_textEdit->isReadOnly(); }

void TextEditInputMode::connectMouseReleased(std::function<void(QMouseEvent *)> p_slot) {
  connect(m_textEdit, &VTextEdit::mouseReleased, this, p_slot);
}

void TextEditInputMode::scrollUp() {
  QScrollBar *vbar = m_textEdit->verticalScrollBar();
  if (vbar && (vbar->minimum() != vbar->maximum())) {
    vbar->triggerAction(QAbstractSlider::SliderSingleStepAdd);
  }
}

void TextEditInputMode::scrollDown() {
  QScrollBar *vbar = m_textEdit->verticalScrollBar();
  if (vbar && (vbar->minimum() != vbar->maximum())) {
    vbar->triggerAction(QAbstractSlider::SliderSingleStepSub);
  }
}

bool TextEditInputMode::foldAtCursor() { return false; }

bool TextEditInputMode::unfoldAtCursor() { return false; }

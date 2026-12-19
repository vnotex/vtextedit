#include "concealcontroller.h"

#include <vtextedit/markdowneditorconfig.h>
#include <vtextedit/theme.h>
#include <vtextedit/vtextedit.h>

#include <QHelpEvent>
#include <QPointer>
#include <QScrollBar>
#include <QTextBoundaryFinder>
#include <QTextLayout>
#include <QTimer>
#include <QToolTip>

#include <algorithm>
#include <utility>

using namespace vte;

ConcealController::ConcealController(VTextEditor *p_editor, TextDocumentLayout *p_layout)
    : QObject(p_editor), m_edit(p_editor->getTextEdit()), m_doc(p_editor->document()),
      m_layout(p_layout) {
  m_edit->viewport()->installEventFilter(this);
  connect(m_edit, &VTextEdit::cursorMoveRequested, this,
          [this](QTextCursor *p_cursor, QTextCursor::MoveOperation p_operation,
                 QTextCursor::MoveMode p_mode, int p_count, bool *p_handled) {
            if (!*p_handled && !m_applying) {
              *p_handled =
                  m_layout->movePersistentConcealCursor(*p_cursor, p_operation, p_mode, p_count);
            }
          });
  connect(m_edit, &VTextEdit::cursorNormalizationRequested, this,
          [this](QTextCursor *p_cursor, bool p_onCharacter, bool p_preferInside) {
            if (!m_applying) {
              using Affinity = TextDocumentLayout::ConcealCursorAffinity;
              const int position = m_layout->normalizePersistentConcealPosition(
                  p_cursor->position(), p_onCharacter,
                  p_preferInside ? Affinity::PreferInside : Affinity::Preserve);
              if (position != p_cursor->position()) {
                p_cursor->setPosition(position, p_cursor->hasSelection() ? QTextCursor::KeepAnchor
                                                                         : QTextCursor::MoveAnchor);
              }
            }
          });
  connect(m_edit, &VTextEdit::textReplacementRequested, this,
          [this](QTextCursor *p_cursor, const QString &p_text, bool *p_handled) {
            if (!*p_handled) {
              *p_handled = replace(*p_cursor, p_text);
            }
          });
  connect(m_edit, &VTextEdit::selectionExpansionRequested, this, [this](int *p_start, int *p_end) {
    if (!m_applying && p_start && p_end) {
      m_layout->expandConcealSelection(*p_start, *p_end);
    }
  });
  connect(m_layout, &TextDocumentLayout::persistentConcealSourceChanged, this,
          [this](int p_position, int p_removed, int p_added,
                 const QVector<TextDocumentLayout::ConcealCleanup> &p_empty) {
            sourceChanged(p_position, p_removed, p_added, p_empty);
          });
  connect(m_doc, &QTextDocument::undoCommandAdded, this, [this]() { m_newUndoCommand = true; });
  const auto historyCleared = [this]() {
    if (!m_sourceChanged && !m_doc->isUndoAvailable() && !m_doc->isRedoAvailable()) {
      // No owned QTextCursors: it is safe to observe Qt's detached reset registry.
      m_undoSteps = m_redoSteps = 0;
      m_redoAvailable = false;
      m_joinRevision = -1;
    }
  };
  connect(m_doc, &QTextDocument::undoAvailable, this, historyCleared);
  connect(m_doc, &QTextDocument::redoAvailable, this, historyCleared);
  connect(m_doc, &QTextDocument::contentsChanged, this, [this]() { contentsChanged(); });
  connect(m_layout, &TextDocumentLayout::becameIdle, this, [this]() { queueCleanup(); });
  m_edit->installEventFilter(this);
  observeDocument();
}

VMarkdownEditor::SourceEditState ConcealController::sourceEditState() const {
  using State = VMarkdownEditor::SourceEditState;
  if (m_applying)
    return m_applyingJoined ? State::ApplyingJoined : State::ApplyingSeparate;
  return m_queued || !m_pending.isEmpty() ? State::Pending : State::Settled;
}

bool ConcealController::eventFilter(QObject *p_object, QEvent *p_event) {
  if (p_object == m_edit->viewport() && p_event->type() == QEvent::ToolTip) {
    const auto helpEvent = static_cast<QHelpEvent *>(p_event);
    auto viewport = m_edit->viewport();
    const auto horizontalBar = m_edit->horizontalScrollBar();
    const QPoint scroll(m_edit->isRightToLeft() ? horizontalBar->maximum() - horizontalBar->value()
                                                : horizontalBar->value(),
                        m_edit->verticalScrollBar()->value());
    int start = 0;
    int end = 0;
    QRectF rect;
    if (m_layout->concealedSourceAt(helpEvent->pos() + scroll, start, end, rect)) {
      QTextCursor cursor(m_doc);
      cursor.setPosition(start);
      cursor.setPosition(end, QTextCursor::KeepAnchor);
      rect.translate(-scroll.x(), -scroll.y());
      QToolTip::showText(helpEvent->globalPos(), Qt::convertFromPlainText(cursor.selectedText()),
                         viewport, rect.toAlignedRect());
      return true;
    }
    QToolTip::hideText();
    p_event->ignore();
    return true;
  }
  if (p_event->type() == QEvent::InputMethod) {
    queueCleanup();
  } else if (p_event->type() == QEvent::ReadOnlyChange && p_object == m_edit &&
             m_edit->isReadOnly() && !m_pending.isEmpty()) {
    // An edit queued while writable no longer authorizes a later source change.
    m_pending.clear();
    m_joinRevision = -1;
    notifySourceEditStateChanged();
  }
  return false;
}

void ConcealController::notifySourceEditStateChanged() {
  if (m_stateChangeQueued)
    return;
  m_stateChangeQueued = true;
  QTimer::singleShot(0, this, [this]() {
    m_stateChangeQueued = false;
    emit sourceEditStateChanged();
  });
}

bool ConcealController::replace(QTextCursor &p_cursor, const QString &p_text) {
  if (m_applying || m_edit->isReadOnly() || !p_cursor.hasSelection()) {
    return false;
  }
  QVector<md::ElementRegion> ranges;
  if (!m_layout->persistentConcealRemovalRanges(
          p_cursor.selectionStart(), p_cursor.selectionEnd(), ranges,
          p_text.isEmpty() ? -1 : p_cursor.selectionStart())) {
    return false;
  }
  if (ranges.isEmpty() && p_text.isEmpty()) {
    p_cursor.clearSelection();
    return true;
  }
  const auto original = m_edit->textCursor();
  const bool restoreOutside =
      p_text.isEmpty() && !original.hasSelection() &&
      original.position() == p_cursor.selectionEnd() &&
      m_layout->normalizePersistentConcealPosition(
          original.position(), false, TextDocumentLayout::ConcealCursorAffinity::Skip) ==
          original.position();
  QTextCursor caret(p_cursor);
  caret.setPosition(p_cursor.selectionStart());
  QPointer<ConcealController> guard(this);
  m_applying = true;
  m_applyingJoined = false;
  notifySourceEditStateChanged();
  m_layout->preparePersistentConcealRemoval(
      ranges, p_text.isEmpty() ? -1 : p_cursor.selectionStart(), p_text);
  QTextCursor edit(m_doc);
  edit.beginEditBlock();
  for (auto it = ranges.crbegin(); it != ranges.crend(); ++it) {
    edit.setPosition(it->m_startPos);
    edit.setPosition(it->m_endPos, QTextCursor::KeepAnchor);
    edit.removeSelectedText();
  }
  if (!p_text.isEmpty()) {
    caret.insertText(p_text);
  }
  edit.endEditBlock();
  if (guard) {
    // Qt maps this outside caret through the removals even when a Vi edit
    // block defers the layout's source-change notification until later.
    if (restoreOutside) {
      caret = original;
    }
    m_applying = false;
    notifySourceEditStateChanged();
    p_cursor = caret;
    observeDocument();
    queueCleanup();
  }
  return true;
}

void ConcealController::sourceChanged(int p_position, int p_removed, int p_added,
                                      const QVector<TextDocumentLayout::ConcealCleanup> &p_empty) {
  m_sourceChanged = true;
  const bool hadPending = !m_pending.isEmpty();
  if (hadPending) {
    m_joinRevision = -1;
  }
  const int end = p_position + p_removed;
  const int delta = p_added - p_removed;
  int count = 0;
  for (auto pending : m_pending) {
    // A restored body (including at the end of an ATX opener) revokes cleanup.
    if ((p_removed > 0 && p_position < pending.m_end && end > pending.m_start) ||
        (p_added > 0 && (p_position == pending.m_bodyPosition ||
                         (p_position > pending.m_start && p_position < pending.m_end)))) {
      continue;
    }
    if (end <= pending.m_start) {
      pending.m_start += delta;
      pending.m_end += delta;
      pending.m_bodyPosition += delta;
    }
    m_pending[count++] = std::move(pending);
  }
  m_pending.resize(count);
  for (const auto &empty : p_empty) {
    if (empty.m_end > empty.m_start && empty.m_end - empty.m_start == empty.m_text.size()) {
      m_pending.append(empty);
    }
  }
  m_joinFromChange = !hadPending && !p_empty.isEmpty();
  if (hadPending != !m_pending.isEmpty())
    notifySourceEditStateChanged();
}

void ConcealController::observeDocument() {
  m_revision = m_doc->revision();
  m_undoSteps = m_doc->availableUndoSteps();
  m_redoSteps = m_doc->availableRedoSteps();
  m_redoAvailable = m_doc->isRedoAvailable();
  m_sourceChanged = false;
  m_newUndoCommand = false;
}

void ConcealController::contentsChanged() {
  if (!m_sourceChanged || m_doc->revision() == m_revision) {
    return;
  }
  const int undo = m_doc->availableUndoSteps();
  const int redo = m_doc->availableRedoSteps();
  const bool replay =
      m_doc->isUndoRedoEnabled() &&
      (undo < m_undoSteps ||
       (undo > m_undoSteps && (redo < m_redoSteps || m_redoAvailable) && !m_newUndoCommand));
  if (replay || m_edit->isReadOnly()) {
    if (!m_pending.isEmpty())
      notifySourceEditStateChanged();
    m_pending.clear();
    m_joinRevision = -1;
  } else if (m_joinFromChange) {
    m_joinRevision = m_doc->revision();
    m_joinUndoSteps = undo;
  }
  m_joinFromChange = false;
  observeDocument();
  if (!m_applying) {
    queueCleanup();
  }
}

void ConcealController::queueCleanup() {
  if (m_pending.isEmpty() || m_queued || m_applying) {
    return;
  }
  m_queued = true;
  notifySourceEditStateChanged();
  QTimer::singleShot(0, this, [this]() {
    m_queued = false;
    notifySourceEditStateChanged();
    cleanup();
  });
}

void ConcealController::cleanup() {
  if (m_pending.isEmpty() || m_applying || m_edit->isReadOnly()) {
    return;
  }
  if (m_layout->isBusy()) {
    m_layout->requestIdleNotification();
    return;
  }
  // Defer during composition without a repeating timer or a document-wide scan.
  for (const auto &pending : m_pending) {
    const auto block = m_doc->findBlock(pending.m_start);
    if (block.isValid() && !block.layout()->preeditAreaText().isEmpty()) {
      return;
    }
  }
  QVector<md::ElementRegion> ranges;
  for (const auto &pending : m_pending) {
    if (pending.m_start < 0 || pending.m_end >= m_doc->characterCount() ||
        pending.m_end - pending.m_start != pending.m_text.size()) {
      continue;
    }
    QTextCursor source(m_doc);
    source.setPosition(pending.m_start);
    source.setPosition(pending.m_end, QTextCursor::KeepAnchor);
    if (source.selectedText() == pending.m_text) {
      ranges.append(md::ElementRegion(pending.m_start, pending.m_end));
    }
  }
  m_pending.clear();
  notifySourceEditStateChanged();
  if (ranges.isEmpty()) {
    return;
  }
  std::sort(ranges.begin(), ranges.end(),
            [](const auto &p_a, const auto &p_b) { return p_a.m_startPos < p_b.m_startPos; });
  int count = 0;
  for (const auto &range : ranges) {
    if (count && range.m_startPos <= ranges[count - 1].m_endPos) {
      ranges[count - 1].m_endPos = qMax(ranges[count - 1].m_endPos, range.m_endPos);
    } else {
      ranges[count++] = range;
    }
  }
  ranges.resize(count);
  const bool join = m_doc->isUndoRedoEnabled() && m_joinRevision == m_doc->revision() &&
                    m_joinUndoSteps > 0 && m_joinUndoSteps == m_doc->availableUndoSteps() &&
                    m_doc->availableRedoSteps() == 0;
  m_joinRevision = -1;
  QPointer<ConcealController> guard(this);
  m_applying = true;
  m_applyingJoined = join;
  notifySourceEditStateChanged();
  m_layout->preparePersistentConcealRemoval(ranges);
  QTextCursor edit(m_doc);
  if (join) {
    edit.joinPreviousEditBlock();
  } else {
    edit.beginEditBlock();
  }
  for (auto it = ranges.crbegin(); it != ranges.crend(); ++it) {
    edit.setPosition(it->m_startPos);
    edit.setPosition(it->m_endPos, QTextCursor::KeepAnchor);
    edit.removeSelectedText();
  }
  edit.endEditBlock();
  if (!guard) {
    return;
  }
  m_applying = false;
  notifySourceEditStateChanged();
  observeDocument();
  // Removing an inner empty wrapper can empty a still-owned outer one.
  m_joinRevision = m_doc->revision();
  m_joinUndoSteps = m_doc->availableUndoSteps();
  m_edit->normalizeCursorInProjection();
  queueCleanup();
}

void ConcealController::applyRanges(VTextEditor *p_editor, TextDocumentLayout *p_layout,
                                    const MarkdownConcealRules &p_rules,
                                    const md::ConcealRanges &p_ranges) {
  if (p_rules.isEmpty() || p_ranges.isEmpty()) {
    p_layout->setConcealment({});
    return;
  }

  auto *doc = p_editor->document();
  const int documentEnd = doc->characterCount() - 1;
  TextDocumentLayout::ConcealSnapshot snapshot;
  snapshot.m_groups.reserve(p_ranges.m_elements.size());
  snapshot.m_runs.reserve(p_ranges.m_spans.size() + p_ranges.m_elements.size());
  const auto compactFormat =
      p_editor->theme()->editorStyle(Theme::ConcealedText).toTextCharFormat();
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
    TextDocumentLayout::ConcealGroup group;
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
      const auto block = doc->findBlock(range.m_startPos);
      if (!block.isValid() || range.m_endPos - block.position() > block.length() - 1) {
        continue;
      }
      // Build source grapheme attributes once per participating block.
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
      group.m_format = compactFormat;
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
      // Typing at a heading's end extends its text, even after optional closing markers.
      group.m_invalidateOnEndInsertion = range.m_element == MarkdownConcealElement::HeadingMarkers;
      group.m_keepHidden = std::get<MarkdownConcealHideSyntax>(*rule).m_keepHidden;
    }
    group.m_runCount = snapshot.m_runs.size() - group.m_firstRun;
    snapshot.m_groups.append(std::move(group));
  }
  QPointer<VTextEditor> guard(p_editor);
  p_layout->setConcealment(snapshot);
  if (guard) {
    p_editor->getTextEdit()->normalizeCursorInProjection();
  }
}

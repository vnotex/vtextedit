#include <QPointer>
#include <vtextedit/vtextedit.h>

#include <QAbstractTextDocumentLayout>
#include <QApplication>
#include <QClipboard>
#include <QDebug>
#include <QGlyphRun>
#include <QGuiApplication>
#include <QInputMethod>
#include <QKeyEvent>
#include <QLoggingCategory>
#include <QMenu>
#include <QMetaMethod>
#include <QMimeData>
#include <QPaintEvent>
#include <QPainter>
#include <QRegularExpression>
#include <QResizeEvent>
#include <QScopedValueRollback>
#include <QScrollBar>
#include <QTextBlock>
#include <QTextDocument>
#include <QTextDocumentFragment>
#include <QTextLayout>
#include <QTextTable>
#include <QTimer>
#include <QWheelEvent>
#include <QtMath>

#include <algorithm>

#include <inputmode/abstractinputmode.h>
#include <vtextedit/texteditutils.h>
#include <vtextedit/textutils.h>

#include "autoindenthelper.h"
#include "scrollbar.h"

using namespace vte;

int VTextEdit::Key::GetKeyReleaseCount() const {
  int cnt = 0;
  if (m_key > 0) {
    ++cnt;
  }
  if (m_modifiers & Qt::ControlModifier) {
    ++cnt;
  }
  if (m_modifiers & Qt::ShiftModifier) {
    ++cnt;
  }
  if (m_modifiers & Qt::MetaModifier) {
    ++cnt;
  }
  return cnt;
}

bool VTextEdit::s_forceInputMethodDisabled = false;

namespace {
Q_LOGGING_CATEGORY(textEditScrollLog, "vte.textedit.scroll", QtWarningMsg)

QString describeWidget(const QWidget *p_widget) {
  if (!p_widget) {
    return QStringLiteral("null");
  }
  const QString cls = QString::fromLatin1(p_widget->metaObject()->className());
  const QString name = p_widget->objectName();
  return name.isEmpty() ? cls : QStringLiteral("%1(%2)").arg(cls, name);
}

// Tracks the editor currently inside a left-button mouse press/drag gesture so
// boundary-based mouse anchors (including intermediate collapsed drags) are not
// pulled onto a Vi block-caret character before release.
QPointer<VTextEdit> s_activeMouseSelectionEdit;
} // namespace

VTextEdit::VTextEdit(QWidget *p_parent) : QTextEdit(p_parent) {
  // Use custom vertical scrollbar.
  setVerticalScrollBar(new ScrollBar(this));

  installVisibilityRequestFilter();
  installEventFilter(this);

  m_cursorPositionChangeTime.start();
  connect(this, &QTextEdit::cursorPositionChanged, this, &VTextEdit::handleCursorPositionChange);

  connect(this->document(), &QTextDocument::contentsChanged, this, [this]() {
    // Only emit contentsChanged when there was an actual content/format change.
    // Empty begin/endEditBlock or syntax rehighlighting leaves m_hasPendingContentChange false.
    if (m_hasPendingContentChange) {
      m_hasPendingContentChange = false;
      emit contentsChanged();
    }
  });

  connect(this->document(), &QTextDocument::contentsChange, this,
          [this](int p_position, int p_charsRemoved, int p_charsAdded) {
            Q_UNUSED(p_position);
            if (p_charsRemoved != 0 || p_charsAdded != 0) {
              m_lastDocumentRevisionWithChanges = document()->revision();
              m_hasPendingContentChange = true;
            }
          });

  // ATTENTION: we rely on the Qt fact that this slot will be called before
  // all other slots connected to selectionChanged.
  connect(this, &QTextEdit::selectionChanged, this, [this]() {
    if (m_selectionChangedByOverride) {
      m_selectionChangedByOverride = false;
      return;
    }

    auto cursor = textCursor();
    if (cursor.hasSelection()) {
      m_selections.m_selection = Selection(cursor.position(), cursor.anchor());
    } else {
      m_selections.m_selection.clear();
    }
    m_selections.m_overriddenSelection.clear();
  });

  m_updateCursorWidthTimer = new QTimer(this);
  m_updateCursorWidthTimer->setSingleShot(true);
  m_updateCursorWidthTimer->setInterval(c_updateCursorWidthTimerInterval);
  connect(m_updateCursorWidthTimer, &QTimer::timeout, this,
          &VTextEdit::updateCursorWidthToNextChar);
}

void VTextEdit::setDocument(QTextDocument *p_document) {
  if (p_document != document()) {
    emit documentAboutToChange();
  }
  setViSearchMatches({-1, -1}, {});
  if (auto *oldDoc = document()) {
    oldDoc->disconnect(this);
  }
  QTextEdit::setDocument(p_document);
  m_lastDocumentRevisionWithChanges = -1;
  m_hasPendingContentChange = false;
  if (auto *newDoc = document()) {
    connect(newDoc, &QTextDocument::contentsChanged, this, [this]() {
      if (m_hasPendingContentChange) {
        m_hasPendingContentChange = false;
        emit contentsChanged();
      }
    });
    connect(newDoc, &QTextDocument::contentsChange, this,
            [this](int p_position, int p_charsRemoved, int p_charsAdded) {
              Q_UNUSED(p_position);
              if (p_charsRemoved != 0 || p_charsAdded != 0) {
                m_lastDocumentRevisionWithChanges = document()->revision();
                m_hasPendingContentChange = true;
              }
            });
  }
}

void VTextEdit::handleCursorPositionChange() {
  bool prepared = false;
  if (m_cursorNavigationState && m_cursorNavigationState->m_installPending) {
    auto &navigation = *m_cursorNavigationState;
    // Consume before any receiver can reenter: only this exact installation is prepared.
    navigation.m_installPending = false;
    if (m_cursorProjectionEnabled) {
      const auto current = cursorNavigationState();
      prepared = current.m_sourceRevision == navigation.m_sourceRevision &&
                 current.m_position == navigation.m_preparedPosition &&
                 current.m_anchor == navigation.m_preparedAnchor &&
                 current.m_mode == navigation.m_preparedMode;
    }
  }
  if (m_cursorProjectionEnabled && !prepared) {
    normalizeCursorInProjection();
  }

  const int intervalThreshold = 50;
  const int interval = m_cursorPositionChangeTime.restart();

  auto cursor = textCursor();
  auto tb = cursor.block();
  if (!tb.isVisible()) {
    // Qt can leave the cursor in hidden source when crossing a fold or clicking
    // below a folded document tail. Follow the movement, then try the other side.
    const auto visibleBlock = [](QTextBlock p_block, bool p_forward) {
      while (p_block.isValid() && !p_block.isVisible()) {
        p_block = p_forward ? p_block.next() : p_block.previous();
      }
      return p_block;
    };
    bool forward = tb.blockNumber() > m_cursorLine;
    tb = visibleBlock(tb, forward);
    if (!tb.isValid()) {
      forward = !forward;
      tb = visibleBlock(cursor.block(), forward);
    }
    if (!tb.isValid()) {
      return;
    }
    // A folded tail has no following block: stay at its visible header's end.
    const int position = tb.position() + (forward ? 0 : tb.length() - 1);
    cursor.setPosition(position,
                       cursor.hasSelection() ? QTextCursor::KeepAnchor : QTextCursor::MoveAnchor);
    setTextCursor(cursor);
    return;
  }

  updateSteadyCursor();

  // Update the cursor width if we draw cursor as block.
  if (m_drawCursorAsBlock != DrawCursorAsBlock::None) {
    // Avoid flicker in user interaction.
    if (interval >= intervalThreshold) {
      m_updateCursorWidthTimer->start(0);
    } else {
      m_updateCursorWidthTimer->start(c_updateCursorWidthTimerInterval);
    }
  }

  int line = tb.blockNumber();
  if (line != m_cursorLine) {
    m_cursorLine = line;
    emit cursorLineChanged();
  }

  checkCenterCursor();
}

void VTextEdit::resizeEvent(QResizeEvent *p_event) {
  QTextEdit::resizeEvent(p_event);
  updateContentWidthMargins();
  emit resized();
}

void VTextEdit::setAfterPaintCallback(std::function<void(QPainter &, const QRect &)> p_callback) {
  m_afterPaintCallback = std::move(p_callback);
  if (viewport()) {
    viewport()->update();
  }
}

void VTextEdit::setViSearchMatches(QPair<int, int> p_current, QList<QPair<int, int>> p_matches) {
  if (p_current == m_viCurrentMatch && p_matches.isSharedWith(m_viSearchMatches)) {
    return;
  }
  m_viCurrentMatch = p_current;
  m_viSearchMatches = std::move(p_matches);
  viewport()->update();
}

namespace {
using SearchMatch = QPair<int, int>;

// Cells in a row share vertical space but not document order. Include siblings
// and cells spanning the clip edge, then test their actual layout rectangles.
int searchPaintBoundary(const VTextEdit *p_edit, const QPoint &p_point, bool p_first) {
  const auto cursor = p_edit->cursorForPosition(p_point);
  const auto block = cursor.block();
  int boundary = block.position() + (p_first ? 0 : block.length() - 1);
  if (auto *table = cursor.currentTable()) {
    const auto cell = table->cellAt(cursor);
    if (!cell.isValid()) {
      return boundary;
    }
    const int row = cell.row() + (p_first ? 0 : cell.rowSpan() - 1);
    for (int column = 0; column < table->columns();) {
      const auto sibling = table->cellAt(row, column);
      boundary = p_first ? qMin(boundary, sibling.firstPosition())
                         : qMax(boundary, sibling.lastPosition());
      column += sibling.columnSpan();
    }
  }
  return boundary;
}

// A consuming match ending exactly at the line start belongs to the preceding
// line, but a zero-width match at the same offset belongs to this one.
auto firstSearchMatch(const QList<SearchMatch> &p_matches, int p_start) {
  return std::lower_bound(p_matches.cbegin(), p_matches.cend(), p_start,
                          [](const SearchMatch &p_match, int p_position) {
                            return p_match.second <= p_position && p_match.first < p_position;
                          });
}

void paintSearchLine(QPainter &p_painter, const QTextBlock &p_block, const QTextLine &p_line,
                     const QRectF &p_clip, const SearchMatch &p_current,
                     const QList<SearchMatch> &p_matches, QColor p_color) {
  const int offset = p_block.position();
  const int end = p_line.textStart() + p_line.textLength();
  int first = offset + p_line.textStart();
  // Only the final visual line owns the paragraph separator / end-of-document.
  int limit = offset + end + (p_line.lineNumber() == p_block.layout()->lineCount() - 1);
  auto match = firstSearchMatch(p_matches, first);
  const bool hasCurrent =
      p_current.first < limit && (p_current.second > first || p_current.first == first);
  if ((match == p_matches.cend() || match->first >= limit) && !hasCurrent) {
    return;
  }

  // Cursor edges are monotone only within a single writing direction. Bound
  // dense unwrapped lines horizontally before visiting the individual hits.
  const auto *layout = p_block.layout();
  const bool rtl = layout->textOption().textDirection() == Qt::RightToLeft;
  const auto runs = p_line.glyphRuns(-1, -1, QTextLayout::RetrieveGlyphIndexes);
  const bool mixed = std::any_of(runs.cbegin(), runs.cend(), [rtl](const QGlyphRun &p_run) {
    return p_run.isRightToLeft() != rtl;
  });
  if (p_line.naturalTextWidth() > p_clip.width() &&
      (!mixed || std::any_of(runs.cbegin(), runs.cend(), [&p_clip](const QGlyphRun &p_run) {
        const auto rect = p_run.boundingRect();
        return rect.left() < p_clip.left() - 2 && rect.right() > p_clip.right() + 2;
      }))) {
    const int left = p_line.xToCursor(p_clip.left() - 2, QTextLine::CursorOnCharacter);
    const int right = p_line.xToCursor(p_clip.right() + 2, QTextLine::CursorOnCharacter);
    first = qMax(first, offset + qMin(left, right));
    limit = qMin(limit, offset + qMax(left, right) + 1);
    match = firstSearchMatch(p_matches, first);
  }

  const auto draw = [&](SearchMatch p_match, bool p_isCurrent) {
    int start = qMax(first, p_match.first) - offset;
    int stop = qMin(end, p_match.second - offset);
    // A regular expression can select just the combining part of a grapheme.
    if (start < stop) {
      if (!layout->isValidCursorPosition(start)) {
        start = layout->previousCursorPosition(start);
      }
      if (!layout->isValidCursorPosition(stop)) {
        stop = layout->nextCursorPosition(stop);
      }
    }
    const auto fill = [&](qreal p_left, qreal p_right) {
      const bool marker = p_left == p_right;
      const QRectF rect(p_left, p_line.y(), marker ? 2 : p_right - p_left, p_line.height());
      if (!rect.intersects(p_clip)) {
        return;
      }
      p_color.setAlpha(marker ? (p_isCurrent ? 255 : 144) : (p_isCurrent ? 112 : 56));
      p_painter.fillRect(rect, p_color);
      if (p_isCurrent && !marker) {
        p_color.setAlpha(255);
        p_painter.fillRect(QRectF(rect.left(), rect.bottom() - 2, rect.width(), 2), p_color);
      }
    };
    if (mixed && start < stop) {
      // A bidi boundary's cursor can be on the opposite side of a whole run.
      // Qt supplies selection bounds per visual run, including split ligatures.
      const auto spans = p_line.glyphRuns(start, stop - start, QTextLayout::RetrieveGlyphIndexes);
      QRectF previous;
      for (const auto &span : spans) {
        const auto rect = span.boundingRect();
        // Font fallback can split a single selection rectangle across fonts.
        if (rect.left() != previous.left() || rect.right() != previous.right()) {
          fill(rect.left(), rect.right());
          previous = rect;
        }
      }
      if (!spans.isEmpty()) {
        // Qt omits tabs and inline objects from glyph runs.
        for (int pos = start; pos < stop; ++pos) {
          const auto ch = p_block.document()->characterAt(offset + pos);
          if (ch == QChar::Tabulation || ch == QChar::ObjectReplacementCharacter) {
            const auto x = p_line.cursorToX(pos);
            const auto next = p_line.cursorToX(pos, QTextLine::Trailing);
            fill(qMin(x, next), qMax(x, next));
          }
        }
        return;
      }
    }
    const auto x = p_line.cursorToX(start);
    const auto next = start == stop ? x : p_line.cursorToX(stop);
    fill(qMin(x, next), qMax(x, next));
  };

  while (match != p_matches.cend() && match->first < limit) {
    auto range = *match++;
    if (range == p_current) {
      continue;
    }
    // Adjacent results have no gap to paint. Keep zero-width markers separate.
    while (range.first < range.second && match != p_matches.cend() && match->first < limit &&
           match->first == range.second && match->first < match->second && *match != p_current) {
      range.second = match++->second;
    }
    draw(range, false);
  }
  if (p_current.first < limit && (p_current.second > first || p_current.first == first)) {
    draw(p_current, true);
  }
}
} // namespace

void VTextEdit::paintViSearchMatches(const QRect &p_clip) {
  const auto *bar = horizontalScrollBar();
  const QPoint scroll(isRightToLeft() ? bar->maximum() - bar->value() : bar->value(),
                      verticalScrollBar()->value());
  const int first = searchPaintBoundary(this, QPoint(0, p_clip.top()), true);
  const int last =
      searchPaintBoundary(this, QPoint(viewport()->width() - 1, p_clip.bottom()), false);
  const auto *layout = document()->documentLayout();
  const auto colors = viewport()->palette();
  auto color = colors.color(QPalette::Active, QPalette::Highlight);
  if (qAbs(qGray(color.rgb()) - qGray(colors.base().color().rgb())) < 40) {
    color = colors.text().color();
  }
  QPainter painter(viewport());
  painter.setClipRect(p_clip);
  for (auto block = document()->findBlock(first); block.isValid() && block.position() <= last;
       block = block.next()) {
    // A projected sheet may have a single matching cell in a large table.
    // Jump over gaps without laying out unrelated blocks or walking the sheet.
    const auto next = firstSearchMatch(m_viSearchMatches, block.position());
    int position = next == m_viSearchMatches.cend() ? last + 1 : next->first;
    if (m_viCurrentMatch.first >= 0 && (m_viCurrentMatch.second > block.position() ||
                                        m_viCurrentMatch.first == block.position())) {
      position = qMin(position, m_viCurrentMatch.first);
    }
    if (position > last) {
      break;
    }
    if (position >= block.position() + block.length()) {
      block = document()->findBlock(position);
    }
    if (!block.isVisible()) {
      continue;
    }
    const auto origin = layout->blockBoundingRect(block).topLeft() - scroll;
    const auto clip = QRectF(p_clip).translated(-origin);
    const auto *lines = block.layout();
    int low = 0, high = lines->lineCount();
    while (low < high) {
      const int mid = low + (high - low) / 2;
      const auto line = lines->lineAt(mid);
      if (line.y() + line.height() <= clip.top()) {
        low = mid + 1;
      } else {
        high = mid;
      }
    }
    painter.save();
    painter.translate(origin);
    for (int i = low; i < lines->lineCount(); ++i) {
      const auto line = lines->lineAt(i);
      if (line.y() >= clip.bottom()) {
        break;
      }
      paintSearchLine(painter, block, line, clip, m_viCurrentMatch, m_viSearchMatches, color);
    }
    painter.restore();
  }
}

void VTextEdit::scrollContentsBy(int p_dx, int p_dy) {
  m_steadyCursorRect.translate(p_dx, p_dy);
  QTextEdit::scrollContentsBy(p_dx, p_dy);
}

void VTextEdit::paintEvent(QPaintEvent *p_event) {
  QTextEdit::paintEvent(p_event);

  if (m_viCurrentMatch.first >= 0 || !m_viSearchMatches.isEmpty()) {
    paintViSearchMatches(p_event->rect());
  }

  if (m_steadyCursorWidth >= 0 && hasFocus()) {
    m_steadyCursorRect = cursorRect();
    m_steadyCursorRect.setWidth(m_steadyCursorWidth);
    if (p_event->rect().intersects(m_steadyCursorRect)) {
      QPainter painter(viewport());
      painter.setCompositionMode(QPainter::CompositionMode_Difference);
      painter.fillRect(m_steadyCursorRect, Qt::white);
    }
  }

  if (m_afterPaintCallback) {
    QPainter painter(viewport());
    painter.setClipRect(p_event->rect());
    m_afterPaintCallback(painter, p_event->rect());
  }
  if (m_placeholderText.isEmpty()) {
    return;
  }
  auto *doc = document();
  if (!doc || !doc->isEmpty()) {
    return;
  }
  const auto firstBlock = doc->firstBlock();
  if (firstBlock.isValid() && firstBlock.layout() &&
      !firstBlock.layout()->preeditAreaText().isEmpty()) {
    return;
  }

  const qreal margin = doc->documentMargin();
  qreal top = margin;
  if (firstBlock.isValid() && doc->documentLayout()) {
    top = doc->documentLayout()->blockBoundingRect(firstBlock).top();
  }
  const int xOffset = horizontalScrollBar() ? horizontalScrollBar()->value() : 0;
  const int yOffset = verticalScrollBar() ? verticalScrollBar()->value() : 0;
  QRectF rect = viewport()->rect();
  rect.adjust(margin - xOffset, top - yOffset, -margin - xOffset, -margin - yOffset);

  QPainter painter(viewport());
  painter.setClipRect(p_event->rect());
  painter.setPen(viewport()->palette().placeholderText().color());
  painter.drawText(rect, Qt::AlignTop | Qt::TextWordWrap, m_placeholderText);
}

void VTextEdit::wheelEvent(QWheelEvent *p_event) {
  if (p_event->modifiers() & Qt::ControlModifier) {
    // Let editor to zoom. Explicitly ignore it.
    p_event->ignore();
    return;
  }
  if (p_event->modifiers() & Qt::ShiftModifier) {
    const auto horizontalDelta = [](const QPoint &p_delta) {
      return qAbs(p_delta.x()) > qAbs(p_delta.y()) ? p_delta.x() : p_delta.y();
    };
    if (!p_event->pixelDelta().isNull()) {
      // Pixel deltas already include the system's natural scrolling direction.
      auto bar = horizontalScrollBar();
      bar->setValue(bar->value() - horizontalDelta(p_event->pixelDelta()));
    } else {
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
      const auto pos = p_event->position();
      const auto globalPos = p_event->globalPosition();
#else
      const auto pos = QPointF(p_event->pos());
      const auto globalPos = p_event->globalPosF();
#endif
      // Retain Qt's wheel steps and fractional deltas, without Shift's page step.
      QWheelEvent horizontalEvent(pos, globalPos, QPoint(),
                                  QPoint(horizontalDelta(p_event->angleDelta()), 0),
                                  p_event->buttons(), p_event->modifiers() & ~Qt::ShiftModifier,
                                  p_event->phase(), p_event->inverted(), p_event->source());
      QTextEdit::wheelEvent(&horizontalEvent);
    }
    // Do not fall back to vertical scrolling at a horizontal boundary.
    p_event->accept();
    return;
  }
  QTextEdit::wheelEvent(p_event);
}

void VTextEdit::mousePressEvent(QMouseEvent *p_event) {
  if (p_event->button() == Qt::LeftButton) {
    s_activeMouseSelectionEdit = this;
  } else if (s_activeMouseSelectionEdit == this) {
    s_activeMouseSelectionEdit.clear();
  }
  QTextEdit::mousePressEvent(p_event);
}

void VTextEdit::mouseReleaseEvent(QMouseEvent *p_event) {
  const bool wasMouseSelecting =
      p_event->button() == Qt::LeftButton && s_activeMouseSelectionEdit == this;
  if (wasMouseSelecting) {
    s_activeMouseSelectionEdit.clear();
  }
  QTextEdit::mouseReleaseEvent(p_event);
  if (wasMouseSelecting && m_cursorProjectionEnabled && !textCursor().hasSelection()) {
    normalizeCursorInProjection();
  }
  emit mouseReleased(p_event);
}

QList<QTextCursor> VTextEdit::findAllText(const QString &p_text, FindFlags p_flags, int p_start,
                                          int p_end,
                                          QList<QRegularExpressionMatch> *p_regExpMatches) {
  QList<QTextCursor> results;
  if (p_regExpMatches) {
    p_regExpMatches->clear();
  }
  auto doc = document();
  TextUtils::forEachSearchMatch(doc->toRawText(), p_text, p_flags, p_start, p_end,
                                [&](const QRegularExpressionMatch &p_match) {
                                  QTextCursor cursor(doc);
                                  cursor.setPosition(p_match.capturedStart());
                                  cursor.setPosition(p_match.capturedEnd(),
                                                     QTextCursor::KeepAnchor);
                                  results.append(cursor);
                                  if (p_regExpMatches && (p_flags & FindFlag::RegularExpression)) {
                                    p_regExpMatches->append(p_match);
                                  }
                                  return true;
                                });
  return results;
}

QTextCursor VTextEdit::findText(const QString &p_text, FindFlags p_flags, int p_start) {
  auto doc = document();
  if (p_start < 0 || p_start >= doc->characterCount()) {
    return QTextCursor();
  }
  const bool backward = p_flags & FindFlag::FindBackward;
  QTextCursor candidate;
  bool beforeStart = false;
  TextUtils::forEachSearchMatch(
      doc->toRawText(), p_text, p_flags, 0, -1, [&](const QRegularExpressionMatch &p_match) {
        const int start = p_match.capturedStart();
        if (backward && start >= p_start && beforeStart) {
          return false;
        }
        if (backward || candidate.isNull() || start >= p_start) {
          candidate = QTextCursor(doc);
          candidate.setPosition(start);
          candidate.setPosition(p_match.capturedEnd(), QTextCursor::KeepAnchor);
        }
        beforeStart = start < p_start;
        return backward || start < p_start;
      });
  return candidate;
}

void VTextEdit::setInputMode(const QSharedPointer<AbstractInputMode> &p_mode) {
  Q_ASSERT(p_mode != m_inputMode);
  if (m_inputMode) {
    m_inputMode->deactivate();
  }

  m_inputMode = p_mode;
  if (m_inputMode) {
    m_inputMode->activate();
  }
}

QSharedPointer<AbstractInputMode> VTextEdit::getInputMode() const { return m_inputMode; }

void VTextEdit::keyPressEvent(QKeyEvent *p_event) {
  if (s_activeMouseSelectionEdit == this && p_event->key() != Qt::Key_Shift &&
      p_event->key() != Qt::Key_Control && p_event->key() != Qt::Key_Meta &&
      p_event->key() != Qt::Key_Alt) {
    s_activeMouseSelectionEdit.clear();
  }
  auto before = m_cursorProjectionEnabled ? cursorNavigationState() : CursorNavigationState{};
  QScopedValueRollback<CursorNavigationState *> navigationGuard(
      m_cursorNavigationState, m_cursorProjectionEnabled ? &before : nullptr);
  if (!m_inputMode || !m_inputMode->handleKeyPress(p_event)) {
    if (m_inputMode) {
      m_inputMode->preKeyPressDefaultHandle(p_event);
    }

    handleDefaultKeyPress(p_event);

    if (m_inputMode) {
      m_inputMode->postKeyPressDefaultHandle(p_event);
    }
  }
  if (m_cursorNavigationState) {
    finishCursorNavigation(before);
  }
}

void VTextEdit::keyReleaseEvent(QKeyEvent *p_event) {
  if (m_inputMethodDisabledAfterLeaderKey) {
    if (--m_leaderKeyReleaseCount < 0) {
      m_inputMethodDisabledAfterLeaderKey = false;
      setInputMethodEnabled(true);
    }
  }

  QTextEdit::keyReleaseEvent(p_event);
}

void VTextEdit::handleDefaultKeyPress(QKeyEvent *p_event) {
  const int key = p_event->key();
  const int modifiers = p_event->modifiers();

  bool isHandled = false;
  switch (key) {
  case Qt::Key_Tab:
    isHandled = handleKeyTab(p_event);
    break;

  case Qt::Key_Backtab:
    isHandled = handleKeyBacktab(p_event);
    break;

  case Qt::Key_Return:
    Q_FALLTHROUGH();
  case Qt::Key_Enter:
    isHandled = handleKeyReturn(p_event);
    break;

  case Qt::Key_ParenLeft:
    isHandled = handleOpeningBracket(QLatin1Char('('), QLatin1Char(')'));
    break;

  case Qt::Key_ParenRight:
    isHandled = handleClosingBracket(QLatin1Char('('), QLatin1Char(')'));
    break;

  case Qt::Key_BracketLeft:
    isHandled = handleOpeningBracket(QLatin1Char('['), QLatin1Char(']'));
    break;

  case Qt::Key_BracketRight:
    isHandled = handleClosingBracket(QLatin1Char('['), QLatin1Char(']'));
    break;

  case Qt::Key_BraceLeft:
    isHandled = handleOpeningBracket(QLatin1Char('{'), QLatin1Char('}'));
    break;

  case Qt::Key_BraceRight:
    isHandled = handleClosingBracket(QLatin1Char('{'), QLatin1Char('}'));
    break;

  case Qt::Key_Apostrophe:
    isHandled = handleOpeningBracket(QLatin1Char('\''), QLatin1Char('\''));
    break;

  case Qt::Key_QuoteDbl:
    isHandled = handleOpeningBracket(QLatin1Char('"'), QLatin1Char('"'));
    break;

  case Qt::Key_Backspace:
    isHandled = handleBracketRemoval() || handleKeyInProjection(p_event);
    break;

  case Qt::Key_Delete:
  case Qt::Key_Left:
  case Qt::Key_Right:
    isHandled = handleKeyInProjection(p_event);
    break;

  default:
    break;
  }

  // Qt's bug: Ctrl+V won't call canInsertFromMimeData().
  // https://bugreports.qt.io/browse/QTBUG-89752
  // Solution is to call canPaste() before the default behavior.
#ifndef QT_NO_CLIPBOARD
  if (p_event == QKeySequence::Paste) {
    if (!canPaste()) {
      // No need to call the default behavior to paste contents.
      isHandled = true;
    }
  }
  if (p_event == QKeySequence::Cut && m_cursorProjectionEnabled && !isReadOnly() &&
      hasSelection()) {
    cut();
    isHandled = true;
  }
#endif

  if (m_cursorProjectionEnabled && !isHandled && !isReadOnly() && !p_event->text().isEmpty() &&
      p_event->text().at(0).isPrint() &&
      (!(modifiers & (Qt::ControlModifier | Qt::MetaModifier)) ||
       ((modifiers & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier)) ==
        (Qt::ControlModifier | Qt::AltModifier)))) {
    auto cursor = textCursor();
    if (cursor.hasSelection() && replaceTextInProjection(cursor, p_event->text())) {
      setTextCursor(cursor);
      isHandled = true;
    }
  }
  if (!isHandled) {
    QTextEdit::keyPressEvent(p_event);
  }
}

bool VTextEdit::eventFilter(QObject *p_obj, QEvent *p_event) {
  switch (p_event->type()) {
  case QEvent::ShortcutOverride: {
    // This event is sent when a shortcut is about to trigger.
    // If the override event is accepted, the event is delivered
    // as a normal key press to the focus widget.
    QKeyEvent *ke = static_cast<QKeyEvent *>(p_event);
    if (m_inputMethodEnabled && ke->key() == m_leaderKeyToSkip.m_key &&
        ke->modifiers() == m_leaderKeyToSkip.m_modifiers) {
      setInputMethodEnabled(false);
      m_inputMethodDisabledAfterLeaderKey = true;
      m_leaderKeyReleaseCount = m_leaderKeyToSkip.GetKeyReleaseCount();
      break;
    }

    if (m_inputMode) {
      auto before = m_cursorProjectionEnabled ? cursorNavigationState() : CursorNavigationState{};
      QScopedValueRollback<CursorNavigationState *> navigationGuard(
          m_cursorNavigationState, m_cursorProjectionEnabled ? &before : nullptr);
      if (m_inputMode->stealShortcut(ke)) {
        if (m_cursorNavigationState) {
          finishCursorNavigation(before);
        }
        ke->accept();
        return true;
      }
    }

    break;
  }

  case QEvent::FocusIn:
    updateSteadyCursor();
    break;

  case QEvent::FocusOut:
    updateSteadyCursor();
    Q_FALLTHROUGH();
  case QEvent::WindowDeactivate:
  case QEvent::Hide:
    if (s_activeMouseSelectionEdit == this) {
      s_activeMouseSelectionEdit.clear();
    }
    break;

  case QEvent::InputMethod: {
    if (m_cursorProjectionEnabled && !isReadOnly()) {
      auto *imEvent = static_cast<QInputMethodEvent *>(p_event);
      auto cursor = textCursor();
      const bool gettingInput =
          !imEvent->commitString().isEmpty() || imEvent->replacementLength() > 0 ||
          imEvent->preeditString() != cursor.block().layout()->preeditAreaText();
      if (cursor.hasSelection() && gettingInput) {
        int start = cursor.selectionStart();
        int end = cursor.selectionEnd();
        if (expandSelectionInProjection(start, end)) {
          cursor.setPosition(start);
          cursor.setPosition(end, QTextCursor::KeepAnchor);
          setTextCursorWithoutProjection(cursor);
        }
      }
    }
    break;
  }

  default:
    break;
  }

  return QTextEdit::eventFilter(p_obj, p_event);
}

void VTextEdit::setCursorBlinkingEnabled(bool p_enabled) {
  if (p_enabled == (m_steadyCursorWidth < 0)) {
    return;
  }
  if (p_enabled) {
    updateSteadyCursor();
    const int width = m_steadyCursorWidth;
    m_steadyCursorWidth = -1;
    setCursorWidth(width);
  } else {
    // Hide only this widget's native blinking cursor. Never change QStyleHints:
    // other editors and the command bar may have different focus and lifetimes.
    m_steadyCursorWidth = QTextEdit::cursorWidth();
    QTextEdit::setCursorWidth(0);
    emit cursorWidthChanged();
    updateSteadyCursor();
  }
}

void VTextEdit::updateSteadyCursor() {
  if (m_steadyCursorWidth < 0) {
    return;
  }
  viewport()->update(m_steadyCursorRect);
  auto rect = cursorRect();
  rect.setWidth(m_steadyCursorWidth);
  viewport()->update(rect);
}

void VTextEdit::setDrawCursorAsBlock(bool p_enabled, bool p_half) {
  DrawCursorAsBlock newVal = DrawCursorAsBlock::None;
  if (p_enabled) {
    newVal = p_half ? DrawCursorAsBlock::Half : DrawCursorAsBlock::Full;
  }

  if (newVal == m_drawCursorAsBlock) {
    return;
  }

  m_updateCursorWidthTimer->stop();
  m_drawCursorAsBlock = newVal;
  if (m_drawCursorAsBlock != DrawCursorAsBlock::None) {
    updateCursorWidthToNextChar();
  } else {
    setCursorWidth(1);
    repaintBlock(textCursor().block());
  }
}

void VTextEdit::updateCursorWidthToNextChar() {
  if (m_drawCursorAsBlock == DrawCursorAsBlock::None) {
    return;
  }

  int wid = 4;
  auto cursor = textCursor();
  auto block = cursor.block();
  if (!cursor.atBlockEnd()) {
#if 0
        // Calculate the char width via QFontMetrics.
        cursor.clearSelection();
        auto block = cursor.block();
        const QChar ch = block.text().at(cursor.positionInBlock());

        // Move cursor one step since charFormat() returns
        // the format of the character immediately before the cursor position().
        bool ret = cursor.movePosition(QTextCursor::NextCharacter);
        Q_ASSERT(ret);
        auto fmt = cursor.charFormat();
        QFontMetrics fm(fmt.font());
        wid = fm.horizontalAdvance(ch);
#endif
    // Calculate the char width via QTextLayout.
    bool succeed = false;
    const auto layout = block.layout();
    if (layout) {
      const int pib = cursor.positionInBlock();
      auto line = layout->lineForTextPosition(pib);
      if (line.isValid()) {
        wid = qAbs(line.cursorToX(layout->nextCursorPosition(pib)) - line.cursorToX(pib));
        succeed = true;
      }
    }

    if (!succeed) {
      // May be this block is not layouted yet.
      m_updateCursorWidthTimer->start(c_updateCursorWidthTimerInterval);
      return;
    }
  }

  if (m_drawCursorAsBlock == DrawCursorAsBlock::Half) {
    wid = qMax(1, (int)(wid * 1.0 / 2));
  }

  const int currentWidth = m_steadyCursorWidth >= 0 ? m_steadyCursorWidth : cursorWidth();
  if (wid != currentWidth) {
    // We need to manually update the larger rect to clean up the shadow when
    // width becomes smaller.
    const bool forceUpdate = wid < currentWidth;

    setCursorWidth(wid);

    if (forceUpdate) {
      repaintBlock(block);
    }
  }
}

void VTextEdit::repaintBlock(const QTextBlock &p_block) {
  emit document() -> documentLayout()->updateBlock(p_block);
}

const VTextEdit::Selections &VTextEdit::getSelections() const { return m_selections; }

const VTextEdit::Selection &VTextEdit::getSelection() const { return m_selections.getSelection(); }

bool VTextEdit::hasSelection() const { return getSelection().isValid(); }

QString VTextEdit::selectedText() const {
  const auto &selection = m_selections.getSelection();
  if (!selection.isValid()) {
    return QString();
  }
  int start = selection.start();
  int end = selection.end();
  expandSelectionInProjection(start, end);
  return getSelectedText(Selection(start, end));
}

void VTextEdit::setCursorProjectionEnabled(bool p_enabled) {
  m_cursorProjectionEnabled = p_enabled;
}

bool VTextEdit::isCursorProjectionEnabled() const { return m_cursorProjectionEnabled; }

bool VTextEdit::moveCursorInProjection(QTextCursor &p_cursor,
                                       QTextCursor::MoveOperation p_operation,
                                       QTextCursor::MoveMode p_mode, int p_count) {
  if (!m_cursorProjectionEnabled) {
    return false;
  }
  bool handled = false;
  emit cursorMoveRequested(&p_cursor, p_operation, p_mode, p_count, &handled);
  return handled;
}

bool VTextEdit::replaceTextInProjection(QTextCursor &p_cursor, const QString &p_text) {
  if (!m_cursorProjectionEnabled || isReadOnly()) {
    return false;
  }
  bool expanded = false;
  if (p_cursor.hasSelection()) {
    int start = p_cursor.selectionStart();
    int end = p_cursor.selectionEnd();
    if (expandSelectionInProjection(start, end)) {
      p_cursor.setPosition(start);
      p_cursor.setPosition(end, QTextCursor::KeepAnchor);
      expanded = true;
    }
  }
  bool handled = false;
  emit textReplacementRequested(&p_cursor, p_text, &handled);
  if (!handled && expanded) {
    p_cursor.insertText(p_text);
    handled = true;
  }
  return handled;
}

bool VTextEdit::expandSelectionInProjection(int &p_start, int &p_end) const {
  if (!m_cursorProjectionEnabled || p_start < 0 || p_end <= p_start) {
    return false;
  }
  const int originalStart = p_start;
  const int originalEnd = p_end;
  emit const_cast<VTextEdit *>(this)->selectionExpansionRequested(&p_start, &p_end);
  return p_start != originalStart || p_end != originalEnd;
}

VTextEdit::CursorNavigationState VTextEdit::cursorNavigationState() const {
  const auto cursor = textCursor();
  return {m_lastDocumentRevisionWithChanges, cursor.position(), cursor.anchor(),
          m_inputMode ? m_inputMode->editorMode() : EditorMode::NormalModeInsert};
}

void VTextEdit::finishCursorNavigation(const CursorNavigationState &p_before) {
  if (!m_cursorProjectionEnabled) {
    return;
  }
  const auto after = cursorNavigationState();
  if (after.m_sourceRevision == p_before.m_sourceRevision &&
      after.m_position == p_before.m_preparedPosition &&
      after.m_anchor == p_before.m_preparedAnchor && after.m_mode == p_before.m_preparedMode) {
    return;
  }
  // Vi i enters Insert without moving. An ordinary Insert/Overwrite toggle
  // must instead preserve an explicit formatting exit.
  const bool enteredViInsert =
      after.m_mode == EditorMode::ViModeInsert && p_before.m_mode != EditorMode::ViModeInsert;
  if (after.m_sourceRevision == p_before.m_sourceRevision &&
      (after.m_position != p_before.m_position || enteredViInsert) &&
      (after.m_mode == EditorMode::NormalModeInsert ||
       after.m_mode == EditorMode::NormalModeOverwrite ||
       after.m_mode == EditorMode::ViModeInsert)) {
    normalizeCursorInProjection(true);
  }
}

void VTextEdit::normalizeCursorInProjection(bool p_preferInside) {
  if (!m_cursorProjectionEnabled || m_normalizingCursor) {
    return;
  }
  auto cursor = textCursor();
  const int position = cursor.position();
  const int anchor = cursor.anchor();
  if (m_projectionProtectedRevision >= 0) {
    if (document()->revision() == m_projectionProtectedRevision &&
        anchor == m_projectionProtectedAnchor && position == m_projectionProtectedPosition) {
      return;
    }
    m_projectionProtectedRevision = -1;
    m_projectionProtectedAnchor = -1;
    m_projectionProtectedPosition = -1;
  }
  QScopedValueRollback<bool> guard(m_normalizingCursor, true);
  normalizeTemporaryCursorInProjection(cursor, p_preferInside);
  if (cursor.position() != position || cursor.anchor() != anchor) {
    QScopedValueRollback<bool> overrideGuard(
        m_selectionChangedByOverride,
        m_selections.m_overriddenSelection.isValid() ? true : m_selectionChangedByOverride);
    setTextCursor(cursor);
  }
}

void VTextEdit::setTextCursorWithoutProjection(const QTextCursor &p_cursor) {
  m_projectionProtectedRevision = document()->revision();
  m_projectionProtectedAnchor = p_cursor.anchor();
  m_projectionProtectedPosition = p_cursor.position();
  QScopedValueRollback<bool> guard(m_normalizingCursor, true);
  setTextCursor(p_cursor);
}

void VTextEdit::normalizeTemporaryCursorInProjection(QTextCursor &p_cursor, bool p_preferInside) {
  const int position = p_cursor.position();
  const int anchor = p_cursor.anchor();
  bool onCharacter = false;
  if (s_activeMouseSelectionEdit != this &&
      (position == anchor || m_selections.m_overriddenSelection.isValid()) && m_inputMode) {
    switch (m_inputMode->editorMode()) {
    case EditorMode::ViModeNormal:
    case EditorMode::ViModeVisual:
    case EditorMode::ViModeVisualLine:
    case EditorMode::ViModeVisualBlock:
    case EditorMode::ViModeReplace:
      onCharacter = true;
      break;
    default:
      break;
    }
  }
  emit cursorNormalizationRequested(&p_cursor, onCharacter,
                                    p_preferInside && !onCharacter && position == anchor);
  if (position != anchor) {
    const int normalizedPosition = p_cursor.position();
    p_cursor.setPosition(anchor);
    p_cursor.setPosition(normalizedPosition, QTextCursor::KeepAnchor);
  }
}

bool VTextEdit::handleKeyInProjection(QKeyEvent *p_event) {
  if (!m_cursorProjectionEnabled) {
    return false;
  }
  auto cursor = textCursor();
  QTextCursor::MoveOperation operation = QTextCursor::NoMove;
  QTextCursor::MoveMode mode = QTextCursor::MoveAnchor;
  if (p_event == QKeySequence::MoveToPreviousChar || p_event == QKeySequence::SelectPreviousChar) {
    operation = QTextCursor::Left;
    if (p_event == QKeySequence::SelectPreviousChar) {
      mode = QTextCursor::KeepAnchor;
    }
  } else if (p_event == QKeySequence::MoveToNextChar || p_event == QKeySequence::SelectNextChar) {
    operation = QTextCursor::Right;
    if (p_event == QKeySequence::SelectNextChar) {
      mode = QTextCursor::KeepAnchor;
    }
  }
  if (operation != QTextCursor::NoMove) {
    int count = 1;
    if (mode == QTextCursor::MoveAnchor && cursor.hasSelection()) {
      cursor.setPosition(operation == QTextCursor::Left ? cursor.selectionStart()
                                                        : cursor.selectionEnd());
      count = 0;
    }
    if (!moveCursorInProjection(cursor, operation, mode, count)) {
      return false;
    }
    auto *navigation = m_cursorNavigationState;
    if (mode == QTextCursor::MoveAnchor && navigation && !m_normalizingCursor &&
        m_cursorProjectionEnabled &&
        m_lastDocumentRevisionWithChanges == navigation->m_sourceRevision) {
      const auto editorMode =
          m_inputMode ? m_inputMode->editorMode() : EditorMode::NormalModeInsert;
      if (editorMode == EditorMode::NormalModeInsert ||
          editorMode == EditorMode::NormalModeOverwrite || editorMode == EditorMode::ViModeInsert) {
        {
          QScopedValueRollback<bool> guard(m_normalizingCursor, true);
          normalizeTemporaryCursorInProjection(cursor, true);
        }
        if (m_cursorProjectionEnabled &&
            m_lastDocumentRevisionWithChanges == navigation->m_sourceRevision &&
            editorMode ==
                (m_inputMode ? m_inputMode->editorMode() : EditorMode::NormalModeInsert)) {
          navigation->m_preparedPosition = cursor.position();
          navigation->m_preparedAnchor = cursor.anchor();
          navigation->m_preparedMode = editorMode;
          navigation->m_installPending = true;
        }
      }
    }
    // Do not hold the normalizer guard across installation: nested changes need Preserve.
    setTextCursor(cursor);
    if (navigation) {
      // A no-op installation may not emit cursorPositionChanged.
      navigation->m_installPending = false;
    }
    return true;
  }

  if (isReadOnly()) {
    return false;
  }
  if (p_event == QKeySequence::DeleteStartOfWord) {
    operation = QTextCursor::PreviousWord;
  } else if (p_event == QKeySequence::DeleteEndOfWord) {
    operation = QTextCursor::NextWord;
  } else if (p_event == QKeySequence::DeleteEndOfLine) {
    operation = QTextCursor::EndOfBlock;
  } else if (p_event == QKeySequence::Delete) {
    operation = QTextCursor::NextCharacter;
  } else if (p_event->key() == Qt::Key_Backspace && !(p_event->modifiers() & ~Qt::ShiftModifier)) {
    operation = QTextCursor::PreviousCharacter;
  } else {
    return false;
  }
  if (!cursor.hasSelection()) {
    const bool character =
        operation == QTextCursor::NextCharacter || operation == QTextCursor::PreviousCharacter;
    if (!character || !moveCursorInProjection(cursor, operation, QTextCursor::KeepAnchor)) {
      cursor.movePosition(operation, QTextCursor::KeepAnchor);
    } else if (!cursor.hasSelection()) {
      // A projected boundary has no visible character to delete. Native fallback
      // would instead delete the hidden source immediately behind the caret.
      return true;
    }
  }
  if (!replaceTextInProjection(cursor, {})) {
    // The temporary selection was never installed; Qt still sees the original caret.
    return false;
  }
  setTextCursor(cursor);
  return true;
}

void VTextEdit::removeSelectedText() {
  const auto &selection = m_selections.getSelection();
  if (isReadOnly() || !selection.isValid()) {
    return;
  }

  int start = selection.start();
  int end = selection.end();
  expandSelectionInProjection(start, end);
  auto cursor = textCursor();
  if (cursor.selectionStart() != start || cursor.selectionEnd() != end) {
    cursor.setPosition(start);
    cursor.setPosition(end, QTextCursor::KeepAnchor);
  }
  if (!replaceTextInProjection(cursor, {})) {
    cursor.removeSelectedText();
  }
  if (textCursor().position() != cursor.position() || textCursor().anchor() != cursor.anchor()) {
    setTextCursor(cursor);
  } else {
    ensureCursorVisible();
  }
}

void VTextEdit::cut() {
  if (m_cursorProjectionEnabled && !isReadOnly() && hasSelection()) {
#ifndef QT_NO_CLIPBOARD
    if (QMimeData *mimeData = createMimeDataFromSelection()) {
      QApplication::clipboard()->setMimeData(mimeData);
    }
#endif
    removeSelectedText();
    return;
  }
  QTextEdit::cut();
}

QMenu *VTextEdit::createStandardContextMenu() { return createStandardContextMenu(QPoint()); }

QMenu *VTextEdit::createStandardContextMenu(const QPoint &p_position) {
  QMenu *menu = p_position.isNull() ? QTextEdit::createStandardContextMenu()
                                    : QTextEdit::createStandardContextMenu(p_position);
  if (menu && m_cursorProjectionEnabled) {
    for (QAction *action : menu->actions()) {
      if (action->objectName() == QLatin1String("edit-cut")) {
        QObject::disconnect(action, &QAction::triggered, nullptr, nullptr);
        connect(action, &QAction::triggered, this, &VTextEdit::cut);
      } else if (action->objectName() == QLatin1String("edit-delete")) {
        QObject::disconnect(action, &QAction::triggered, nullptr, nullptr);
        connect(action, &QAction::triggered, this, &VTextEdit::removeSelectedText);
      }
    }
  }
  return menu;
}

QString VTextEdit::getSelectedText(const Selection &p_selection) const {
  if (!p_selection.isValid()) {
    return QString();
  }

  auto cursor = textCursor();
  cursor.setPosition(p_selection.start());
  cursor.setPosition(p_selection.end(), QTextCursor::KeepAnchor);
  return cursor.selectedText();
}

void VTextEdit::setOverriddenSelection(int p_start, int p_end) {
  Selection newSelection(p_start, p_end);
  if (newSelection == m_selections.m_overriddenSelection) {
    return;
  }

  m_selections.m_overriddenSelection = newSelection;
  if (m_cursorProjectionEnabled) {
    normalizeCursorInProjection();
  }
  m_selectionChangedByOverride = true;
  emit selectionChanged();
}

void VTextEdit::clearOverriddenSelection() {
  if (m_selections.m_overriddenSelection.isValid()) {
    m_selections.m_overriddenSelection.clear();
    emit selectionChanged();
  }
}

QString VTextEdit::getTextByRange(int p_start, int p_end) const {
  auto doc = document();

  p_start = qMax(0, p_start);
  p_end = qMin(p_end, doc->characterCount());

  QString res;
  while (p_start < p_end) {
    res += doc->characterAt(p_start);
    ++p_start;
  }

  return res;
}

void VTextEdit::updateCursorWidth() {
  m_updateCursorWidthTimer->start(c_updateCursorWidthTimerInterval);
}

void VTextEdit::setCursorWidth(int p_width) {
  if (m_steadyCursorWidth >= 0) {
    m_steadyCursorWidth = p_width;
    updateSteadyCursor();
  } else {
    QTextEdit::setCursorWidth(p_width);
    emit cursorWidthChanged();
  }
}

void VTextEdit::setPlaceholderText(const QString &p_text) {
  if (m_placeholderText == p_text) {
    return;
  }
  m_placeholderText = p_text;
  if (!QTextEdit::placeholderText().isEmpty()) {
    QTextEdit::setPlaceholderText(QString());
  }
  if (document() && document()->isEmpty()) {
    viewport()->update();
  }
}

QString VTextEdit::placeholderText() const { return m_placeholderText; }

void VTextEdit::ensureCursorVisible() {
  const bool viewportFocused = isViewportWidgetFocused();
  if (textEditScrollLog().isDebugEnabled()) {
    const QScrollBar *vbar = verticalScrollBar();
    const QScrollBar *hbar = horizontalScrollBar();
    qCDebug(textEditScrollLog) << "ensureCursorVisible" << describeWidget(this)
                               << "viewportWidgetFocused=" << viewportFocused
                               << "focus=" << describeWidget(QApplication::focusWidget())
                               << "cursorPos=" << textCursor().position()
                               << "cursorBlock=" << textCursor().blockNumber()
                               << "vbar=" << (vbar ? vbar->value() : -1) << "/"
                               << (vbar ? vbar->maximum() : -1)
                               << "hbar=" << (hbar ? hbar->value() : -1) << "/"
                               << (hbar ? hbar->maximum() : -1);
  }
  if (viewportFocused) {
    return;
  }
  QTextEdit::ensureCursorVisible();
}

void VTextEdit::installVisibilityRequestFilter() {
  const int slotIdx = metaObject()->indexOfSlot(
      QMetaObject::normalizedSignature("handleControlVisibilityRequest(QRectF)"));
  if (slotIdx < 0) {
    qWarning() << "VTextEdit: handleControlVisibilityRequest slot not found";
    return;
  }
  const QMetaMethod slotMethod = metaObject()->method(slotIdx);
  const QByteArray sig = QMetaObject::normalizedSignature("visibilityRequest(QRectF)");

  for (QObject *child : children()) {
    if (!child || !child->metaObject()) {
      continue;
    }
    const int sigIdx = child->metaObject()->indexOfSignal(sig.constData());
    if (sigIdx < 0) {
      continue;
    }
    const QMetaMethod sigMethod = child->metaObject()->method(sigIdx);
    if (!QObject::disconnect(child, sigMethod, this, QMetaMethod())) {
      qWarning() << "VTextEdit: failed to disconnect QWidgetTextControl::visibilityRequest";
      return;
    }
    if (!QObject::connect(child, sigMethod, this, slotMethod, Qt::DirectConnection)) {
      qWarning() << "VTextEdit: failed to connect handleControlVisibilityRequest";
      return;
    }
    qCDebug(textEditScrollLog) << "installVisibilityRequestFilter installed on"
                               << describeWidget(this)
                               << "control=" << child->metaObject()->className();
    return;
  }
  qWarning() << "VTextEdit: QWidgetTextControl child with visibilityRequest(QRectF) not found";
}

void VTextEdit::handleControlVisibilityRequest(const QRectF &p_rect) {
  const bool viewportFocused = isViewportWidgetFocused();
  QScrollBar *hbar = horizontalScrollBar();
  QScrollBar *vbar = verticalScrollBar();
  const QRect rect = p_rect.toRect();
  QWidget *vp = viewport();

  if (viewportFocused) {
    qCDebug(textEditScrollLog) << "visibilityRequest SKIPPED" << describeWidget(this)
                               << "focus=" << describeWidget(QApplication::focusWidget())
                               << "rect=" << rect << "vbar=" << (vbar ? vbar->value() : -1) << "/"
                               << (vbar ? vbar->maximum() : -1);
    return;
  }

  if (!vp) {
    return;
  }

  const int vBefore = vbar ? vbar->value() : -1;
  const int hBefore = hbar ? hbar->value() : -1;

  // Mirror QTextEditPrivate::ensureVisible(const QRectF &rect): refresh stale
  // scrollbar ranges before computing visibility, and handle horizontal before
  // vertical (including negative rect.x() values such as -1 from Qt's 5px caret
  // padding at the 4px document margin).
  const bool needVRefresh =
      vbar && vbar->isVisible() && rect.bottom() >= vbar->maximum() + vp->height();
  const bool needHRefresh =
      hbar && hbar->isVisible() && rect.right() >= hbar->maximum() + vp->width();
  if (needVRefresh || needHRefresh) {
    if (auto *doc = document()) {
      if (auto *layout = doc->documentLayout()) {
        const QSize docSize = layout->documentSize().toSize();
        if (needVRefresh) {
          const int maxV = qMax(0, docSize.height() - vp->height());
          if (maxV > vbar->maximum()) {
            vbar->setRange(0, maxV);
          }
        }
        if (needHRefresh) {
          const int maxH = qMax(0, docSize.width() - vp->width());
          if (maxH > hbar->maximum()) {
            hbar->setRange(0, maxH);
          }
        }
      }
    }
  }

  const int hOffset =
      hbar ? (isRightToLeft() ? (hbar->maximum() - hbar->value()) : hbar->value()) : 0;
  const int vOffset = vbar ? vbar->value() : 0;
  const QRect visible(hOffset, vOffset, vp->width(), vp->height());

  if (hbar) {
    if (rect.x() < visible.x()) {
      const int x = rect.x();
      hbar->setValue(isRightToLeft() ? (hbar->maximum() - x) : x);
    } else if (rect.x() + rect.width() > visible.x() + visible.width()) {
      const int x = rect.x() + rect.width() - visible.width();
      hbar->setValue(isRightToLeft() ? (hbar->maximum() - x) : x);
    }
  }

  if (vbar) {
    if (rect.y() < visible.y()) {
      vbar->setValue(rect.y());
    } else if (rect.y() + rect.height() > visible.y() + visible.height()) {
      vbar->setValue(rect.y() + rect.height() - visible.height());
    }
  }

  if (textEditScrollLog().isDebugEnabled()) {
    const int vAfter = vbar ? vbar->value() : -1;
    const int hAfter = hbar ? hbar->value() : -1;
    if (vAfter != vBefore || hAfter != hBefore) {
      qCDebug(textEditScrollLog) << "visibilityRequest SCROLLED" << describeWidget(this)
                                 << "focus=" << describeWidget(QApplication::focusWidget())
                                 << "rect=" << rect << "visible=" << visible << "vbar:" << vBefore
                                 << "->" << vAfter << "/" << (vbar ? vbar->maximum() : -1)
                                 << "hbar:" << hBefore << "->" << hAfter << "/"
                                 << (hbar ? hbar->maximum() : -1);
    }
  }
}

void VTextEdit::checkCenterCursor() {
  const bool mouseButtonDown = QGuiApplication::mouseButtons() != Qt::NoButton;
  if (mouseButtonDown || m_centerCursor == CenterCursor::NeverCenter || isViewportWidgetFocused()) {
    return;
  }

  auto vbar = verticalScrollBar();
  if (!vbar || vbar->maximum() == vbar->minimum()) {
    return;
  }

  QRect cRect = this->cursorRect();
  QRect vRect = viewport()->rect();
  int targetCenter = vRect.center().y();
  if (m_centerCursor == CenterCursor::CenterOnBottom) {
    targetCenter = vRect.height() / 4 * 3;
    if (cRect.center().y() < targetCenter && cRect.top() > 0) {
      // No need to center the cursor.
      return;
    }
  }

  int offset = targetCenter - cRect.center().y();
  const int before = vbar->value();
  vbar->setValue(before - offset);
  if (vbar->value() != before) {
    qCDebug(textEditScrollLog) << "checkCenterCursor SCROLLED" << describeWidget(this)
                               << "focus=" << describeWidget(QApplication::focusWidget())
                               << "vbar:" << before << "->" << vbar->value() << "cRect=" << cRect
                               << "vRect=" << vRect;
  }
}

bool VTextEdit::isViewportWidgetFocused() const {
  // A widget embedded into the viewport (in-place preview or floating block
  // widget) may also open Qt::Popup windows (e.g. QComboBox dropdown or
  // QCompleter popup) whose focusWidget() lives inside a top-level popup window.
  // Walk parentWidget() across window boundaries so popup focus is recognized
  // as belonging to the viewport child without matching the editor itself.
  QWidget *w = QApplication::focusWidget();
  QWidget *vp = viewport();
  while (w) {
    if (w == vp) {
      return false;
    }
    QWidget *parent = w->parentWidget();
    if (parent == vp) {
      return true;
    }
    w = parent;
  }
  return false;
}

void VTextEdit::setCenterCursor(CenterCursor p_centerCursor) {
  if (m_centerCursor != p_centerCursor) {
    m_centerCursor = p_centerCursor;
    checkCenterCursor();
  }
}

void VTextEdit::setMaxContentWidth(int p_width) {
  m_maxContentWidth = p_width;
  updateContentWidthMargins();
}

int VTextEdit::maxContentWidth() const { return m_maxContentWidth; }

void VTextEdit::updateContentWidthMargins() {
  if (m_maxContentWidth <= 0) {
    // Disabled — reset to zero margins.
    setViewportMargins(0, 0, 0, 0);
    return;
  }

  // Available width = current viewport width + existing left/right margins
  // (because viewport width is already reduced by any previous margins).
  const auto margins = viewportMargins();
  const int availableWidth =
      viewport()->width() + static_cast<int>(margins.left()) + static_cast<int>(margins.right());

  const int totalMargin = availableWidth - m_maxContentWidth;

  // Apply 20px minimum threshold per side (40px total minimum).
  if (totalMargin < 40) {
    setViewportMargins(0, 0, 0, 0);
    return;
  }

  const int sideMargin = totalMargin / 2;
  setViewportMargins(sideMargin, 0, totalMargin - sideMargin, 0);
}

void VTextEdit::setExpandTab(bool p_enable) { m_expandTab = p_enable; }

bool VTextEdit::isTabExpanded() const { return m_expandTab; }

void VTextEdit::setAutoBracketsEnabled(bool p_enable) { m_autoBracketsEnabled = p_enable; }

void VTextEdit::setTabStopWidthInSpaces(int p_spaces) {
  Q_ASSERT(p_spaces > 0);
  m_tabStopWidthInSpaces = p_spaces;

  if (m_spaceWidth < 0.001) {
    m_spaceWidth = QFontMetricsF(font()).horizontalAdvance(QLatin1Char(' '));
  }

  setTabStopDistance(m_spaceWidth * m_tabStopWidthInSpaces);
}

int VTextEdit::getTabStopWidthInSpaces() const { return m_tabStopWidthInSpaces; }

void VTextEdit::setSpaceWidth(qreal p_width) {
  m_spaceWidth = p_width;

  setTabStopDistance(m_spaceWidth * m_tabStopWidthInSpaces);
}

bool VTextEdit::handleKeyTab(QKeyEvent *p_event) {
  if (isReadOnly()) {
    return false;
  }

  const int modifiers = p_event->modifiers();
  bool handled = false;

  emit preKeyTab(modifiers, &handled);

  if (handled) {
    return true;
  }

  if (modifiers == Qt::NoModifier) {
    bool shouldIndentBlock = false;
    auto cursor = textCursor();
    if (cursor.hasSelection()) {
      shouldIndentBlock = true;
    } else {
      auto block = cursor.block();
      if (!TextEditUtils::isEmptyBlock(block) &&
          TextEditUtils::fetchIndentation(block) == cursor.positionInBlock()) {
        // Cursor at the first non-space of block.
        shouldIndentBlock = true;
      }
    }

    if (shouldIndentBlock) {
      TextEditUtils::indentBlocks(this, !m_expandTab, m_tabStopWidthInSpaces, true);
    } else {
      // Insert Tab or spaces.
      if (m_expandTab) {
        cursor.insertText(QString(m_tabStopWidthInSpaces, QLatin1Char(' ')));
      } else {
        cursor.insertText(QStringLiteral("\t"));
      }
      setTextCursor(cursor);
    }

    return true;
  }

  return false;
}

bool VTextEdit::handleKeyBacktab(QKeyEvent *p_event) {
  if (isReadOnly()) {
    return false;
  }

  const int modifiers = p_event->modifiers();
  bool handled = false;

  emit preKeyBacktab(modifiers, &handled);

  if (handled) {
    return true;
  }

  if (modifiers == Qt::ShiftModifier) {
    TextEditUtils::indentBlocks(this, !m_expandTab, m_tabStopWidthInSpaces, false);
    return true;
  }

  return false;
}

bool VTextEdit::canInsertFromMimeData(const QMimeData *p_source) const {
  bool allowed = false;
  bool handled = false;
  emit const_cast<VTextEdit *>(this)->canInsertFromMimeDataRequested(p_source, &handled, &allowed);
  if (!handled) {
    return QTextEdit::canInsertFromMimeData(p_source);
  } else {
    return allowed;
  }
}

void VTextEdit::insertFromMimeData(const QMimeData *p_source) {
  bool handled = false;
  emit insertFromMimeDataRequested(p_source, &handled);

  if (!handled) {
    insertFromMimeDataOfBase(p_source);
  }
}

void VTextEdit::insertFromMimeDataOfBase(const QMimeData *p_source) {
  auto cursor = textCursor();
  if (cursor.hasSelection() && p_source->hasText() && (!acceptRichText() || !p_source->hasHtml()) &&
      replaceTextInProjection(cursor, p_source->text())) {
    setTextCursor(cursor);
    return;
  }
  QTextEdit::insertFromMimeData(p_source);
}

QMimeData *VTextEdit::createMimeDataFromSelection() const {
  QMimeData *mimeData = nullptr;
  // Build MIME data from the effective selection whenever it differs from the
  // raw QTextCursor selection (e.g. Vi inclusive overridden selection or
  // concealed-marker boundary expansion).
  const auto &rawSelection = m_selections.getSelection();
  Selection selection = rawSelection;
  if (selection.isValid()) {
    int start = selection.start();
    int end = selection.end();
    if (expandSelectionInProjection(start, end)) {
      selection = Selection(start, end);
    }
  }
  const auto current = textCursor();
  if (selection.isValid() &&
      (!current.hasSelection() || selection.start() != current.selectionStart() ||
       selection.end() != current.selectionEnd())) {
    mimeData = new QMimeData();
    // Preserve the rich flavour as well, matching what
    // QTextEdit::createMimeDataFromSelection() would provide.
    QTextCursor cursor(document());
    cursor.setPosition(selection.start());
    cursor.setPosition(selection.end(), QTextCursor::KeepAnchor);
    mimeData->setHtml(cursor.selection().toHtml());
    // QTextCursor::selectedText() encodes block boundaries as U+2029
    // paragraph separators; normalize them to newlines like the default
    // QTextEdit path does, so multi-line copies paste correctly.
    QString text = getSelectedText(selection);
    text.replace(QChar(QChar::ParagraphSeparator), QLatin1Char('\n'));
    mimeData->setText(text);
  } else {
    mimeData = QTextEdit::createMimeDataFromSelection();
  }
  emit const_cast<VTextEdit *>(this)->createMimeDataFromSelectionRequested(mimeData);
  return mimeData;
}

void VTextEdit::contextMenuEvent(QContextMenuEvent *p_event) {
  bool handled = false;
  QScopedPointer<QMenu> menu;
  emit contextMenuEventRequested(p_event, &handled, &menu);
  if (handled) {
    p_event->accept();
    if (menu) {
      // Track menu with QPointer so if an action (e.g. a modal dialog) destroys
      // this widget while menu->exec() is on the stack, we do not double-delete
      // the already-destroyed child QMenu when the local QScopedPointer unwinds.
      QPointer<QMenu> rawMenu(menu.take());
      rawMenu->exec(p_event->globalPos());
      if (rawMenu) {
        delete rawMenu;
      }
    }
  } else {
    QPointer<QMenu> rawMenu(createStandardContextMenu(p_event->pos()));
    if (rawMenu) {
      rawMenu->exec(p_event->globalPos());
      if (rawMenu) {
        delete rawMenu;
      }
    }
  }
}

QVariant VTextEdit::inputMethodQuery(Qt::InputMethodQuery p_query) const {
  if (p_query == Qt::ImEnabled) {
    return isInputMethodEnabled();
  }

  return QTextEdit::inputMethodQuery(p_query);
}

void VTextEdit::setInputMethodEnabled(bool p_enabled) {
  if (m_inputMethodEnabled != p_enabled) {
    m_inputMethodEnabled = p_enabled;
    m_inputMethodDisabledAfterLeaderKey = false;

    resetInputMethod();
  }
}

void VTextEdit::resetInputMethod() {
  QInputMethod *im = QGuiApplication::inputMethod();
  im->reset();
  // Ask input method to query current state, which will call
  // inputMethodQuery().
  im->update(Qt::ImEnabled);
}

void VTextEdit::forceInputMethodDisabled(bool p_force) {
  if (s_forceInputMethodDisabled != p_force) {
    s_forceInputMethodDisabled = p_force;

    resetInputMethod();
  }
}

bool VTextEdit::isInputMethodEnabled() const {
  return m_inputMethodEnabled && !s_forceInputMethodDisabled;
}

bool VTextEdit::handleOpeningBracket(const QChar &p_open, const QChar &p_close) {
  if (isReadOnly() || !m_autoBracketsEnabled) {
    return false;
  }

  auto cursor = textCursor();
  if (cursor.hasSelection()) {
    int start = cursor.selectionStart();
    int end = cursor.selectionEnd();
    if (expandSelectionInProjection(start, end)) {
      cursor.setPosition(start);
      cursor.setPosition(end, QTextCursor::KeepAnchor);
    }
  }

  // Wrap the selected text. 'text' -> '(text)'.
  const auto selText = cursor.selectedText();
  if (!selText.isEmpty()) {
    const auto newText = p_open + selText + p_close;
    cursor.insertText(newText);
    setTextCursor(cursor);
    return true;
  }

  if (p_open == QLatin1Char('\'') || p_open == QLatin1Char('"')) {
    // For ' and ", we only handle selection text.
    return false;
  }

  cursor.beginEditBlock();
  cursor.insertText(p_open);
  cursor.insertText(p_close);
  cursor.movePosition(QTextCursor::PreviousCharacter);
  cursor.endEditBlock();
  setTextCursor(cursor);
  return true;
}

bool VTextEdit::handleClosingBracket(const QChar &p_open, const QChar &p_close) {
  Q_UNUSED(p_open);

  if (isReadOnly() || !m_autoBracketsEnabled) {
    return false;
  }

  auto cursor = textCursor();
  if (cursor.hasSelection()) {
    return false;
  }

  const int pib = cursor.positionInBlock();
  const auto text = cursor.block().text();

  if (pib >= text.length()) {
    return false;
  }

  const auto curChar = text.at(pib);
  if (curChar != p_close) {
    return false;
  }

#if 0
    if (p_open == QLatin1Char('\'') || p_open == QLatin1Char('"')) {
        if (TextUtils::isEscaped(text, pib)) {
            return false;
        }
    }
#endif

  // Move cursor and no enter.
  cursor.movePosition(QTextCursor::NextCharacter);
  setTextCursor(cursor);
  return true;
}

bool VTextEdit::handleBracketRemoval() {
  if (isReadOnly() || !m_autoBracketsEnabled) {
    return false;
  }

  auto cursor = textCursor();
  if (cursor.hasSelection()) {
    return false;
  }

  const int pib = cursor.positionInBlock();
  const auto text = cursor.block().text();

  if (pib == 0 || pib >= text.length()) {
    return false;
  }

  const auto opening = text[pib - 1];
  if (matchingClosingBracket(opening) != text[pib]) {
    return false;
  }

#if 0
    // Check if the opening bracket is escaped.
    if (opening == QLatin1Char('\'') || opening == QLatin1Char('"')) {
        if (TextUtils::isEscaped(text, pib - 1)) {
            return false;
        }
    }
#endif

  auto removal = cursor;
  removal.movePosition(QTextCursor::PreviousCharacter);
  removal.movePosition(QTextCursor::NextCharacter, QTextCursor::KeepAnchor, 2);
  if (replaceTextInProjection(removal, {})) {
    setTextCursor(removal);
    return true;
  }

  cursor.beginEditBlock();
  cursor.deletePreviousChar();
  cursor.deleteChar();
  cursor.endEditBlock();
  if (textCursor().position() != cursor.position() || textCursor().anchor() != cursor.anchor()) {
    setTextCursor(cursor);
  } else {
    ensureCursorVisible();
  }

  return true;
}

QChar VTextEdit::matchingClosingBracket(const QChar &p_open) {
  if (p_open == QLatin1Char('(')) {
    return QLatin1Char(')');
  } else if (p_open == QLatin1Char('[')) {
    return QLatin1Char(']');
  } else if (p_open == QLatin1Char('{')) {
    return QLatin1Char('}');
  }
#if 0
    else if (p_open == QLatin1Char('\'')) {
        return QLatin1Char('\'');
    }
    else if (p_open == QLatin1Char('"')) {
        return QLatin1Char('"');
    }
#endif

  return QChar();
}

namespace {
// Qt stores the first block's character format outside the text fragments, so
// setBlockCharFormat() has no native undo record for that block alone.
class FirstBlockCharFormatUndo final : public QAbstractUndoItem {
public:
  FirstBlockCharFormatUndo(QTextDocument *p_doc, const QTextCharFormat &p_before,
                           const QTextCharFormat &p_after)
      : m_doc(p_doc), m_before(p_before), m_after(p_after) {}

  void undo() Q_DECL_OVERRIDE { QTextCursor(m_doc).setBlockCharFormat(m_before); }
  void redo() Q_DECL_OVERRIDE { QTextCursor(m_doc).setBlockCharFormat(m_after); }

private:
  QTextDocument *m_doc;
  QTextCharFormat m_before;
  QTextCharFormat m_after;
};

void insertParagraph(QTextCursor &p_cursor, VTextEdit::BlockInsertion p_placement,
                     bool p_allowHeadingExit) {
  const bool above = p_placement == VTextEdit::BlockInsertion::Above;
  if (p_allowHeadingExit && !p_cursor.hasSelection() && (above || p_cursor.atBlockEnd())) {
    auto blockFormat = p_cursor.blockFormat();
    if (blockFormat.headingLevel() > 0) {
      auto charFormat = above ? p_cursor.blockCharFormat() : p_cursor.charFormat();
      if (above) {
        // Splitting at the start leaves the heading text in the second block.
        p_cursor.insertBlock(blockFormat, charFormat);
        p_cursor.movePosition(QTextCursor::PreviousBlock);
      }
      blockFormat.clearProperty(QTextFormat::HeadingLevel);
      charFormat.clearProperty(QTextFormat::FontWeight);
      charFormat.clearProperty(QTextFormat::FontSizeAdjustment);
      if (above) {
        p_cursor.setBlockFormat(blockFormat);
        const auto before = p_cursor.blockCharFormat();
        if (before != charFormat) {
          auto *doc = p_cursor.document();
          if (p_cursor.atStart() && doc->isUndoRedoEnabled()) {
            doc->appendUndoItem(new FirstBlockCharFormatUndo(doc, before, charFormat));
          }
          p_cursor.setBlockCharFormat(charFormat);
        }
      } else {
        p_cursor.insertBlock(blockFormat, charFormat);
      }
      return;
    }
  }
  p_cursor.insertBlock();
  if (above) {
    p_cursor.movePosition(QTextCursor::PreviousBlock);
  }
}
} // namespace

bool VTextEdit::openLine(BlockInsertion p_placement, bool p_autoIndent) {
  Q_ASSERT(p_placement != BlockInsertion::Split);
  if (p_placement == BlockInsertion::Split || isReadOnly()) {
    return false;
  }

  if (p_autoIndent) {
    bool handled = false;
    emit openLineRequested(p_placement, &handled);
    if (handled) {
      return true;
    }
  }

  auto cursor = textCursor();
  cursor.clearSelection();
  const bool above = p_placement == BlockInsertion::Above;
  const auto indentation =
      p_autoIndent && above ? TextUtils::fetchIndentationSpaces(cursor.block().text()) : QString();
  cursor.movePosition(above ? QTextCursor::StartOfBlock : QTextCursor::EndOfBlock);
  cursor.beginEditBlock();
  insertParagraph(cursor, p_placement, acceptRichText());
  if (above) {
    if (!indentation.isEmpty()) {
      cursor.insertText(indentation);
    }
  } else if (p_autoIndent) {
    AutoIndentHelper::autoIndent(cursor, !m_expandTab, m_tabStopWidthInSpaces);
  }
  cursor.endEditBlock();
  setTextCursor(cursor);
  return true;
}

bool VTextEdit::handleKeyReturn(QKeyEvent *p_event) {
  if (isReadOnly()) {
    return false;
  }

  auto modifiers = p_event->modifiers();
  // Remove KeypadModifier for Key_Enter.
  modifiers &= ~Qt::KeypadModifier;
  bool changed = false;
  bool handled = false;

  emit preKeyReturn(modifiers, &changed, &handled);

  if (handled) {
    return true;
  }

  if (!changed && modifiers != Qt::NoModifier) {
    // Shift+Return by default will insert a soft line within a block.
    // It will complicate things. Disable it by default.
    // Ctrl+Return by default will do nothing.
    return true;
  }

  auto cursor = textCursor();
  if (cursor.hasSelection()) {
    int start = cursor.selectionStart();
    int end = cursor.selectionEnd();
    if (expandSelectionInProjection(start, end)) {
      cursor.setPosition(start);
      cursor.setPosition(end, QTextCursor::KeepAnchor);
    }
  }
  if (changed) {
    cursor.joinPreviousEditBlock();
  } else {
    cursor.beginEditBlock();
  }

  insertParagraph(cursor, BlockInsertion::Split, acceptRichText() && modifiers == Qt::NoModifier);
  AutoIndentHelper::autoIndent(cursor, !m_expandTab, m_tabStopWidthInSpaces);

  cursor.endEditBlock();
  setTextCursor(cursor);

  emit postKeyReturn(modifiers);

  return true;
}

void VTextEdit::setLeaderKeyToSkip(int p_key, Qt::KeyboardModifiers p_modifiers) {
  m_leaderKeyToSkip.m_key = p_key;
  m_leaderKeyToSkip.m_modifiers = p_modifiers;
}

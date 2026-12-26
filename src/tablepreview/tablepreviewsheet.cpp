#include "tablepreviewsheet.h"

#include <QAbstractTextDocumentLayout>
#include <QAction>
#include <QActionGroup>
#include <QApplication>
#include <QClipboard>
#include <QContextMenuEvent>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFocusEvent>
#include <QFont>
#include <QFontMetricsF>
#include <QFormLayout>
#include <QGuiApplication>
#include <QHelpEvent>
#include <QInputMethod>
#include <QKeyEvent>
#include <QLabel>
#include <QMenu>
#include <QMimeData>
#include <QMouseEvent>
#include <QPainter>
#include <QPalette>
#include <QPushButton>
#include <QScopeGuard>
#include <QScopedValueRollback>
#include <QScrollBar>
#include <QSet>
#include <QSpinBox>
#include <QStringList>
#include <QStyle>
#include <QTextBlock>
#include <QTextBlockFormat>
#include <QTextCharFormat>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextFragment>
#include <QTextFrame>
#include <QTextLayout>
#include <QTextTable>
#include <QTextTableCell>
#include <QTimer>
#include <QToolTip>
#include <QUrl>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <QtMath>

#include <algorithm>
#include <functional>

#include "tablepreviewinputmode.h"
#include <inputmode/abstractinputmode.h>
#include <inputmode/abstractinputmodefactory.h>
#include <inputmode/inputmodemgr.h>
#include <markdowneditor/markdowntablepreviewadapter.h>
#include <markdowneditor/previewlogging.h>
#include <texteditor/extraselectionmgr.h>
#include <texteditor/inputmodestatuswidget.h>
#include <vtextedit/vmarkdowneditor.h>

using namespace vte;
using namespace vte::table;

// ---------------------------------------------------------------------------
// TablePreviewSheet
// ---------------------------------------------------------------------------

namespace {
// Whether @p_text holds anything a cell could keep once every line separator
// has been taken out of it.
bool hasCellContent(const QString &p_text) {
  for (int i = 0; i < p_text.size(); ++i) {
    if (!isLineSeparator(p_text.at(i).unicode())) {
      return true;
    }
  }

  return false;
}

// Every separator the serializer rejects, collapsed into a single space, so a
// pasted paragraph still lands in the cell as the one line a table row is.
QString sanitizeForCell(const QString &p_text) {
  QString result;
  result.reserve(p_text.size());

  bool afterSeparator = false;
  for (int i = 0; i < p_text.size(); ++i) {
    const QChar ch = p_text.at(i);
    if (isLineSeparator(ch.unicode())) {
      // One space for a whole run, so a CRLF pair and a blank line between two
      // paragraphs both come out as a single gap.
      if (!afterSeparator) {
        result.append(QLatin1Char(' '));
      }
      afterSeparator = true;
      continue;
    }

    afterSeparator = false;
    result.append(ch);
  }

  return result;
}
} // namespace

TablePreviewSheet::TablePreviewSheet(QWidget *p_parent) : VTextEdit(p_parent) {
  setFrameShape(QFrame::NoFrame);
  setLineWrapMode(QTextEdit::WidgetWidth);
  // The sheet renders at its full natural height, so there is never anything
  // to scroll to: the editor underneath owns the whole vertical axis.
  setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
  setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
  setAcceptRichText(false);
  // WordWrap alone cannot break an unbroken token and would leave a long URL
  // or identifier overflowing its column, which with no horizontal scrolling
  // means unreachable. QTextEdit applies its own mode to whatever document it
  // is given, so this has to be stated here as well as on the document.
  setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
  // Tab is intercepted in keyPressEvent() before Qt's focus chain sees it.
  setTabChangesFocus(false);
  setFocusPolicy(Qt::StrongFocus);

  // A cell holds raw markup, so VTextEdit's auto-bracket completion would
  // silently edit the source the user is typing - '(' becoming '()' inside a
  // half-written link is exactly the wrong help.
  setAutoBracketsEnabled(false);
  // Both are already the VTextEdit defaults; stated so a later change to those
  // defaults cannot quietly give the sheet a content-width margin (which would
  // narrow the band the host measured) or a scroll-to-centre (which has
  // nothing to scroll and would fight the editor's own viewport).
  setMaxContentWidth(0);
  setCenterCursor(CenterCursor::NeverCenter);

  QSizePolicy policy(QSizePolicy::Expanding, QSizePolicy::Preferred);
  policy.setHeightForWidth(true);
  setSizePolicy(policy);

  connect(this, &QTextEdit::cursorPositionChanged, this,
          &TablePreviewSheet::handleCursorPositionChanged);
  connect(this, &QTextEdit::selectionChanged, this, &TablePreviewSheet::handleSelectionChanged);

  m_selectedTextHighlightTimer = new QTimer(this);
  m_selectedTextHighlightTimer->setSingleShot(true);
  m_selectedTextHighlightTimer->setInterval(300);
  connect(m_selectedTextHighlightTimer, &QTimer::timeout, this,
          [this]() { emit selectedTextHighlightChanged(selectedTextForHighlight()); });

  m_highlightRefreshTimer = new QTimer(this);
  m_highlightRefreshTimer->setSingleShot(true);
  m_highlightRefreshTimer->setInterval(300);
  connect(m_highlightRefreshTimer, &QTimer::timeout, this,
          &TablePreviewSheet::updateSelectedTextHighlights);
}

void TablePreviewSheet::setTableDocument(TablePreviewDocument *p_document) {
  m_document = p_document;
  if (!p_document || !p_document->document()) {
    return;
  }

  // QTextEdit only takes ownership of a document it parented itself, and this
  // one belongs to TablePreviewDocument.
  // The one legitimate document swap: the sheet's own binding. Qualified so it
  // reaches the base implementation rather than the refusing shadow below,
  // which exists to stop an EXTERNAL caller from replacing the document.
  const int prevCw = cursorWidth();
  const int cw = prevCw > 0
                     ? prevCw
                     : qMax(1, style()->pixelMetric(QStyle::PM_TextCursorWidth, nullptr, this));
  VTextEdit::setDocument(p_document->document());
  setCursorProjectionEnabled(p_document->hasPersistentConcealment());
  if (auto *layout = p_document->documentLayout()) {
    installEventFilter(layout);
    layout->setCursorWidth(cw);
    QTextEdit::setCursorWidth(cw);
    connect(this, &VTextEdit::cursorWidthChanged, layout,
            [this, layout]() { layout->setCursorWidth(cursorWidth()); });
    connect(layout, &TextDocumentLayout::concealmentChanged, this, &VTextEdit::updateCursorWidth);
    connect(this, &VTextEdit::cursorMoveRequested, this,
            [this, layout](QTextCursor *p_cursor, QTextCursor::MoveOperation p_operation,
                           QTextCursor::MoveMode p_mode, int p_count, bool *p_handled) {
              if (*p_handled || m_applyingConcealReplace || !m_document ||
                  !m_document->isIntact()) {
                return;
              }
              const auto curCell = m_document->table()->cellAt(*p_cursor);
              QTextCursor moved(*p_cursor);
              if (layout->movePersistentConcealCursor(moved, p_operation, p_mode, p_count)) {
                const auto dstCell = m_document->table()->cellAt(moved);
                if (curCell.isValid() && dstCell.isValid() && curCell.row() == dstCell.row() &&
                    curCell.column() == dstCell.column()) {
                  *p_cursor = moved;
                  *p_handled = true;
                } else if (curCell.isValid()) {
                  const int clamped =
                      qBound(curCell.firstPosition(), moved.position(), curCell.lastPosition());
                  const int normalized =
                      qBound(curCell.firstPosition(),
                             layout->normalizePersistentConcealPosition(clamped, false),
                             curCell.lastPosition());
                  moved.setPosition(normalized, p_mode);
                  *p_cursor = moved;
                  *p_handled = true;
                }
              }
            });
    connect(this, &VTextEdit::cursorNormalizationRequested, this,
            [this, layout](QTextCursor *p_cursor, bool p_onCharacter, bool p_preferInside) {
              if (m_applyingConcealReplace) {
                return;
              }
              using Affinity = TextDocumentLayout::ConcealCursorAffinity;
              const int position = layout->normalizePersistentConcealPosition(
                  p_cursor->position(), p_onCharacter,
                  p_preferInside ? Affinity::PreferInside : Affinity::Preserve);
              if (position != p_cursor->position()) {
                p_cursor->setPosition(position, p_cursor->hasSelection() ? QTextCursor::KeepAnchor
                                                                         : QTextCursor::MoveAnchor);
              }
            });
    connect(this, &VTextEdit::textReplacementRequested, this,
            [this](QTextCursor *p_cursor, const QString &p_text, bool *p_handled) {
              if (!*p_handled) {
                *p_handled = replacePersistentConcealSelection(*p_cursor, p_text);
              }
            });
    connect(this, &VTextEdit::selectionExpansionRequested, this,
            [this, layout](int *p_start, int *p_end) {
              if (!m_applyingConcealReplace && p_start && p_end) {
                layout->expandConcealSelection(*p_start, *p_end);
              }
            });
    connect(
        layout, &TextDocumentLayout::persistentConcealSourceChanged, this,
        [this](int p_position, int p_removed, int p_added,
               const QVector<TextDocumentLayout::ConcealCleanup> &p_empty) {
          if (m_applyingConcealReplace || isReadOnly() ||
              (m_document && m_document->isApplyingInlinePreviews())) {
            return;
          }
          const int end = p_position + p_removed;
          const int delta = p_added - p_removed;
          int count = 0;
          for (auto pending : m_pendingConcealCleanups) {
            const bool formatOnlyNoOp =
                p_removed > 0 && p_removed == p_added && m_document &&
                m_document->sourceText(pending.m_start, pending.m_end) == pending.m_text;
            if (!formatOnlyNoOp &&
                ((p_removed > 0 && p_position < pending.m_end && end > pending.m_start) ||
                 (p_added > 0 && (p_position == pending.m_bodyPosition ||
                                  (p_position > pending.m_start && p_position < pending.m_end))))) {
              continue;
            }
            if (end <= pending.m_start) {
              pending.m_start += delta;
              pending.m_end += delta;
              pending.m_bodyPosition += delta;
            }
            m_pendingConcealCleanups[count++] = std::move(pending);
          }
          m_pendingConcealCleanups.resize(count);
          for (const auto &empty : p_empty) {
            if (empty.m_end > empty.m_start && empty.m_end - empty.m_start == empty.m_text.size()) {
              m_pendingConcealCleanups.append(empty);
            }
          }
          if (!m_pendingConcealCleanups.isEmpty() && !m_concealCleanupQueued) {
            m_concealCleanupQueued = true;
            QTimer::singleShot(0, this, &TablePreviewSheet::flushPendingConcealCleanups);
          }
        });
  }
  // This document must not accumulate a second, invisible undo stack: the
  // granularity the user sees is one whole-table replacement on the editor's.
  // The input mode's u / Ctrl+R do not need one either - they replay the
  // sheet's own cell-text snapshot ring instead (decision D2), precisely
  // because a QTextDocument undo step would also revert a structural mutation
  // without the C++ metadata that travels beside it.
  setUndoRedoEnabled(false);

  if (auto layout = p_document->document()->documentLayout()) {
    connect(layout, &QAbstractTextDocumentLayout::documentSizeChanged, this,
            &TablePreviewSheet::handleDocumentSizeChanged);
  }
  updateSelectedTextHighlights();
}

int TablePreviewSheet::horizontalChrome() const {
  // What the frame and the viewport margins really take. Read from the live
  // geometry once there is one, because a style may inset the viewport by more
  // than the frame width alone; both scroll bars are off, so neither can
  // inflate this.
  const int live = viewport() ? width() - viewport()->width() : 0;
  return live > 0 ? live : frameWidth() * 2;
}

int TablePreviewSheet::verticalChrome() const {
  const int live = viewport() ? height() - viewport()->height() : 0;
  return live > 0 ? live : frameWidth() * 2;
}

bool TablePreviewSheet::hasHeightForWidth() const { return true; }

int TablePreviewSheet::heightForWidth(int p_outerWidth) const {
  auto doc = document();
  if (!doc) {
    return 0;
  }

  // The width conversion is not optional. p_outerWidth is the width the host
  // is about to assign to the *widget*; the document lays out inside the
  // viewport, so assigning it straight to setTextWidth() would measure a
  // narrower band than the sheet gets - and with the scroll bars off, the
  // content clipped by that mistake would be unreachable.
  const int chrome = horizontalChrome();
  const qreal textWidth = p_outerWidth > chrome ? qreal(p_outerWidth - chrome) : qreal(-1);

  // Laying the document out synchronously emits documentSizeChanged, and
  // handing that straight back to the host is how a measurement loop starts.
  QScopedValueRollback<bool> guard(m_measuring, true);

  if (textWidth > 0 && !qFuzzyCompare(doc->textWidth() + 1, textWidth + 1)) {
    doc->setTextWidth(textWidth);
    if (m_document) {
      if (inlinePreviewsDeferred()) {
        m_document->markInlinePreviewSizeRefreshPending();
      } else {
        m_document->refreshInlinePreviewSizes();
      }
    }
  }
  const int height = qCeil(doc->documentLayout()->documentSize().height()) + verticalChrome();

  // The probed width is deliberately left on the document. The host measures
  // at the width it is about to assign - preferredSize() feeds the same value
  // into the reservation, which becomes the widget's geometry in the same call
  // stack, with no paint in between - so restoring the previous width here
  // would only pay for a second full relayout and then a third from the
  // resizeEvent. At the measured cost per cell that is the single most
  // expensive thing this function could do on an interactive resize.
  return height;
}

QSize TablePreviewSheet::sizeHint() const {
  // Width 0 on purpose: TablePreviewWidget::preferredWidthFraction() is 1.0,
  // so the host resolves the band to the full available content width rather
  // than to a natural width the sheet would then have to be re-measured
  // against. Only the height carries information here, and even that is a
  // fallback - the host asks heightForWidth() whenever it has a width.
  return QSize(0, heightForWidth(width()));
}

QSize TablePreviewSheet::minimumSizeHint() const {
  // QAbstractScrollArea's own minimum reserves room for scroll bars and a few
  // characters of text, which would stop the band from ever being narrow.
  return QSize(0, 0);
}

int TablePreviewSheet::currentCellIndex() const {
  const QTextCursor cursor = textCursor();
  QTextTable *table = cursor.currentTable();
  if (!table) {
    return -1;
  }

  const QTextTableCell cell = table->cellAt(cursor);
  if (!cell.isValid()) {
    return -1;
  }

  return cell.row() * table->columns() + cell.column();
}

void TablePreviewSheet::commitPreedit() {
  // QInputMethod has no receiver: it acts on the application's focus object,
  // exactly as reset() does. A flush runs on background sheets too - the host
  // flushes every sheet it removes, and every focus-out and debounce timeout
  // lands here - so committing from a sheet which does not own the focus would
  // finalize the composition of whatever widget really does. A sheet without
  // the focus has no composition of its own to lose either.
  if (QGuiApplication::focusObject() != this) {
    return;
  }

  if (auto method = QGuiApplication::inputMethod()) {
    // The preedit is not in the document yet, so serializing across one would
    // silently drop whatever the user has already typed into it.
    method->commit();
  }
}

void TablePreviewSheet::cancelComposition() {
  // QInputMethod has no receiver: it acts on the application's focus object.
  // Resetting from a sheet which does not own the focus would cancel - or on
  // some platforms commit - the composition of whatever widget really does,
  // and a background sheet is revoked on every preview rebuild.
  if (QGuiApplication::focusObject() != this) {
    return;
  }

  // Collapse first. Installing a changed preedit makes QWidgetTextControl
  // remove the current selection before anything else, and here that would be
  // a real deletion - both for a synchronous callback from the reset below and
  // for the explicit clear further down.
  QTextCursor collapsed = textCursor();
  if (collapsed.hasSelection()) {
    collapsed.setPosition(collapsed.position());
    setTextCursor(collapsed);
  }

  const int caret = textCursor().position();

  {
    // The Windows input context hands the composition back as a *commit* event
    // before it cancels the native context, and other platforms send an empty
    // clearing event instead. Both re-enter this sheet - which is still
    // writable, deliberately, so the clear below can reach the control - and
    // would change the document, which is the opposite of cancelling.
    QScopedValueRollback<bool> guard(m_cancellingComposition, true);
    if (auto method = QGuiApplication::inputMethod()) {
      method->reset();
    }
  }

  // reset() only tells the platform. What the text control was already given
  // lives in the block's QTextLayout, and nothing above clears that, so a
  // platform which sends no clearing event of its own would leave the preedit
  // rendered. Delegated straight to the base, so the guard above does not
  // swallow it.
  const QTextBlock block = textCursor().block();
  if (block.isValid() && block.layout() && !block.layout()->preeditAreaText().isEmpty()) {
    QInputMethodEvent clear;
    VTextEdit::inputMethodEvent(&clear);
  }
  schedulePendingConcealCleanupIfIdle();

  QTextCursor restored = textCursor();
  restored.setPosition(qBound(0, caret, qMax(0, document()->characterCount() - 1)));
  setTextCursor(restored);
  clampCursorIntoTable();
  finishInlinePreviewTransaction();
}

QPalette TablePreviewSheet::applyPalette() {
  // The host propagates the editor font and nothing else, so every colour has
  // to come from this sheet's own effective palette. Re-seed it from the
  // parent on every pass: setPalette() marks the palette as explicitly set,
  // which would otherwise stop a later theme change from reaching the sheet.
  QPalette effective = parentWidget() ? parentWidget()->palette() : QApplication::palette();
  // The band belongs to the editor. A sheet which fills its own background
  // would paint an opaque rectangle over whatever the editor draws there.
  effective.setBrush(QPalette::Base, Qt::transparent);
  setPalette(effective);
  if (viewport()) {
    viewport()->setAutoFillBackground(false);
  }

  if (m_document) {
    m_document->applyPalette(effective);
  }

  return effective;
}

void TablePreviewSheet::refreshPalette() {
  if (m_applyingFormats) {
    return;
  }

  QScopedValueRollback<bool> guard(m_applyingFormats, true);
  applyPalette();
}

void TablePreviewSheet::refreshFormats() {
  if (m_applyingFormats) {
    return;
  }

  QScopedValueRollback<bool> guard(m_applyingFormats, true);
  applyPalette();

  if (m_document) {
    m_document->refreshCellSyntaxFormats();
  }
}

void TablePreviewSheet::clampCursorIntoTable() {
  QTextTable *table = (m_document && m_document->isIntact()) ? m_document->table() : nullptr;
  if (!table) {
    return;
  }

  QTextCursor cursor = textCursor();
  if (cursor.currentTable() == table) {
    return;
  }

  // Everything outside the table is the shrunken block a QTextDocument always
  // keeps after one, so the nearest cell is either the first or the last.
  const QTextTableCell cell = cursor.position() <= table->firstPosition()
                                  ? table->cellAt(0, 0)
                                  : table->cellAt(table->rows() - 1, table->columns() - 1);
  if (!cell.isValid()) {
    return;
  }

  setTextCursor(cursor.position() <= table->firstPosition() ? cell.firstCursorPosition()
                                                            : cell.lastCursorPosition());
}

void TablePreviewSheet::resetInsertionFormat() {
  QTextTable *table = m_document ? m_document->table() : nullptr;
  if (!table) {
    return;
  }

  // Runs on the insertion path, so it is also a gate: whatever is about to be
  // typed or pasted must land in one cell.
  collapseComplexSelectionForMutation();

  const QTextTableCell cell = table->cellAt(textCursor());

  if (!cell.isValid()) {
    return;
  }

  const auto format = m_document->baselineCellFormat(cell.row());
  const auto cursor = textCursor();
  if (cursor.hasSelection()) {
    m_document->applySourceCharFormat(cursor.selectionStart(), cursor.selectionEnd(), format);
  } else {
    setCurrentCharFormat(format);
  }
}

void TablePreviewSheet::clampSelectionIntoOneCell() {
  QTextTable *table = m_document ? m_document->table() : nullptr;
  if (!table) {
    return;
  }

  QTextCursor cursor = textCursor();
  if (!cursor.hasSelection()) {
    return;
  }

  // A CELL RECTANGLE is left alone (decision D-f): it is what Merge acts on and
  // what the copy actions may read. It is not safe to mutate through, which is
  // why collapseComplexSelectionForMutation() -- not this -- is the gate every
  // text-mutating path now goes through.
  if (cursor.hasComplexSelection()) {
    return;
  }

  const QTextTableCell anchorCell = table->cellAt(cursor.anchor());

  const QTextTableCell caretCell = table->cellAt(cursor.position());
  if (caretCell.isValid() && anchorCell.isValid() && anchorCell == caretCell) {
    return;
  }

  // Keep the end the caret is at; the selection is what has to shrink.
  QTextTableCell target = caretCell.isValid() ? caretCell : anchorCell;
  if (!target.isValid() && m_lastCellIndex >= 0 && table->columns() > 0) {
    // Neither end is in a cell at all, which is what Ctrl+A produces: the
    // anchor lands before the table and the caret in the block after it. Fall
    // back to the cell the caret was last seen in.
    target = table->cellAt(m_lastCellIndex / table->columns(), m_lastCellIndex % table->columns());
  }

  if (!target.isValid()) {
    clampCursorIntoTable();
    return;
  }

  const int first = target.firstPosition();
  const int last = target.lastPosition();
  int anchor = first;
  int caret = last;
  if (caretCell.isValid() || anchorCell.isValid()) {
    anchor = qBound(first, cursor.anchor(), last);
    caret = qBound(first, cursor.position(), last);
  }
  // Otherwise the whole cell, which is what "select all" means once it can
  // only mean "inside this cell".

  cursor.setPosition(anchor);
  cursor.setPosition(caret, QTextCursor::KeepAnchor);
  setTextCursor(cursor);
}

void TablePreviewSheet::collapseComplexSelectionForMutation() {
  QTextTable *table = m_document ? m_document->table() : nullptr;
  if (table) {
    QTextCursor cursor = textCursor();
    if (cursor.hasComplexSelection()) {
      int firstRow = 0;
      int rowCount = 0;
      int firstColumn = 0;
      int columnCount = 0;
      cursor.selectedTableCells(&firstRow, &rowCount, &firstColumn, &columnCount);
      const QTextTableCell cell = table->cellAt(qMax(0, firstRow), qMax(0, firstColumn));
      if (cell.isValid()) {
        // Onto the top-left cell of the rectangle, with nothing selected: a
        // mutation then acts on one cell, which is the only shape
        // removeSelectedText() cannot take the frame apart through.
        setTextCursor(cell.firstCursorPosition());
      } else {
        clampCursorIntoTable();
      }
    }
  }

  clampSelectionIntoOneCell();
}
void TablePreviewSheet::cut() {
  collapseComplexSelectionForMutation();
  SourceEditGuard sourceEdit(this);
  if (!isReadOnly() && m_document && m_document->hasPersistentConcealment()) {
    QTextCursor cursor = textCursor();
    if (cursor.hasSelection()) {
      copy();
      replaceCellSelection(cursor, QString());
      setTextCursor(cursor);
      return;
    }
  }
  QTextEdit::cut();
}

void TablePreviewSheet::paste() {
  // See cut(): the base slot owns the read-only decision.
  collapseComplexSelectionForMutation();
  QTextEdit::paste();
}

// The hidden bulk mutators. Each one would replace or empty the whole document
// and take the QTextTable with it, so each is refused outright and says so.
// They are member functions rather than deleted declarations because a
// connect() by name or a QMetaObject invocation must fail loudly at run time
// rather than silently reach the base implementation.
#define VTE_REFUSE_BULK_MUTATOR(p_name)                                                            \
  qCWarning(previewTableLog) << "table sheet refused an unsupported bulk mutator:" << p_name

void TablePreviewSheet::clear() { VTE_REFUSE_BULK_MUTATOR("clear"); }

void TablePreviewSheet::setText(const QString &p_text) {
  Q_UNUSED(p_text);
  VTE_REFUSE_BULK_MUTATOR("setText");
}

void TablePreviewSheet::setPlainText(const QString &p_text) {
  Q_UNUSED(p_text);
  VTE_REFUSE_BULK_MUTATOR("setPlainText");
}

void TablePreviewSheet::setHtml(const QString &p_html) {
  Q_UNUSED(p_html);
  VTE_REFUSE_BULK_MUTATOR("setHtml");
}

#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0)
void TablePreviewSheet::setMarkdown(const QString &p_markdown) {
  Q_UNUSED(p_markdown);
  VTE_REFUSE_BULK_MUTATOR("setMarkdown");
}
#endif

void TablePreviewSheet::append(const QString &p_text) {
  Q_UNUSED(p_text);
  VTE_REFUSE_BULK_MUTATOR("append");
}

void TablePreviewSheet::insertPlainText(const QString &p_text) {
  Q_UNUSED(p_text);
  VTE_REFUSE_BULK_MUTATOR("insertPlainText");
}

void TablePreviewSheet::insertHtml(const QString &p_html) {
  Q_UNUSED(p_html);
  VTE_REFUSE_BULK_MUTATOR("insertHtml");
}

void TablePreviewSheet::setDocument(QTextDocument *p_document) {
  Q_UNUSED(p_document);
  VTE_REFUSE_BULK_MUTATOR("setDocument");
}

void TablePreviewSheet::removeSelectedText() { VTE_REFUSE_BULK_MUTATOR("removeSelectedText"); }

void TablePreviewSheet::insertFromMimeDataOfBase(const QMimeData *p_source) {
  Q_UNUSED(p_source);
  VTE_REFUSE_BULK_MUTATOR("insertFromMimeDataOfBase");
}

void TablePreviewSheet::setOverriddenSelection(int p_start, int p_end) {
  Q_UNUSED(p_start);
  Q_UNUSED(p_end);
  VTE_REFUSE_BULK_MUTATOR("setOverriddenSelection");
}

#undef VTE_REFUSE_BULK_MUTATOR

void TablePreviewSheet::clearSelection() {
  QTextCursor cursor = textCursor();
  if (cursor.hasSelection()) {
    // Collapse onto the caret. The caret position is already valid, so no
    // clamping is needed - and must not happen, since it would move the caret.
    cursor.setPosition(cursor.position());
    setTextCursor(cursor);
  }
  clearOverriddenSelection();
}

void TablePreviewSheet::setHighlightedText(const QString &p_text, const QTextCharFormat &p_format) {
  const QString normalized = ExtraSelectionMgr::normalizeSelectedText(p_text);
  if (m_highlightText == normalized && m_highlightFormat == p_format) {
    return;
  }
  m_highlightText = normalized;
  m_highlightFormat = p_format;
  updateSelectedTextHighlights();
}

void TablePreviewSheet::scheduleSelectedTextHighlightsUpdate() {
  if (!m_highlightText.isEmpty() && m_highlightRefreshTimer) {
    m_highlightRefreshTimer->start();
  }
}

void TablePreviewSheet::updateSelectedTextHighlights() {
  if (m_highlightRefreshTimer) {
    m_highlightRefreshTimer->stop();
  }
  if (m_highlightText.isEmpty() || !m_document || !m_document->isIntact()) {
    if (!extraSelections().isEmpty()) {
      setExtraSelections({});
    }
    return;
  }

  const auto cursors = findAllText(m_highlightText, FindFlag::CaseSensitive);
  QList<QTextEdit::ExtraSelection> selections;
  selections.reserve(cursors.size());
  QTextEdit::ExtraSelection select;
  select.format = m_highlightFormat;
  for (const auto &cursor : cursors) {
    if (!m_document->table()->cellAt(cursor).isValid()) {
      continue;
    }
    select.cursor = cursor;
    selections.append(select);
  }
  setExtraSelections(selections);
}

QString TablePreviewSheet::selectedTextForHighlight() const {
  if (!m_document || !m_document->isIntact()) {
    return QString();
  }
  const auto cursor = textCursor();
  if (cursor.hasComplexSelection()) {
    return QString();
  }
  const auto cell = m_document->table()->cellAt(cursor);
  if (!cell.isValid()) {
    return QString();
  }
  const auto selection = getSelection();
  if (!selection.isValid()) {
    return QString();
  }
  const int start = qBound(cell.firstPosition(), selection.start(), cell.lastPosition());
  const int end = qBound(cell.firstPosition(), selection.end(), cell.lastPosition());
  if (start >= end) {
    return QString();
  }
  return ExtraSelectionMgr::normalizeSelectedText(m_document->sourceText(start, end));
}

// ---------------------------------------------------------------------------
// The input mode seam
// ---------------------------------------------------------------------------

TablePreviewSheet::~TablePreviewSheet() {
  // AbstractInputMode holds the interface by RAW pointer, and VTextEdit owns
  // the mode - which it destroys from ~VTextEdit, i.e. AFTER this class's
  // members (m_inputModeInterface among them) are already gone. Tearing the
  // mode down here is what keeps that ordering legal.
  removeInputMode();
}

void TablePreviewSheet::setDesiredInputMode(InputMode p_mode) {
  m_desiredInputMode = p_mode;
  m_desiredInputModeSet = true;

  // Only a sheet which already HAS a mode is switched now. For every other
  // sheet this is a recording, and ensureInputMode() spends it on first
  // interaction (decision D5).
  if (getInputMode()) {
    installInputMode(p_mode);
  }
}

void TablePreviewSheet::ensureInputMode() {
  if (getInputMode() || !m_desiredInputModeSet) {
    return;
  }

  installInputMode(m_desiredInputMode);
}

void TablePreviewSheet::installInputMode(InputMode p_mode) {
  {
    // Scoped: the owning pointer has to be released before the mode is
    // replaced, so VTextEdit destroys the outgoing mode while the outgoing
    // interface is still alive.
    auto current = getInputMode();
    if (current && current->mode() == p_mode) {
      return;
    }
  }

  // A mode REPLACEMENT is one of the transitions syncInputMethodToMode()
  // cannot see, because it cannot tell it apart from a submode change: the
  // outgoing and incoming modes may agree about the input method (Vi insert to
  // Normal, for one) and it would then have nothing to do. A composition left
  // open across the swap is rendered over a cell whose mode is gone, so it is
  // cancelled here - never committed, because the mode which would decide that
  // is exactly what is being taken away.
  cancelComposition();

  // The outgoing mode is destroyed by setInputMode() below, and
  // ViInputMode::~ViInputMode() asserts its status bar is no longer parented.
  detachInputModeStatusWidget();

  QScopedPointer<TablePreviewInputMode> newInterface(new TablePreviewInputMode(this));

  auto factory = InputModeMgr::getInst().getFactory(p_mode);
  Q_ASSERT(factory);
  auto mode = factory->createInputMode(newInterface.data());

  // Decision D7: this ALREADY deactivates the outgoing mode and activates the
  // incoming one. Calling activate() afterwards trips Q_ASSERT(!m_active).
  setInputMode(mode);

  // The outgoing interface ends up in newInterface and dies at the end of this
  // function - after the mode which pointed at it.
  m_inputModeInterface.swap(newInterface);

  m_inputModeStatusWidget = mode ? mode->statusWidget() : QSharedPointer<InputModeStatusWidget>();
  emit inputModeStatusWidgetChanged();

  qCDebug(previewTableLog) << "the table sheet installed input mode" << static_cast<int>(p_mode);

  // A mode is installed in some editorMode() from the start - Vi starts in
  // normal mode, where the input method must be off. The composition was
  // already resolved at the top of this function, so this only applies the
  // state.
  applyInputMethodState(false);
}

void TablePreviewSheet::removeInputMode() {
  if (!getInputMode()) {
    m_inputModeInterface.reset();
    return;
  }

  // See installInputMode(): a composition may not outlive the mode which was
  // accepting it. This is also the destruction path.
  cancelComposition();

  detachInputModeStatusWidget();

  setInputMode(QSharedPointer<AbstractInputMode>());
  m_inputModeInterface.reset();

  // Back to plain typing. Without this the input method would stay disabled by
  // a mode which no longer exists. The composition was already cancelled at
  // the top of this function.
  applyInputMethodState(false);
}

QSharedPointer<InputModeStatusWidget> TablePreviewSheet::inputModeStatusWidget() const {
  return m_inputModeStatusWidget;
}

void TablePreviewSheet::detachInputModeStatusWidget() {
  if (!m_inputModeStatusWidget) {
    return;
  }

  auto widget = m_inputModeStatusWidget->widget();
  m_inputModeStatusWidget.clear();

  // Let the host unmount it first, then make sure it is really unparented: a
  // host which never mounted it (no status bar at all) leaves it to us, and
  // the outgoing mode's destructor asserts on the parentage either way.
  emit inputModeStatusWidgetChanged();

  if (widget) {
    widget->hide();
    widget->setParent(nullptr);
  }
}

bool TablePreviewSheet::currentCellRange(int &p_first, int &p_last) const {
  QTextTable *table = m_document ? m_document->table() : nullptr;
  if (!table) {
    return false;
  }

  const QTextTableCell cell = table->cellAt(textCursor().position());
  if (!cell.isValid()) {
    return false;
  }

  p_first = cell.firstPosition();
  p_last = cell.lastPosition();
  return p_first <= p_last;
}

TablePreviewSheet::SourceSelection TablePreviewSheet::sourceSelection() const {
  SourceSelection result;
  if (!m_document || !m_document->isIntact()) {
    return result;
  }
  const auto cursor = textCursor();
  const auto cell = m_document->table()->cellAt(cursor);
  if (!cell.isValid() || cursor.hasComplexSelection()) {
    return result;
  }
  result.m_row = cell.row();
  result.m_column = cell.column();
  auto offset = [&](int p_position) {
    return m_document->sourceOffset(cell.row(), cell.column(), p_position);
  };
  result.m_anchor = offset(cursor.anchor());
  result.m_caret = offset(cursor.position());
  const auto selection = getSelection();
  result.m_overridden = selection.isValid() && (selection.start() != cursor.selectionStart() ||
                                                selection.end() != cursor.selectionEnd());
  result.m_selectionStart = offset(selection.start());
  result.m_selectionEnd = offset(selection.end());
  return result;
}

void TablePreviewSheet::restoreSourceSelection(const SourceSelection &p_selection) {
  if (!m_document || !m_document->isOrigin(p_selection.m_row, p_selection.m_column)) {
    return;
  }
  QScopedValueRollback<bool> clamping(m_clampingCursor, true);
  auto position = [&](int p_offset) {
    return m_document->documentPosition(p_selection.m_row, p_selection.m_column, p_offset);
  };
  QTextCursor cursor(document());
  cursor.setPosition(position(p_selection.m_anchor));
  cursor.setPosition(position(p_selection.m_caret), QTextCursor::KeepAnchor);
  VTextEdit::clearOverriddenSelection();
  setTextCursor(cursor);
  if (p_selection.m_overridden) {
    VTextEdit::setOverriddenSelection(position(p_selection.m_selectionStart),
                                      position(p_selection.m_selectionEnd));
  }
}

TablePreviewSheet::SourceEditGuard::SourceEditGuard(TablePreviewSheet *p_sheet) : m_sheet(p_sheet) {
  if (m_sheet) {
    ++m_sheet->m_sourceEditDepth;
  }
}

TablePreviewSheet::SourceEditGuard::~SourceEditGuard() {
  if (m_sheet && --m_sheet->m_sourceEditDepth == 0) {
    m_sheet->finishInlinePreviewTransaction();
  }
}

bool TablePreviewSheet::inlinePreviewsDeferred() const {
  if (m_sourceEditDepth > 0 || m_inputMethodEventDepth > 0) {
    return true;
  }
  const auto block = textCursor().block();
  return block.isValid() && block.layout() && !block.layout()->preeditAreaText().isEmpty();
}

void TablePreviewSheet::finishInlinePreviewTransaction() {
  if (inlinePreviewsDeferred()) {
    return;
  }
  emit inlinePreviewsReady();
  handleDocumentSizeChanged();
}

void TablePreviewSheet::handleTypeAction(TypeAction p_action, const QVariant &p_data) {
  if (!m_document || m_document->hasAdapter()) {
    return;
  }

  if (p_action == TypeAction::TypeLink) {
    const QStringList parts = p_data.toStringList();
    if (parts.size() != 2) {
      return;
    }
    const QString text = sanitizeForCell(parts[0]);
    const QString url = sanitizeForCell(parts[1]);
    if (url.isEmpty() && text.isEmpty()) {
      return;
    }
    const QString markdown = QStringLiteral("[%1](%2)").arg(text, url);
    applyCellAction([this, markdown](VTextEdit *p_edit) {
      SourceEditGuard sourceEdit(this);
      QTextCursor cursor = p_edit->textCursor();
      if (m_document && m_document->hasPersistentConcealment() && cursor.hasSelection()) {
        replaceCellSelection(cursor, markdown);
        p_edit->setTextCursor(cursor);
        resetInsertionFormat();
        return;
      }
      resetInsertionFormat();
      cursor.insertText(markdown);
      p_edit->setTextCursor(cursor);
    });
    return;
  }

  switch (p_action) {
  case TypeAction::TypeBold:
  case TypeAction::TypeItalic:
  case TypeAction::TypeStrikethrough:
  case TypeAction::TypeMark:
  case TypeAction::TypeCode:
  case TypeAction::TypeMath:
    break;
  default:
    return;
  }
  applyCellAction(
      [p_action](VTextEdit *p_edit) { MarkdownTablePreviewAdapter::format(p_edit, p_action); });
}

void TablePreviewSheet::applyCellAction(const std::function<void(VTextEdit *)> &p_action) {
  if (!m_document || !m_document->table() || isReadOnly()) {
    return;
  }

  commitPreedit();
  clampCursorIntoTable();
  collapseComplexSelectionForMutation();

  int first = 0;
  int last = 0;
  if (!currentCellRange(first, last)) {
    return;
  }

  SourceEditGuard sourceEdit(this);
  commitUndoCheckpoint();
  p_action(this);
  commitUndoCheckpoint();
}

QString TablePreviewSheet::sanitizeCellPayload(const QString &p_text) {
  if (!hasLineSeparator(p_text)) {
    return p_text;
  }

  // Same policy as a paste and as an input method commit: a payload which is
  // nothing but separators is refused outright rather than collapsed into a
  // space, because that would insert content the user never typed.
  return hasCellContent(p_text) ? sanitizeForCell(p_text) : QString();
}

bool TablePreviewSheet::isTextInsertingMode() const {
  auto mode = getInputMode();
  // No mode installed is ordinary typing: that is what the sheet was before
  // this feature, and what it still is until the host installs one.
  return !mode || isTextInsertingEditorMode(mode->editorMode());
}

void TablePreviewSheet::syncInputMethodToMode() { applyInputMethodState(true); }

void TablePreviewSheet::applyInputMethodState(bool p_resolveComposition) {
  const bool enable = isTextInsertingMode();

  if (!hasFocus()) {
    // RECORD ONLY. Everything below reaches QInputMethod, which has no
    // receiver: it acts on the application's FOCUS OBJECT. A background sheet
    // - and every sheet is one at the moment its mode is installed - would
    // therefore reset, and on Windows finalize, the composition of whatever
    // widget really does have the focus: the editor, or another sheet the user
    // is typing CJK into.
    //
    // m_inputMethodApplied is cleared rather than set, so focusInEvent() -
    // which calls this again - really does apply it instead of finding the
    // desired value already recorded and returning early.
    m_inputMethodDesired = enable;
    m_inputMethodApplied = false;
    return;
  }

  if (m_inputMethodApplied && m_inputMethodDesired == enable) {
    // Nothing to do, and nothing to reset - which matters, because the reset
    // below is the reentrancy hazard this whole function exists to contain.
    //
    // Deliberately compared against the sheet's OWN desired value rather than
    // against inputMethodQuery(Qt::ImEnabled): the query also folds in
    // VTextEdit::forceInputMethodDisabled(), a process-wide static owned by
    // the application. Comparing against the effective value would make a
    // transition into Vi normal mode look like a no-op while the force is set,
    // and the sheet would come out of it input-method ENABLED once the
    // application lifted the force.
    return;
  }

  m_inputMethodDesired = enable;
  m_inputMethodApplied = true;

  // COMPOSITION POLICY. setInputMethodEnabled() calls QInputMethod::reset(),
  // and on Windows the input context answers a reset by handing the open
  // composition back as a synchronous *commit* event to the focus object -
  // this widget - while katevi is still inside handleKeyPress() for the key
  // that caused the transition. Other platforms send an empty clearing event
  // instead. Either way the preedit is resolved deliberately rather than left
  // to whatever the platform does.
  //
  // @p_resolveComposition says whether resolving it is THIS call's job. It is
  // false for the two callers which have already resolved it themselves and
  // know something this function cannot see: installInputMode() and
  // removeInputMode() cancel, because the mode which would decide otherwise is
  // exactly what is being taken away, and the enable flag can be unchanged
  // across such a swap (Vi insert to Normal) so nothing here would fire.
  //
  // When it is true the transition is a SUBMODE change, which has two cases:
  //
  //  - leaving an inserting submode (insert/replace -> normal or visual, which
  //    is the Escape path) COMMITS. The characters are ones the user has
  //    already typed and can see; dropping them on Escape would be a silent
  //    loss.
  //  - entering one CANCELS. There is nothing worth keeping - a command-mode
  //    sheet refuses input method events - and a stale preedit rendered over
  //    the cell would be finished into it by the next keystroke.
  //
  // The remaining transitions are owned by their own call sites too:
  // focusOutEvent() commits, and TablePreviewWidget::applyEditability() cancels
  // on the way to read-only.
  if (p_resolveComposition) {
    if (!enable) {
      commitPreedit();
    } else {
      cancelComposition();
    }
  }

  // The reset inside setInputMethodEnabled() is a SECOND one, after the
  // deliberate resolution above, and it is the one whose synchronous callback
  // would otherwise land in the document unguarded. Cancelling is neither
  // committing nor deleting, and there is nothing left to commit anyway.
  QScopedValueRollback<bool> guard(m_cancellingComposition, true);
  setInputMethodEnabled(enable);
}

// ---------------------------------------------------------------------------
// The undo ring (decision D2)
// ---------------------------------------------------------------------------

const int TablePreviewSheet::c_maxUndoDepth = 64;

QByteArray TablePreviewSheet::tableStructureFingerprint() const {
  QTextTable *table = m_document ? m_document->table() : nullptr;
  if (!table) {
    return QByteArray();
  }

  const int rows = table->rows();
  const int columns = table->columns();

  QByteArray fingerprint;
  fingerprint.reserve(24 + rows * columns * 4);
  // The document's STRUCTURE GENERATION first, and it is what actually makes
  // this monotonic. The shape below is reversible - a merge followed by a
  // split restores the row and column counts and every slot's owner while
  // leaving the cell TEXT rearranged - so a ring keyed only to the shape would
  // come back to life and replay a pre-merge cell over a post-split one. A
  // counter cannot.
  //
  // The shape is kept as well, as the belt to that counter's braces: a
  // structural mutation added later which forgets to call
  // noteStructuralChange() is still caught, just not a reversible pair of
  // them.
  fingerprint.append(QByteArray::number(m_document->structureGeneration())).append('#');
  fingerprint.append(QByteArray::number(rows)).append(':');
  fingerprint.append(QByteArray::number(columns)).append(';');

  // Every slot, not just the origins: what has to be detected is a slot
  // changing OWNER, which a merge or a split does without changing the row or
  // column count at all.
  for (int r = 0; r < rows; ++r) {
    for (int c = 0; c < columns; ++c) {
      const QTextTableCell cell = table->cellAt(r, c);
      fingerprint.append(QByteArray::number(cell.row()));
      fingerprint.append(',');
      fingerprint.append(QByteArray::number(cell.column()));
      fingerprint.append(' ');
    }
  }

  return fingerprint;
}

bool TablePreviewSheet::isUndoRingLive() {
  const QByteArray fingerprint = tableStructureFingerprint();
  if (fingerprint.isEmpty()) {
    clearUndoRing();
    return false;
  }

  if (fingerprint != m_undoRingFingerprint) {
    if (!m_undoRing.isEmpty() || !m_redoRing.isEmpty() || m_undoBaseline.m_cell >= 0) {
      qCDebug(previewTableLog) << "the table's shape moved - dropped the sheet's undo ring";
    }
    clearUndoRing();
  }

  return true;
}

void TablePreviewSheet::clearUndoRing() {
  m_undoRing.clear();
  m_redoRing.clear();
  m_undoRingFingerprint = tableStructureFingerprint();

  // The BASELINE is re-anchored, not merely dropped. Only the mode's own
  // mutations take a checkpoint before they run; ordinary typing, a paste and
  // an input method commit rely on a baseline that was captured earlier. So a
  // clear which left none would make the first edit after it unrecoverable -
  // the next checkpoint would record the ALREADY MUTATED cell as the state to
  // go back to. That is precisely the edit which follows an accepted commit,
  // i.e. the common case.
  m_undoBaseline = CellSnapshot();
  const int index = currentCellIndex();
  if (index >= 0) {
    m_undoBaseline.m_cell = index;
    m_undoBaseline.m_text = cellTextAt(index);
  }
}

QString TablePreviewSheet::cellTextAt(int p_cell) const {
  QTextTable *table = m_document ? m_document->table() : nullptr;
  if (!table || p_cell < 0 || table->columns() <= 0) {
    return QString();
  }

  const int row = p_cell / table->columns();
  const int column = p_cell % table->columns();
  if (row >= table->rows()) {
    return QString();
  }

  const QTextTableCell cell = table->cellAt(row, column);
  if (!cell.isValid()) {
    return QString();
  }

  return m_document->sourceText(cell.firstPosition(), cell.lastPosition());
}

bool TablePreviewSheet::setCellTextAt(int p_cell, const QString &p_text) {
  QTextTable *table = m_document ? m_document->table() : nullptr;
  if (!table || p_cell < 0 || table->columns() <= 0) {
    return false;
  }

  const int row = p_cell / table->columns();
  const int column = p_cell % table->columns();
  if (row >= table->rows()) {
    return false;
  }

  const QTextTableCell cell = table->cellAt(row, column);
  if (!cell.isValid()) {
    return false;
  }

  QTextCursor cursor = cell.firstCursorPosition();
  cursor.setPosition(cell.lastPosition(), QTextCursor::KeepAnchor);
  // The cell's baseline format, never the format of whatever happens to sit at
  // its start: a replay must not resurrect a highlight run the parse has since
  // moved on from.
  cursor.setCharFormat(m_document->baselineCellFormat(cell.row()));
  cursor.insertText(p_text);
  setTextCursor(cursor);
  return true;
}

void TablePreviewSheet::captureUndoBaseline() {
  m_undoBaseline = CellSnapshot();
  if (!isUndoRingLive()) {
    return;
  }

  const int index = currentCellIndex();
  if (index < 0) {
    return;
  }

  m_undoBaseline.m_cell = index;
  m_undoBaseline.m_text = cellTextAt(index);
}

void TablePreviewSheet::commitUndoCheckpoint() {
  if (m_replayingRing || m_applyingFormats ||
      (m_document && m_document->isApplyingInlinePreviews())) {
    return;
  }

  if (!isUndoRingLive()) {
    return;
  }

  if (m_undoBaseline.m_cell < 0) {
    captureUndoBaseline();
    return;
  }

  const QString current = cellTextAt(m_undoBaseline.m_cell);
  if (current == m_undoBaseline.m_text) {
    // Nothing has happened since the last checkpoint. Re-anchor on the caret's
    // cell so a checkpoint taken after a plain cursor move follows it.
    captureUndoBaseline();
    return;
  }

  m_undoRing.append(m_undoBaseline);
  while (m_undoRing.size() > c_maxUndoDepth) {
    m_undoRing.removeFirst();
  }

  // A fresh edit invalidates the redo branch, exactly as a text editor's undo
  // stack does.
  m_redoRing.clear();

  captureUndoBaseline();
}

bool TablePreviewSheet::replaySnapshot(QVector<CellSnapshot> &p_from, QVector<CellSnapshot> &p_to) {
  if (isReadOnly()) {
    return false;
  }

  // Flush an uncommitted in-cell edit first, so `u` after typing undoes the
  // typing rather than skipping past it.
  commitUndoCheckpoint();

  if (p_from.isEmpty()) {
    return false;
  }

  const CellSnapshot entry = p_from.takeLast();

  CellSnapshot inverse;
  inverse.m_cell = entry.m_cell;
  inverse.m_text = cellTextAt(entry.m_cell);

  QScopedValueRollback<bool> guard(m_replayingRing, true);
  if (!setCellTextAt(entry.m_cell, entry.m_text)) {
    // The slot is gone. The fingerprint check should have made this
    // unreachable; drop the whole ring rather than guess.
    qCWarning(previewTableLog) << "an undo ring entry no longer resolves to a cell -"
                               << "dropped the ring";
    clearUndoRing();
    return false;
  }

  p_to.append(inverse);
  while (p_to.size() > c_maxUndoDepth) {
    p_to.removeFirst();
  }

  m_undoBaseline = entry;
  return true;
}

bool TablePreviewSheet::undoFromRing() { return replaySnapshot(m_undoRing, m_redoRing); }

bool TablePreviewSheet::redoFromRing() { return replaySnapshot(m_redoRing, m_undoRing); }

int TablePreviewSheet::undoRingDepth() const {
  if (m_undoRing.isEmpty() && m_undoBaseline.m_cell < 0) {
    return 0;
  }

  if (tableStructureFingerprint() != m_undoRingFingerprint) {
    // The table's shape moved since the ring was recorded, so none of it is
    // replayable anymore. Reported as empty rather than cleared, because this
    // is the const path - the next replay or checkpoint drops it for real.
    return 0;
  }

  int depth = m_undoRing.size();
  if (m_undoBaseline.m_cell >= 0 && cellTextAt(m_undoBaseline.m_cell) != m_undoBaseline.m_text) {
    // An in-cell edit which has not been checkpointed yet is still one step
    // away from being undoable, and katevi asks before it acts.
    ++depth;
  }
  return depth;
}

int TablePreviewSheet::redoRingDepth() const {
  if (m_redoRing.isEmpty() || tableStructureFingerprint() != m_undoRingFingerprint) {
    return 0;
  }

  return m_redoRing.size();
}

void TablePreviewSheet::handleCursorPositionChanged() {
  if (!m_clampingCursor) {
    // Both clamps rewrite the cursor, which re-enters this slot.
    QScopedValueRollback<bool> guard(m_clampingCursor, true);
    clampCursorIntoTable();
    clampSelectionIntoOneCell();
  }
  if (m_document && m_document->documentLayout() && hasFocus()) {
    m_document->documentLayout()->setConcealCursorPosition(textCursor().position());
  }

  const int index = currentCellIndex();
  if (index == m_lastCellIndex) {
    return;
  }
  const bool leftACell = m_lastCellIndex >= 0;
  m_lastCellIndex = index;

  // Leaving a cell ends an undo step, exactly as it ends a commit debounce:
  // what was typed in the cell just left is one thing the user did.
  commitUndoCheckpoint();

  if (leftACell) {
    emit cellLeft();
  }
}

void TablePreviewSheet::handleSelectionChanged() {
  if (m_clampingCursor) {
    return;
  }

  // Only the selection: collapsing the caret here would undo a legitimate
  // in-cell selection the user is still dragging out.
  {
    QScopedValueRollback<bool> guard(m_clampingCursor, true);
    clampSelectionIntoOneCell();
  }
  if (m_selectedTextHighlightTimer) {
    m_selectedTextHighlightTimer->start();
  }
}

void TablePreviewSheet::handleDocumentSizeChanged() {
  if (m_measuring || m_applyingGeometry || m_applyingFormats || inlinePreviewsDeferred() ||
      (m_document && m_document->isApplyingInlinePreviews())) {
    // Either this sheet is measuring itself, or it is answering a geometry the
    // host has just chosen. Reporting either one back would feed the
    // measurement into itself.
    return;
  }

  const int outerWidth = width();
  const int height = heightForWidth(outerWidth);
  if (outerWidth == m_notifiedOuterWidth && height == m_notifiedHeight) {
    // The host caches its measurements and re-publishes on a layout request,
    // so an unchanged answer has to terminate here rather than bounce.
    return;
  }

  m_notifiedOuterWidth = outerWidth;
  m_notifiedHeight = height;

  qCDebug(previewTableLog) << "the sheet settled on" << height << "at width" << outerWidth;
  emit preferredGeometryChanged();
}

bool TablePreviewSheet::moveToAdjacentCell(bool p_forward) {
  QTextTable *table = m_document ? m_document->table() : nullptr;
  if (!table || table->rows() <= 0 || table->columns() <= 0) {
    return false;
  }

  // Leaving a cell commits it, so whatever the input method still holds has to
  // land in the document first.
  commitPreedit();
  clampCursorIntoTable();

  QTextCursor cursor = textCursor();
  if (!cursor.movePosition(p_forward ? QTextCursor::NextCell : QTextCursor::PreviousCell)) {
    // Past the last cell, or before the first. Deliberately NOT a wrap any
    // more (decision D3): Escape is the input mode's now, so Tab past the end
    // and Backtab past the start are - with the edge arrows - the only way
    // left to hand the caret back to the editor. Wrapping would make the sheet
    // a keyboard trap for a Vi user, who has no Escape to fall back on.
    return false;
  }

  setTextCursor(cursor);
  return true;
}

bool TablePreviewSheet::deleteWithinCell(const QKeyEvent *p_event) {
  QTextTable *table = m_document ? m_document->table() : nullptr;
  if (!table) {
    return false;
  }

  const bool completeLine = p_event->matches(QKeySequence::DeleteCompleteLine);
  QTextCursor::MoveOperation operation = QTextCursor::NoMove;
  if (p_event->matches(QKeySequence::DeleteEndOfWord)) {
    operation = QTextCursor::NextWord;
  } else if (p_event->matches(QKeySequence::DeleteStartOfWord)) {
    operation = QTextCursor::PreviousWord;
  } else if (p_event->matches(QKeySequence::DeleteEndOfLine)) {
    operation = QTextCursor::EndOfLine;
  } else if (!completeLine) {
    return false;
  }

  clampCursorIntoTable();
  collapseComplexSelectionForMutation();
  // Word boundaries come from source; visual EndOfLine must use the decorated layout.
  SourceEditGuard wordEdit(operation != QTextCursor::EndOfLine ? this : nullptr);

  QTextCursor cursor = textCursor();
  const QTextTableCell cell = table->cellAt(cursor.position());
  if (!cell.isValid()) {
    // Swallowed rather than handed to the base, which would delete outside the
    // table.
    return true;
  }

  const int first = cell.firstPosition();
  const int last = cell.lastPosition();

  if (!cursor.hasSelection()) {
    if (completeLine) {
      // A cell is one block, so "the whole line" is the whole cell.
      cursor.setPosition(first);
      cursor.setPosition(last, QTextCursor::KeepAnchor);
    } else {
      cursor.movePosition(operation, QTextCursor::KeepAnchor);
    }
  }

  // Whatever the move reached for, the deletion stays inside the cell.
  const int sourceAnchor =
      m_document->sourceOffset(cell.row(), cell.column(), qBound(first, cursor.anchor(), last));
  const int sourcePosition =
      m_document->sourceOffset(cell.row(), cell.column(), qBound(first, cursor.position(), last));
  SourceEditGuard sourceEdit(this);
  const int anchor = m_document->documentPosition(cell.row(), cell.column(), sourceAnchor);
  const int position = m_document->documentPosition(cell.row(), cell.column(), sourcePosition);
  cursor.setPosition(anchor);
  if (anchor != position) {
    cursor.setPosition(position, QTextCursor::KeepAnchor);
    replaceCellSelection(cursor, QString());
  }

  setTextCursor(cursor);
  return true;
}

bool TablePreviewSheet::isAtTopEdge() const {
  QTextCursor probe = textCursor();
  if (!probe.currentTable()) {
    return true;
  }

  // Ask the layout rather than counting rows: a wrapped cell has several
  // visual lines and only the first one is an edge.
  if (!probe.movePosition(QTextCursor::Up)) {
    return true;
  }

  return probe.currentTable() == nullptr;
}

bool TablePreviewSheet::isAtBottomEdge() const {
  QTextCursor probe = textCursor();
  if (!probe.currentTable()) {
    return true;
  }

  if (!probe.movePosition(QTextCursor::Down)) {
    return true;
  }

  return probe.currentTable() == nullptr;
}

bool TablePreviewSheet::appendRowFromLastCell() {
  // Everything below the accept point is a preflight: it must not touch the
  // document or the cursor, because a refused Enter has to remain the inert
  // swallow it has always been.
  if (isReadOnly()) {
    // applyEditability() is the single writer of this flag and already folds in
    // the editor's read-only state, a revoked authority and a table which is
    // not round-trippable, so this one test covers all of them.
    return false;
  }

  QTextTable *table = m_document ? m_document->table() : nullptr;
  if (!table || table->rows() <= 0 || table->columns() <= 0) {
    return false;
  }

  const auto isInLastCell = [](const QTextTable *p_table, const QTextCursor &p_cursor) {
    const QTextTableCell cell = p_table->cellAt(p_cursor.position());
    return cell.isValid() && cell.row() == p_table->rows() - 1 &&
           cell.column() == p_table->columns() - 1;
  };

  if (!isInLastCell(table, textCursor()) || !m_document->canAppendRow()) {
    return false;
  }

  // Accepted from here on, so the side effects may run. The preedit has to
  // land in the document before the row is added, otherwise the composition
  // would be committed into a cell the caret has already left.
  commitPreedit();
  clampCursorIntoTable();
  clearSelection();

  // commitPreedit() can insert text synchronously, which moves the caret and
  // changes the document, so both conditions are re-resolved rather than
  // trusted from before it ran.
  table = m_document->table();
  if (!table || !isInLastCell(table, textCursor()) || !m_document->canAppendRow()) {
    return false;
  }

  if (!m_document->appendRow()) {
    return false;
  }

  const QTextTableCell target = table->cellAt(table->rows() - 1, 0);
  if (!target.isValid()) {
    return false;
  }

  // Moving the caret out of the previous cell is what emits cellLeft(), and
  // therefore what commits the row the user has just finished typing.
  setTextCursor(target.firstCursorPosition());
  return true;
}

bool TablePreviewSheet::insertLineBreakTag() {
  if (isReadOnly() || !isTextInsertingMode() || !m_document || !m_document->isIntact() ||
      m_document->hasAdapter()) {
    return false;
  }

  QTextTable *table = m_document->table();
  if (!table || !table->cellAt(textCursor().position()).isValid()) {
    return false;
  }

  commitPreedit();
  clampCursorIntoTable();
  collapseComplexSelectionForMutation();

  if (!m_document->isIntact()) {
    return false;
  }
  table = m_document->table();
  if (!table || !table->cellAt(textCursor().position()).isValid()) {
    return false;
  }

  SourceEditGuard sourceEdit(this);
  static const QString c_br = QStringLiteral("<br>");
  QTextCursor cursor = textCursor();
  if (m_document->hasPersistentConcealment() && cursor.hasSelection()) {
    replaceCellSelection(cursor, c_br);
    setTextCursor(cursor);
    resetInsertionFormat();
    return true;
  }
  resetInsertionFormat();
  replaceCellSelection(cursor, c_br);
  setTextCursor(cursor);
  return true;
}

void TablePreviewSheet::keyPressEvent(QKeyEvent *p_event) {
  // The lazy install is triggered here as well as from focusInEvent(). A key
  // press means the sheet is being typed into, which is the same condition,
  // and it does not depend on a focus event having been delivered - which a
  // synthesized key event, and an embedding which moves the focus in ways Qt
  // does not report, both skip. Idempotent, so the common path pays one null
  // check.
  ensureInputMode();

  // katevi exposes no key boundary of its own, and the undo ring needs one:
  // see TablePreviewInputMode::setUndoMergeAllEdits().
  if (m_inputModeInterface) {
    m_inputModeInterface->notifyKeyPressBegin();
  }

  // PER-KEY PRECEDENCE. Everything in this function runs BEFORE the input
  // mode, which VTextEdit::keyPressEvent() consults at the very bottom.
  //
  // That ordering is a decision, not an accident. The keys below are the
  // sheet's TABLE vocabulary and have to mean the same thing in all three
  // input modes, and katevi claims several of them outright: Return is a
  // normal-mode motion ("down, first non-blank"), the arrow keys are motions
  // too, and Escape is answered unconditionally by
  // KateVi::NormalViMode::handleKeyPress(). Letting the mode refuse them first
  // would therefore silently give Vi users a different table, with no Enter to
  // append a row. So they are intercepted here instead, in every mode.
  //
  // Everything the mode legitimately owns - motions, operators, counts,
  // registers, the ':' command bar - falls straight through to it.

  // Undo and redo. The mode's own u / Ctrl+R never reach here: katevi handles
  // them internally and calls back into undo()/redo() on the interface, which
  // replays the sheet's snapshot ring. This is the plain Ctrl+Z / Ctrl+Y path,
  // which is relayed to the editor once the ring is exhausted - a pending edit
  // has to be written back before the editor's stack is moved.
  if (p_event->matches(QKeySequence::Undo)) {
    if (!undoFromRing()) {
      emit undoRequested();
    }
    p_event->accept();
    return;
  }

  if (p_event->matches(QKeySequence::Redo)) {
    if (!redoFromRing()) {
      emit redoRequested();
    }
    p_event->accept();
    return;
  }

  const Qt::KeyboardModifiers modifiers = p_event->modifiers();
  // Only the adapter-backed sheet has an explicit commit/cancel gesture.
  // Never claim Escape from Vi insert/visual mode.
  if (m_document && m_document->hasAdapter() && m_desiredInputMode != InputMode::ViMode &&
      !(modifiers & ~Qt::KeypadModifier) &&
      (p_event->key() == Qt::Key_Escape || p_event->key() == Qt::Key_Return ||
       p_event->key() == Qt::Key_Enter)) {
    p_event->accept();
    emit finishCellRequested(p_event->key() == Qt::Key_Escape);
    return;
  }
  switch (p_event->key()) {
  case Qt::Key_Return:
  case Qt::Key_Enter: {
    // One cell is one line: a table row is a single source line, and every
    // separator that could end it is rejected by the serializer. Plain Enter
    // in the last cell of the last row appends a row; Alt+Enter inserts a
    // literal `<br>` which breaks the cell visually without splitting blocks.
    //
    // KeypadModifier is masked off rather than compared away: the keypad's
    // Enter is the very key Qt::Key_Enter stands for, and native events carry
    // that modifier, so requiring Qt::NoModifier would make the branch
    // unreachable for it. Other semantic modifiers still swallow.
    const Qt::KeyboardModifiers semanticModifiers = modifiers & ~Qt::KeypadModifier;
    if (semanticModifiers == Qt::NoModifier) {
      appendRowFromLastCell();
    } else if (semanticModifiers == Qt::AltModifier) {
      insertLineBreakTag();
    }
    // Accepted either way, so Enter is never handed on - not to the input
    // mode, and not to QTextEdit, which would split the cell into two blocks.
    p_event->accept();
    return;
  }

  case Qt::Key_Tab:
    if (!modifiers.testFlag(Qt::ControlModifier)) {
      if (moveToAdjacentCell(true)) {
        p_event->accept();
        return;
      }

      // Past the last cell: hand the caret back below the table, which is
      // where the next thing to type is (decision D3).
      commitPreedit();
      emit focusEscapeRequested(FocusEscapeDirection::Down);
      p_event->accept();
      return;
    }
    break;

  case Qt::Key_Backtab:
    if (!modifiers.testFlag(Qt::ControlModifier)) {
      if (moveToAdjacentCell(false)) {
        p_event->accept();
        return;
      }

      commitPreedit();
      emit focusEscapeRequested(FocusEscapeDirection::Up);
      p_event->accept();
      return;
    }
    break;

  case Qt::Key_Up:
    if (modifiers == Qt::NoModifier && isAtTopEdge()) {
      commitPreedit();
      emit focusEscapeRequested(FocusEscapeDirection::Up);
      p_event->accept();
      return;
    }
    break;

  case Qt::Key_Down:
    if (modifiers == Qt::NoModifier && isAtBottomEdge()) {
      commitPreedit();
      emit focusEscapeRequested(FocusEscapeDirection::Down);
      p_event->accept();
      return;
    }
    break;

  default:
    // Escape belongs to the input mode here, including in Vi visual and insert.
    break;
  }

  // Defence in depth. The selection is already confined whenever the cursor
  // moves, but a mutating key is the one thing which must never see a
  // selection which crosses a cell boundary.
  //
  // Deliberately NOT run for Copy or Select All: decision D-f keeps a cell
  // rectangle alive precisely so the copy actions and Merge can read it, and
  // collapsing it here would make Ctrl+C on a rectangle copy nothing.
  const bool nonMutating =
      p_event->matches(QKeySequence::Copy) || p_event->matches(QKeySequence::SelectAll);
  if (!isReadOnly() && !nonMutating) {
    collapseComplexSelectionForMutation();

    // The delete shortcuts are the exception the clamps cannot cover: they
    // build their selection and remove it in one base-handler call. See
    // deleteWithinCell().
    if (deleteWithinCell(p_event)) {
      p_event->accept();
      return;
    }

    // Whatever this key inserts must not inherit the highlighting of the
    // character to its left.
    //
    // Skipped in Vi's normal and visual modes only. There the key inserts
    // nothing at all, and QTextEdit::setCurrentCharFormat() applies to the
    // SELECTION when there is one - which visual mode always has, so this
    // would recolour the very range the operator is about to act on. Every
    // other mode, installed or not, is ordinary typing and wants it.
    if (isTextInsertingMode()) {
      const bool inserts =
          (!p_event->text().isEmpty() &&
           (modifiers & (Qt::ControlModifier | Qt::MetaModifier)) == 0) ||
          p_event->key() == Qt::Key_Backspace || p_event->key() == Qt::Key_Delete ||
          p_event->matches(QKeySequence::Cut) || p_event->matches(QKeySequence::Paste);
      if (inserts) {
        SourceEditGuard sourceEdit(this);
        if (!textCursor().hasSelection() || !m_document ||
            !m_document->hasPersistentConcealment()) {
          resetInsertionFormat();
        }
        VTextEdit::keyPressEvent(p_event);
        return;
      }
    }
  }

  VTextEdit::keyPressEvent(p_event);
  // QTextEdit ignores editing keys in a viewer. Do not bubble them through the
  // preview's viewport to a writable source document with an unrelated caret.
  if (isReadOnly() && !p_event->isAccepted() &&
      (!p_event->text().isEmpty() || p_event->key() == Qt::Key_Backspace ||
       p_event->key() == Qt::Key_Delete || p_event->matches(QKeySequence::Cut) ||
       p_event->matches(QKeySequence::Paste))) {
    p_event->accept();
  }
}

bool TablePreviewSheet::replacePersistentConcealSelection(QTextCursor &p_cursor,
                                                          const QString &p_text) {
  if (m_applyingConcealReplace || isReadOnly() || !p_cursor.hasSelection() || !m_document ||
      !m_document->isIntact() || !m_document->documentLayout()) {
    return false;
  }
  auto *layout = m_document->documentLayout();
  const auto startCell = m_document->table()->cellAt(p_cursor.selectionStart());
  const auto endCell = m_document->table()->cellAt(p_cursor.selectionEnd());
  if (!startCell.isValid() || !endCell.isValid() || startCell.row() != endCell.row() ||
      startCell.column() != endCell.column()) {
    return false;
  }
  QVector<md::ElementRegion> ranges;
  if (!layout->persistentConcealRemovalRanges(p_cursor.selectionStart(), p_cursor.selectionEnd(),
                                              ranges,
                                              p_text.isEmpty() ? -1 : p_cursor.selectionStart())) {
    return false;
  }
  if (ranges.isEmpty() && p_text.isEmpty()) {
    p_cursor.clearSelection();
    return true;
  }
  const auto original = textCursor();
  const bool restoreOutside =
      p_text.isEmpty() && !original.hasSelection() &&
      original.position() == p_cursor.selectionEnd() &&
      layout->normalizePersistentConcealPosition(original.position(), false,
                                                 TextDocumentLayout::ConcealCursorAffinity::Skip) ==
          original.position();
  QTextCursor caret(p_cursor);
  caret.setPosition(p_cursor.selectionStart());
  QScopedValueRollback<bool> guard(m_applyingConcealReplace, true);
  layout->preparePersistentConcealRemoval(ranges, p_text.isEmpty() ? -1 : p_cursor.selectionStart(),
                                          p_text);
  QTextCursor edit(document());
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
  if (restoreOutside) {
    caret = original;
  }
  p_cursor = caret;
  return true;
}
bool TablePreviewSheet::replaceCellSelection(QTextCursor &p_cursor, const QString &p_text) {
  if (isReadOnly() || !m_document || !m_document->isIntact()) {
    return false;
  }
  const auto startCell = m_document->table()->cellAt(p_cursor.selectionStart());
  const auto endCell = m_document->table()->cellAt(p_cursor.selectionEnd());
  if (!startCell.isValid() || !endCell.isValid() || startCell.row() != endCell.row() ||
      startCell.column() != endCell.column()) {
    return false;
  }
  if (replaceTextInProjection(p_cursor, p_text)) {
    return true;
  }
  if (p_text.isEmpty()) {
    if (p_cursor.hasSelection()) {
      p_cursor.removeSelectedText();
    }
  } else {
    p_cursor.insertText(p_text);
  }
  return false;
}

void TablePreviewSheet::schedulePendingConcealCleanupIfIdle() {
  if (!m_pendingConcealCleanups.isEmpty() && !m_concealCleanupQueued) {
    m_concealCleanupQueued = true;
    QTimer::singleShot(0, this, &TablePreviewSheet::flushPendingConcealCleanups);
  }
}

void TablePreviewSheet::flushPendingConcealCleanups() {
  m_concealCleanupQueued = false;
  if (m_pendingConcealCleanups.isEmpty() || m_applyingConcealReplace || isReadOnly() ||
      !m_document || !m_document->isIntact()) {
    m_pendingConcealCleanups.clear();
    return;
  }
  for (const auto &pending : m_pendingConcealCleanups) {
    const QTextBlock block = document()->findBlock(pending.m_start);
    if (block.isValid() && block.layout() && !block.layout()->preeditAreaText().isEmpty()) {
      return;
    }
  }
  const auto cleanups = std::move(m_pendingConcealCleanups);
  m_pendingConcealCleanups.clear();
  QScopedValueRollback<bool> guard(m_applyingConcealReplace, true);
  QTextCursor edit(document());
  bool started = false;
  for (auto it = cleanups.crbegin(); it != cleanups.crend(); ++it) {
    if (it->m_start < 0 || it->m_end <= it->m_start || it->m_end >= document()->characterCount()) {
      continue;
    }
    const auto startCell = m_document->table()->cellAt(it->m_start);
    const auto endCell = m_document->table()->cellAt(it->m_end);
    if (!startCell.isValid() || !endCell.isValid() || startCell.row() != endCell.row() ||
        startCell.column() != endCell.column()) {
      continue;
    }
    edit.setPosition(it->m_start);
    edit.setPosition(it->m_end, QTextCursor::KeepAnchor);
    if (edit.selectedText() != it->m_text) {
      continue;
    }
    if (!started) {
      edit.beginEditBlock();
      started = true;
    }
    edit.removeSelectedText();
  }
  if (started) {
    edit.endEditBlock();
  }
}
bool TablePreviewSheet::viewportEvent(QEvent *p_event) {
  if (p_event->type() == QEvent::ToolTip && m_document && m_document->documentLayout()) {
    const auto helpEvent = static_cast<QHelpEvent *>(p_event);
    const auto horizontalBar = horizontalScrollBar();
    const QPoint scroll(isRightToLeft() ? horizontalBar->maximum() - horizontalBar->value()
                                        : horizontalBar->value(),
                        verticalScrollBar()->value());
    int start = 0;
    int end = 0;
    QRectF rect;
    if (m_document->documentLayout()->concealedSourceAt(helpEvent->pos() + scroll, start, end,
                                                        rect)) {
      QTextCursor cursor(document());
      cursor.setPosition(start);
      cursor.setPosition(end, QTextCursor::KeepAnchor);
      rect.translate(-scroll.x(), -scroll.y());
      QToolTip::showText(helpEvent->globalPos(), Qt::convertFromPlainText(cursor.selectedText()),
                         viewport(), rect.toAlignedRect());
      return true;
    }
    QToolTip::hideText();
    p_event->ignore();
    return true;
  }
  return VTextEdit::viewportEvent(p_event);
}

void TablePreviewSheet::wheelEvent(QWheelEvent *p_event) {
  // Nothing to scroll and nothing to zoom: the movement is the editor's.
  p_event->ignore();
}

void TablePreviewSheet::focusInEvent(QFocusEvent *p_event) {
  VTextEdit::focusInEvent(p_event);
  // Decision D5: the mode is built here, on the sheet the user actually moved
  // into, rather than for every previewed table on the page.
  ensureInputMode();
  clampCursorIntoTable();
  if (m_document && m_document->documentLayout()) {
    m_document->documentLayout()->setConcealCursorPosition(textCursor().position());
  }
  m_lastCellIndex = currentCellIndex();
  // Avoid splitting a Vi change-operator edit when returning from the command bar:
  // an operator entering insert mode keeps its deletion and insertion in one step.
  if (!m_inputModeInterface || !m_inputModeInterface->isUndoMergeAllEditsEnabled()) {
    commitUndoCheckpoint();
  }
  // Decision D7: only focusIn()/focusOut() are driven from here. For Vi this
  // is what restores the caret's blink state; the mode itself is neither
  // activated nor deactivated by a focus change.
  if (auto mode = getInputMode()) {
    mode->focusIn();
  }
  // The sheet is the focus object now, so its mode - not the editor's - owns
  // input method enablement.
  syncInputMethodToMode();
}

void TablePreviewSheet::focusOutEvent(QFocusEvent *p_event) {
  commitPreedit();
  // The cell the user was typing in is finished; the same edge that flushes
  // the commit debounce closes the undo step.
  commitUndoCheckpoint();
  if (m_document && m_document->documentLayout()) {
    m_document->documentLayout()->setConcealCursorPosition(-1);
  }
  if (auto mode = getInputMode()) {
    mode->focusOut();
  }
  VTextEdit::focusOutEvent(p_event);
  emit focusLost();
}

void TablePreviewSheet::mousePressEvent(QMouseEvent *p_event) {
  // A press INSIDE a cell rectangle collapses it first.
  //
  // This is the only place external move-drag can be stopped: on both Qt
  // majors QWidgetTextControlPrivate::startDrag() removes the source selection
  // after a successful Qt::MoveAction whose target is another widget, after the
  // drag returns and without passing through dropEvent(),
  // insertFromMimeData() or keyPressEvent(). With nothing selected there is
  // nothing for Qt to arm a drag from. A press OUTSIDE the rectangle is left
  // alone, so rubber-banding a new one still works.
  if (p_event && (p_event->buttons() & Qt::LeftButton) && !isReadOnly()) {
    const QTextCursor cursor = textCursor();
    if (cursor.hasComplexSelection()) {
      const QTextCursor clicked = cursorForPosition(p_event->pos());
      const int first = qMin(cursor.anchor(), cursor.position());
      const int last = qMax(cursor.anchor(), cursor.position());
      if (!clicked.isNull() && clicked.position() >= first && clicked.position() <= last) {
        collapseComplexSelectionForMutation();
      }
    }
  }

  // The base handler puts the caret at the exact character under the pointer,
  // which is the whole point of this substrate; it can also park it in the
  // block after the table when the click lands below the last row.
  VTextEdit::mousePressEvent(p_event);
  clampCursorIntoTable();
  if (m_document && m_document->documentLayout()) {
    m_document->documentLayout()->setConcealCursorPosition(textCursor().position());
  }
  if (p_event && p_event->button() == Qt::LeftButton &&
      p_event->modifiers().testFlag(Qt::ControlModifier)) {
    m_ctrlClickActive = true;
    m_ctrlClickDragged = false;
    m_ctrlClickPressPos = p_event->pos();
  } else {
    m_ctrlClickActive = false;
    m_ctrlClickDragged = false;
  }
}

void TablePreviewSheet::mouseMoveEvent(QMouseEvent *p_event) {
  if (p_event && m_ctrlClickActive && !m_ctrlClickDragged &&
      (p_event->pos() - m_ctrlClickPressPos).manhattanLength() >
          QApplication::startDragDistance()) {
    m_ctrlClickDragged = true;
  }
  VTextEdit::mouseMoveEvent(p_event);
}

void TablePreviewSheet::mouseDoubleClickEvent(QMouseEvent *p_event) {
  m_ctrlClickActive = false;
  m_ctrlClickDragged = false;
  VTextEdit::mouseDoubleClickEvent(p_event);
}

void TablePreviewSheet::mouseReleaseEvent(QMouseEvent *p_event) {
  const bool click =
      p_event && m_ctrlClickActive && !m_ctrlClickDragged &&
      (p_event->pos() - m_ctrlClickPressPos).manhattanLength() <= QApplication::startDragDistance();
  m_ctrlClickActive = false;
  m_ctrlClickDragged = false;
  VTextEdit::mouseReleaseEvent(p_event);
  if (click && p_event->button() == Qt::LeftButton &&
      p_event->modifiers().testFlag(Qt::ControlModifier) && !textCursor().hasSelection()) {
    const QTextCursor clicked = cursorForPosition(p_event->pos());
    if (!clicked.isNull()) {
      emit ctrlClickedAt(clicked.position());
    }
  }
}

void TablePreviewSheet::dropEvent(QDropEvent *p_event) {
  if (isReadOnly()) {
    VTextEdit::dropEvent(p_event);
    return;
  }

  // A drop is where an INTERNAL move-drag removes its source, and where a
  // replacement lands on whatever is selected. Both must act on one cell.
  collapseComplexSelectionForMutation();
  VTextEdit::dropEvent(p_event);
  clampCursorIntoTable();
}

void TablePreviewSheet::focusCell(int p_row, int p_column) {
  QTextTable *table = m_document ? m_document->table() : nullptr;
  if (!table || table->rows() <= 0 || table->columns() <= 0) {
    return;
  }

  // Clamped rather than trusted: after a delete the index the caret came from
  // may no longer exist, and removeRows()/removeColumns() can park the caret
  // in the trailing block a QTextDocument always keeps after a table.
  const QTextTableCell cell =
      table->cellAt(qBound(0, p_row, table->rows() - 1), qBound(0, p_column, table->columns() - 1));
  if (cell.isValid()) {
    setTextCursor(cell.firstCursorPosition());
  }

  clampCursorIntoTable();
  clampSelectionIntoOneCell();
}

QPoint TablePreviewSheet::gridSlotAt(const QPoint &p_viewportPos) const {
  QTextTable *table = m_document ? m_document->table() : nullptr;
  if (!table) {
    return QPoint(-1, -1);
  }

  const QTextCursor clicked = cursorForPosition(p_viewportPos);
  if (clicked.isNull() || clicked.currentTable() != table) {
    return QPoint(-1, -1);
  }

  const QTextTableCell cell = table->cellAt(clicked);
  if (!cell.isValid()) {
    return QPoint(-1, -1);
  }

  int row = cell.row();
  int column = cell.column();
  const int rowSpan = qMax(1, cell.rowSpan());
  const int colSpan = qMax(1, cell.columnSpan());
  if (rowSpan <= 1 && colSpan <= 1) {
    return QPoint(column, row);
  }

  // Inside a spanning cell the cell itself cannot answer which slot was hit:
  // QTextTableCell::row()/column() report the ORIGIN for every covered slot.
  // Compare the pointer against a row (or column) in which the candidate is one
  // slot wide instead. When every one of them spans it too there is nothing to
  // distinguish and the origin stands.
  auto *layout = m_document->document()->documentLayout();
  const QPointF docPos(p_viewportPos.x() + horizontalScrollBar()->value(),
                       p_viewportPos.y() + verticalScrollBar()->value());

  auto slotRect = [&](int p_row, int p_column, QRectF &p_rect) {
    if (!m_document->isOrigin(p_row, p_column) || m_document->colSpanAt(p_row, p_column) > 1 ||
        m_document->rowSpanAt(p_row, p_column) > 1) {
      return false;
    }
    const QTextTableCell probe = table->cellAt(p_row, p_column);
    if (!probe.isValid()) {
      return false;
    }
    p_rect = layout->blockBoundingRect(probe.firstCursorPosition().block());
    return p_rect.isValid();
  };

  if (colSpan > 1) {
    for (int c = column; c < column + colSpan; ++c) {
      for (int r = 0; r < table->rows(); ++r) {
        QRectF rect;
        if (!slotRect(r, c, rect)) {
          continue;
        }
        if (docPos.x() >= rect.left() && docPos.x() < rect.right()) {
          column = c;
        }
        break;
      }
    }
  }

  if (rowSpan > 1) {
    for (int r = row; r < row + rowSpan; ++r) {
      for (int c = 0; c < table->columns(); ++c) {
        QRectF rect;
        if (!slotRect(r, c, rect)) {
          continue;
        }
        if (docPos.y() >= rect.top() && docPos.y() < rect.bottom()) {
          row = r;
        }
        break;
      }
    }
  }

  return QPoint(column, row);
}

QMenu *TablePreviewSheet::buildTableMenu(QMenu *p_parent, bool p_offerMutations,
                                         const QPoint &p_slot) {
  QTextTable *table = m_document ? m_document->table() : nullptr;
  if (!table) {
    return nullptr;
  }

  const QTextTableCell cell = table->cellAt(textCursor());
  if (!cell.isValid()) {
    // No cell to be relative to, so "this row" and "this column" mean nothing.
    return nullptr;
  }

  // The LOGICAL slot the pointer resolved to, falling back to the caret's
  // origin when the click did not resolve one.
  const int row = p_slot.y() >= 0 ? p_slot.y() : cell.row();
  const int column = p_slot.x() >= 0 ? p_slot.x() : cell.column();

  // Do not mix a structural operation with an uncommitted adapter edit. The
  // ordinary text actions are still available on the active cell.
  const bool writable = !isReadOnly() && !m_pendingAtMenuOpen;

  auto menu = new QMenu(tr("Table"), p_parent);
  menu->setObjectName(QStringLiteral("TablePreviewTableMenu"));

  // Merge and Split are emitted unconditionally, unlike everything below.
  // Merge needs a live MULTI-CELL selection, and @p_offerMutations is false
  // precisely when a selection survived the click - which is exactly when a
  // merge is possible - so that suppression cannot gate it. Split is relative
  // to one cell like the row and column entries, but offering it beside Merge
  // is what makes the pair legible.
  {
    const QTextCursor selection = textCursor();
    QAction *merge = menu->addAction(tr("Merge Cells"));
    merge->setObjectName(QStringLiteral("MergeCells"));
    merge->setEnabled(writable && m_document->canMergeCells(selection));
    connect(merge, &QAction::triggered, this, [this, selection, row, column]() {
      if (!isReadOnly() && m_document->mergeCells(selection)) {
        focusCell(row, column);
      }
    });

    QAction *split = menu->addAction(tr("Split Cell"));
    split->setObjectName(QStringLiteral("SplitCell"));
    split->setEnabled(writable && m_document->canSplitCell(row, column));
    connect(split, &QAction::triggered, this, [this, row, column]() {
      if (!isReadOnly() && m_document->splitCell(row, column)) {
        focusCell(row, column);
      }
    });

    menu->addSeparator();
  }

  const QTextCursor selection = textCursor();
  const QRect rawRect = m_document->selectionRect(selection);
  const QRect selRect =
      rawRect.isValid()
          ? rawRect
          : QRect(cell.column(), cell.row(), qMax(1, cell.columnSpan()), qMax(1, cell.rowSpan()));
  const int selStartRow = selRect.top();
  const int selRowCount = selRect.height();
  const int selStartCol = selRect.left();
  const int selColCount = selRect.width();
  const QTextTableCell clickedCell = m_document->table()->cellAt(row, column);
  const int clickedOriginRow = clickedCell.isValid() ? clickedCell.row() : cell.row();
  const int clickedOriginCol = clickedCell.isValid() ? clickedCell.column() : cell.column();
  const int clickedRowSpan =
      clickedCell.isValid() ? qMax(1, clickedCell.rowSpan()) : qMax(1, cell.rowSpan());
  const int clickedColSpan =
      clickedCell.isValid() ? qMax(1, clickedCell.columnSpan()) : qMax(1, cell.columnSpan());
  const int clipRowCount = TablePreviewDocument::clipboardRowCount();
  const int clipColCount = TablePreviewDocument::clipboardColumnCount();

  auto addRowCopyCutPaste = [&]() {
    QAction *copyRows = menu->addAction(selRowCount > 1 ? tr("Copy Rows") : tr("Copy Row"));
    copyRows->setObjectName(QStringLiteral("CopyRows"));
    copyRows->setEnabled(m_document->canCopyRows(selStartRow, selRowCount));
    connect(copyRows, &QAction::triggered, this, [this, selStartRow, selRowCount]() {
      if (m_document) {
        m_document->copyRows(selStartRow, selRowCount);
      }
    });

    QAction *cutRows = menu->addAction(selRowCount > 1 ? tr("Cut Rows") : tr("Cut Row"));
    cutRows->setObjectName(QStringLiteral("CutRows"));
    cutRows->setEnabled(writable && m_document->canCutRows(selStartRow, selRowCount));
    connect(cutRows, &QAction::triggered, this, [this, selStartRow, selRowCount, column]() {
      if (!isReadOnly() && m_document && m_document->cutRows(selStartRow, selRowCount)) {
        focusCell(selStartRow, column);
      }
    });

    QAction *pasteRowsAbove =
        menu->addAction(clipRowCount > 1 ? tr("Paste Rows Above") : tr("Paste Row Above"));
    pasteRowsAbove->setObjectName(QStringLiteral("PasteRowsAbove"));
    pasteRowsAbove->setEnabled(writable && m_document->canPasteRowsAt(clickedOriginRow));
    connect(pasteRowsAbove, &QAction::triggered, this, [this, clickedOriginRow, column]() {
      if (!isReadOnly() && m_document && m_document->pasteRows(clickedOriginRow)) {
        focusCell(clickedOriginRow, column);
      }
    });

    QAction *pasteRowsBelow =
        menu->addAction(clipRowCount > 1 ? tr("Paste Rows Below") : tr("Paste Row Below"));
    pasteRowsBelow->setObjectName(QStringLiteral("PasteRowsBelow"));
    pasteRowsBelow->setEnabled(writable &&
                               m_document->canPasteRowsAt(clickedOriginRow + clickedRowSpan));
    connect(pasteRowsBelow, &QAction::triggered, this,
            [this, insertRow = clickedOriginRow + clickedRowSpan, column]() {
              if (!isReadOnly() && m_document && m_document->pasteRows(insertRow)) {
                focusCell(insertRow, column);
              }
            });
  };

  auto addColCopyCutPaste = [&]() {
    QAction *copyCols = menu->addAction(selColCount > 1 ? tr("Copy Columns") : tr("Copy Column"));
    copyCols->setObjectName(QStringLiteral("CopyColumns"));
    copyCols->setEnabled(m_document->canCopyColumns(selStartCol, selColCount));
    connect(copyCols, &QAction::triggered, this, [this, selStartCol, selColCount]() {
      if (m_document) {
        m_document->copyColumns(selStartCol, selColCount);
      }
    });

    QAction *cutCols = menu->addAction(selColCount > 1 ? tr("Cut Columns") : tr("Cut Column"));
    cutCols->setObjectName(QStringLiteral("CutColumns"));
    cutCols->setEnabled(writable && m_document->canCutColumns(selStartCol, selColCount));
    connect(cutCols, &QAction::triggered, this, [this, row, selStartCol, selColCount]() {
      if (!isReadOnly() && m_document && m_document->cutColumns(selStartCol, selColCount)) {
        focusCell(row, selStartCol);
      }
    });

    QAction *pasteColsLeft =
        menu->addAction(clipColCount > 1 ? tr("Paste Columns Left") : tr("Paste Column Left"));
    pasteColsLeft->setObjectName(QStringLiteral("PasteColumnsLeft"));
    pasteColsLeft->setEnabled(writable && m_document->canPasteColumnsAt(clickedOriginCol));
    connect(pasteColsLeft, &QAction::triggered, this, [this, row, clickedOriginCol]() {
      if (!isReadOnly() && m_document && m_document->pasteColumns(clickedOriginCol)) {
        focusCell(row, clickedOriginCol);
      }
    });

    QAction *pasteColsRight =
        menu->addAction(clipColCount > 1 ? tr("Paste Columns Right") : tr("Paste Column Right"));
    pasteColsRight->setObjectName(QStringLiteral("PasteColumnsRight"));
    pasteColsRight->setEnabled(writable &&
                               m_document->canPasteColumnsAt(clickedOriginCol + clickedColSpan));
    connect(pasteColsRight, &QAction::triggered, this,
            [this, row, insertCol = clickedOriginCol + clickedColSpan]() {
              if (!isReadOnly() && m_document && m_document->pasteColumns(insertCol)) {
                focusCell(row, insertCol);
              }
            });
  };

  if (p_offerMutations) {
    auto addOperation = [this, menu, writable](const QString &p_text, const QString &p_name,
                                               bool p_allowed, std::function<void()> p_operation) {
      QAction *action = menu->addAction(p_text);
      action->setObjectName(p_name);
      action->setEnabled(writable && p_allowed);
      connect(action, &QAction::triggered, this, [this, operation = std::move(p_operation)]() {
        if (!isReadOnly()) {
          operation();
        }
      });
      return action;
    };

    addOperation(tr("Insert Row Above"), QStringLiteral("InsertRowAbove"),
                 row >= m_document->protectedRows() && m_document->canInsertRow(),
                 [this, row, column]() {
                   if (m_document->insertRow(row)) {
                     focusCell(row, column);
                   }
                 });

    addOperation(tr("Insert Row Below"), QStringLiteral("InsertRowBelow"),
                 row + 1 >= m_document->protectedRows() && m_document->canInsertRow(),
                 [this, row, column]() {
                   if (m_document->insertRow(row + 1)) {
                     focusCell(row + 1, column);
                   }
                 });

    addOperation(tr("Move Row Up"), QStringLiteral("MoveRowUp"), m_document->canMoveRow(row, -1),
                 [this, row, column]() {
                   if (m_document->moveRow(row, -1)) {
                     focusCell(row - 1, column);
                   }
                 });

    addOperation(tr("Move Row Down"), QStringLiteral("MoveRowDown"), m_document->canMoveRow(row, 1),
                 [this, row, column]() {
                   if (m_document->moveRow(row, 1)) {
                     focusCell(row + 1, column);
                   }
                 });
    addRowCopyCutPaste();

    addOperation(tr("Delete Row"), QStringLiteral("DeleteRow"), m_document->canDeleteRow(row),
                 [this, row, column]() {
                   if (m_document->removeRow(row)) {
                     focusCell(row, column);
                   }
                 });

    menu->addSeparator();

    addOperation(tr("Insert Column Left"), QStringLiteral("InsertColumnLeft"),
                 m_document->canInsertColumn(), [this, row, column]() {
                   if (m_document->insertColumn(column)) {
                     focusCell(row, column);
                   }
                 });

    addOperation(tr("Insert Column Right"), QStringLiteral("InsertColumnRight"),
                 m_document->canInsertColumn(), [this, row, column]() {
                   if (m_document->insertColumn(column + 1)) {
                     focusCell(row, column + 1);
                   }
                 });

    addOperation(tr("Move Column Left"), QStringLiteral("MoveColumnLeft"),
                 m_document->canMoveColumn(column, -1), [this, row, column]() {
                   if (m_document->moveColumn(column, -1)) {
                     focusCell(row, column - 1);
                   }
                 });

    addOperation(tr("Move Column Right"), QStringLiteral("MoveColumnRight"),
                 m_document->canMoveColumn(column, 1), [this, row, column]() {
                   if (m_document->moveColumn(column, 1)) {
                     focusCell(row, column + 1);
                   }
                 });
    addColCopyCutPaste();

    addOperation(tr("Delete Column"), QStringLiteral("DeleteColumn"),
                 m_document->canDeleteColumn(column), [this, row, column]() {
                   if (m_document->removeColumn(column)) {
                     focusCell(row, column);
                   }
                 });

    menu->addSeparator();

    auto alignmentMenu = menu->addMenu(tr("Alignment"));
    alignmentMenu->setObjectName(QStringLiteral("TablePreviewAlignmentMenu"));
    auto group = new QActionGroup(alignmentMenu);
    group->setExclusive(true);

    const PreviewTableAlignment current = m_document->columnAlignment(column);
    // HTML alignment is cell-local; a column declaration can represent more.
    const bool alignable = m_document->canAlignColumn(column);

    const struct {
      PreviewTableAlignment m_alignment;
      const char *m_name;
      QString m_text;
    } entries[] = {
        {PreviewTableAlignment::None, "AlignmentDefault", tr("Default")},
        {PreviewTableAlignment::Left, "AlignmentLeft", tr("Left")},
        {PreviewTableAlignment::Center, "AlignmentCenter", tr("Center")},
        {PreviewTableAlignment::Right, "AlignmentRight", tr("Right")},
    };

    for (const auto &entry : entries) {
      QAction *action = alignmentMenu->addAction(entry.m_text);
      action->setObjectName(QString::fromLatin1(entry.m_name));
      action->setCheckable(true);
      action->setChecked(entry.m_alignment == current);
      action->setEnabled(writable && alignable);
      group->addAction(action);

      const PreviewTableAlignment alignment = entry.m_alignment;
      connect(action, &QAction::triggered, this, [this, row, column, alignment]() {
        // A no-op returns false and arms nothing; a real change reaches the
        // commit machinery as the document change the re-formatting is.
        if (!isReadOnly() && m_document->setColumnAlignment(column, alignment)) {
          focusCell(row, column);
        }
      });
    }

    menu->addSeparator();

    addOperation(tr("Resize Table"), QStringLiteral("ResizeTable"), m_document->canResizeTable(),
                 [this, row, column]() { promptResizeTable(row, column); });

    // Only after entries were actually emitted: without them the submenu would
    // otherwise open with a leading separator.
    menu->addSeparator();
  } else {
    addRowCopyCutPaste();
    menu->addSeparator();
    addColCopyCutPaste();
    menu->addSeparator();
  }

  // Deliberately not routed through addOperation(): copying is a read, so it
  // must not be gated by writable. The payloads are computed once, here, so
  // the enabled state and what lands on the clipboard cannot disagree - the
  // serializer returns an empty string for contents it cannot represent (an
  // empty matrix, a zero width, a cell holding a line separator).
  const bool custom = m_document->hasAdapter();
  const QString source = m_document->clipboardSource(m_alignSource);
  const QString html = m_document->toHtml();

  auto *copySource = menu->addAction(custom ? tr("Copy as AsciiDoc") : tr("Copy as Markdown"));
  copySource->setObjectName(custom ? QStringLiteral("CopyAsAsciiDoc")
                                   : QStringLiteral("CopyAsMarkdown"));
  copySource->setEnabled(!source.isEmpty());
  connect(copySource, &QAction::triggered, this,
          [source]() { QGuiApplication::clipboard()->setText(source); });

  QAction *copyHtml = menu->addAction(tr("Copy as HTML"));
  copyHtml->setObjectName(QStringLiteral("CopyAsHtml"));
  copyHtml->setEnabled(!html.isEmpty());
  connect(copyHtml, &QAction::triggered, this, [html]() {
    // Both flavours on purpose: a rich target pastes the rendered table, and a
    // plain-text target gets the markup rather than nothing.
    auto mime = new QMimeData();
    mime->setHtml(html);
    mime->setText(html);
    // The clipboard takes ownership.
    QGuiApplication::clipboard()->setMimeData(mime);
  });

  menu->addSeparator();

  QAction *deleteTable = menu->addAction(tr("Delete Table"));
  deleteTable->setObjectName(QStringLiteral("DeleteTable"));
  deleteTable->setEnabled(writable && m_document->canDeleteTable());
  connect(deleteTable, &QAction::triggered, this, &TablePreviewSheet::deleteTableRequested);

  return menu;
}

void TablePreviewSheet::promptResizeTable(int p_row, int p_column) {
  if (!m_document || isReadOnly() || !m_document->canResizeTable() ||
      (m_canStartStructuralDialog && !m_canStartStructuralDialog())) {
    return;
  }

  const int currentRows = m_document->rowCount();
  const int currentCols = m_document->columnCount();
  const int minRows = m_document->minimumRowCount();
  const TablePreviewDocument *preDocument = m_document;
  const quint64 preStructure = m_document->structureGeneration();

  QPointer<TablePreviewSheet> selfGuard(this);
  QPointer<QDialog> dlg(new QDialog(this));
  dlg->setAttribute(Qt::WA_DeleteOnClose);
  dlg->setObjectName(QStringLiteral("TablePreviewResizeDialog"));
  dlg->setWindowTitle(tr("Resize Table"));

  auto *form = new QFormLayout(dlg);
  auto *rowSpin = new QSpinBox(dlg);
  rowSpin->setObjectName(QStringLiteral("RowCountSpinBox"));
  rowSpin->setRange(minRows, TablePreviewDocument::c_maxCells);
  rowSpin->setValue(currentRows);

  auto *colSpin = new QSpinBox(dlg);
  colSpin->setObjectName(QStringLiteral("ColumnCountSpinBox"));
  colSpin->setRange(1, TablePreviewDocument::c_maxColumns);
  colSpin->setValue(currentCols);

  auto *limitLabel = new QLabel(dlg);
  limitLabel->setObjectName(QStringLiteral("ResizeLimitLabel"));
  limitLabel->setVisible(false);

  auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, dlg);
  buttons->setObjectName(QStringLiteral("ResizeDialogButtons"));

  form->addRow(tr("Rows:"), rowSpin);
  form->addRow(tr("Columns:"), colSpin);
  form->addRow(limitLabel);
  form->addRow(buttons);

  auto updateValidity = [rowSpin, colSpin, limitLabel, buttons]() {
    const qint64 cells = qint64(rowSpin->value()) * qint64(colSpin->value());
    const bool ok = cells <= qint64(TablePreviewDocument::c_maxCells);
    if (QPushButton *okButton = buttons->button(QDialogButtonBox::Ok)) {
      okButton->setEnabled(ok);
    }
    if (ok) {
      limitLabel->setVisible(false);
    } else {
      limitLabel->setText(tr("Maximum %1 cells allowed").arg(TablePreviewDocument::c_maxCells));
      limitLabel->setVisible(true);
    }
  };
  updateValidity();

  connect(rowSpin, QOverload<int>::of(&QSpinBox::valueChanged), dlg,
          [updateValidity](int) { updateValidity(); });
  connect(colSpin, QOverload<int>::of(&QSpinBox::valueChanged), dlg,
          [updateValidity](int) { updateValidity(); });
  connect(buttons, &QDialogButtonBox::accepted, dlg, &QDialog::accept);
  connect(buttons, &QDialogButtonBox::rejected, dlg, &QDialog::reject);

  int chosenRows = currentRows;
  int chosenCols = currentCols;
  connect(dlg, &QDialog::accepted, dlg, [&chosenRows, &chosenCols, rowSpin, colSpin]() {
    chosenRows = rowSpin->value();
    chosenCols = colSpin->value();
  });

  m_activeDialog = dlg;
  const int rc = dlg->exec();
  if (!selfGuard) {
    return;
  }
  if (m_activeDialog == dlg) {
    m_activeDialog.clear();
  }
  if (rc != QDialog::Accepted || isReadOnly() || m_document != preDocument || !m_document ||
      m_document->structureGeneration() != preStructure ||
      (m_canStartStructuralDialog && !m_canStartStructuralDialog()) ||
      !m_document->canResizeTable(chosenRows, chosenCols)) {
    return;
  }

  if (m_document->resizeTable(chosenRows, chosenCols) && selfGuard) {
    focusCell(p_row, p_column);
  }
}

QMenu *TablePreviewSheet::createContextMenu(const QPoint &p_viewportPos) {
  QTextTable *table = m_document ? m_document->table() : nullptr;
  const QTextCursor clicked = cursorForPosition(p_viewportPos);
  // Deliberately not clamped: a click below the last row lands in the shrunken
  // block a QTextDocument always keeps after a table, and clamping that into
  // the nearest cell would offer row and column operations relative to a cell
  // the user never pointed at.
  const bool hitACell = table && !clicked.isNull() && clicked.currentTable() == table &&
                        table->cellAt(clicked).isValid();

  if (hitACell) {
    // "This row" and "this column" have to mean the cell the user pointed at,
    // not the one the caret happens to be in. A click inside an existing
    // selection is left alone, so a right click on a selection can still act
    // on it - that is what the standard menu's Cut and Copy are relative to.
    const QTextCursor caret = textCursor();
    bool insideSelection = false;
    if (caret.hasSelection()) {
      if (caret.hasComplexSelection()) {
        const QRect rect = m_document->selectionRect(caret);
        const QPoint slot = gridSlotAt(p_viewportPos);
        insideSelection = rect.isValid() && slot.x() >= 0 && slot.y() >= 0 && rect.contains(slot);
      } else {
        insideSelection = clicked.position() >= qMin(caret.anchor(), caret.position()) &&
                          clicked.position() <= qMax(caret.anchor(), caret.position());
      }
    }
    if (!insideSelection) {
      setTextCursor(clicked);
    }
  }

  // A surviving selection means the right click was aimed at the text, not at
  // the table: the standard menu's Cut, Copy and Delete are what it is for,
  // and a row or column operation would silently act on something else. The
  // whole-table copies are a read and stay offered either way. Read after the
  // retargeting above, which collapses the selection whenever the click landed
  // outside it.
  const bool offerMutations = !textCursor().hasSelection();

  // Null for a document which cannot offer one at all; the caller still gets a
  // menu, because the table operations below are appended to it.
  QMenu *menu = createStandardContextMenu(p_viewportPos);
  if (!menu) {
    menu = new QMenu(this);
  }

  // The standard menu's Cut and Delete never reach keyPressEvent(), so they are
  // re-pointed at gated handlers. Qt names them; disconnecting first is what
  // makes this a replacement rather than an extra handler running after the
  // base one has already mutated.
  for (QAction *action : menu->actions()) {
    const QString name = action->objectName();
    if (name == QStringLiteral("edit-cut")) {
      action->disconnect();
      connect(action, &QAction::triggered, this, [this]() { cut(); });
    } else if (name == QStringLiteral("edit-delete")) {
      action->disconnect();
      connect(action, &QAction::triggered, this, [this]() {
        if (isReadOnly()) {
          return;
        }
        collapseComplexSelectionForMutation();
        QTextCursor cursor = textCursor();
        if (cursor.hasSelection()) {
          replaceCellSelection(cursor, QString());
          setTextCursor(cursor);
        }
      });
    }
  }

  if (hitACell) {
    if (QMenu *tableMenu = buildTableMenu(menu, offerMutations, gridSlotAt(p_viewportPos))) {

      // At the front, not appended: the table operations are what the sheet is
      // right-clicked for, and QTextEdit's standard menu ends with entries -
      // Select All among them - which would otherwise bury them.
      QAction *first = menu->actions().isEmpty() ? nullptr : menu->actions().first();
      if (first) {
        menu->insertMenu(first, tableMenu);
        menu->insertSeparator(first);
      } else {
        menu->addMenu(tableMenu);
      }
    }
  }

  if (hitACell && !textCursor().hasSelection()) {
    QAction *first = menu->actions().isEmpty() ? nullptr : menu->actions().first();
    const QPointF docPos(p_viewportPos.x() + horizontalScrollBar()->value(),
                         p_viewportPos.y() + verticalScrollBar()->value());
    const int previewImgPos = m_document ? m_document->inlineImagePositionAt(docPos) : -1;
    emit contextMenuCreated(menu, first,
                            previewImgPos >= 0 ? previewImgPos : textCursor().position());
  }

  return menu;
}

void TablePreviewSheet::contextMenuEvent(QContextMenuEvent *p_event) {
  // Already in viewport coordinates: the scroll area forwards the click which
  // landed on its viewport without retranslating it, and both scroll bars are
  // off, so there is no offset to add either.
  QPointer<TablePreviewSheet> guard(this);
  emit contextMenuOpening();
  if (!guard) {
    return;
  }
  const bool keyboard = p_event->reason() == QContextMenuEvent::Keyboard;
  const auto pos = keyboard ? cursorRect().center() : p_event->pos();
  QPointer<QMenu> menu = createContextMenu(pos);
  m_activeMenu = menu;
  menu->exec(keyboard ? viewport()->mapToGlobal(pos) : p_event->globalPos());
  delete menu.data();
  if (guard) {
    m_activeMenu.clear();
    emit contextMenuClosed();
  }
  p_event->accept();
}

void TablePreviewSheet::resizeEvent(QResizeEvent *p_event) {
  // QTextEdit re-lays the document out for the new viewport width, which emits
  // documentSizeChanged for a size the host itself chose.
  QScopedValueRollback<bool> guard(m_applyingGeometry, true);
  VTextEdit::resizeEvent(p_event);
  if (m_document) {
    if (inlinePreviewsDeferred()) {
      m_document->markInlinePreviewSizeRefreshPending();
    } else {
      m_document->refreshInlinePreviewSizes();
    }
  }
}

QVariant TablePreviewSheet::inputMethodQuery(Qt::InputMethodQuery p_query) const {
  const auto selection = sourceSelection();
  if (selection.m_row < 0) {
    return VTextEdit::inputMethodQuery(p_query);
  }
  const auto cell = m_document->table()->cellAt(selection.m_row, selection.m_column);
  switch (p_query) {
  case Qt::ImSurroundingText:
    return m_document->sourceText(cell.firstPosition(), cell.lastPosition());
  case Qt::ImCurrentSelection: {
    const auto effective = getSelection();
    return effective.isValid() ? m_document->sourceText(effective.start(), effective.end())
                               : QString();
  }
  case Qt::ImCursorPosition:
  case Qt::ImAbsolutePosition:
    return selection.m_caret;
  case Qt::ImAnchorPosition:
    return selection.m_anchor;
  case Qt::ImTextBeforeCursor:
    return m_document->sourceText(cell.firstPosition(), textCursor().position());
  case Qt::ImTextAfterCursor:
    return m_document->sourceText(textCursor().position(), cell.lastPosition());
  default:
    // In particular ImCursorRectangle remains in the actual decorated layout.
    return VTextEdit::inputMethodQuery(p_query);
  }
}

void TablePreviewSheet::inputMethodEvent(QInputMethodEvent *p_event) {
  if (!p_event) {
    VTextEdit::inputMethodEvent(p_event);
    return;
  }
  const auto cleanupGuard =
      qScopeGuard([this, emptyPreedit = p_event->preeditString().isEmpty()]() {
        if (emptyPreedit) {
          schedulePendingConcealCleanupIfIdle();
        }
      });
  if (m_cancellingComposition) {
    // A platform callback from inside cancelComposition()'s reset(). Cancelling
    // is neither committing nor deleting, so it is discarded outright.
    qCDebug(previewTableLog) << "discarded an input method event raised by the reset";
    p_event->accept();
    return;
  }

  if (isReadOnly()) {
    // Qt does not enforce read-only on this path at all: a read-only QTextEdit
    // keeps Qt::TextSelectableByMouse, and QWidgetTextControl accepts an input
    // method event for a selectable control. Stripping the commit is not
    // enough either - installing a *changed* preedit removes the current
    // selection first, so even a commit-free event would delete cell text. So
    // the whole event is refused, and a composition which was still open when
    // the sheet became a viewer is cancelled by the reset in
    // TablePreviewWidget::applyEditability().
    qCDebug(previewTableLog) << "refused an input method event on a read-only sheet";
    p_event->accept();
    return;
  }

  ++m_inputMethodEventDepth;
  struct EventGuard {
    TablePreviewSheet *m_sheet;
    ~EventGuard() {
      --m_sheet->m_inputMethodEventDepth;
      m_sheet->finishInlinePreviewTransaction();
    }
  } eventGuard{this};

  // A Selection attribute is resolved by QWidgetTextControl in an intermediate
  // document state - after the current selection has been removed and after
  // the commit has been applied - which no pre-flight check can predict, and
  // it emits neither cursorPositionChanged() nor selectionChanged() when only
  // the anchor moves, so neither clamp would catch the result. Honoring one
  // which leaves the cell would hand a cross-frame selection to the next Cut
  // or Delete, and removing a selection across a frame boundary removes the
  // frame. So they are dropped rather than guessed at, and an ordinary
  // composition only needs the caret to follow the commit, which it does.
  bool droppedSelection = false;
  QList<QInputMethodEvent::Attribute> attributes;
  attributes.reserve(p_event->attributes().size());
  for (const auto &attribute : p_event->attributes()) {
    if (attribute.type == QInputMethodEvent::Selection) {
      droppedSelection = true;
      continue;
    }

    attributes.append(attribute);
  }

  // Forward everything except the commit, so the composition state stays
  // consistent while the document contents are left alone.
  auto forwardWithoutTheCommit = [this, p_event, &attributes]() {
    QInputMethodEvent filtered(p_event->preeditString(), attributes);
    VTextEdit::inputMethodEvent(&filtered);
    p_event->accept();
  };

  const QString commit = p_event->commitString();
  const int replacementLength = p_event->replacementLength();
  // An empty commit string with a replacement length is not a pure preedit -
  // that is how an input method deletes surrounding text.
  if (commit.isEmpty() && replacementLength == 0) {
    // A preedit is not in the document at all, so nothing else has to be
    // confined -- but INSTALLING one removes the current selection first, so a
    // cell rectangle still has to be collapsed before Qt can take the frame
    // apart through it.
    collapseComplexSelectionForMutation();
    SourceEditGuard sourceEdit(hasSelection() ? this : nullptr);
    if (!droppedSelection) {
      VTextEdit::inputMethodEvent(p_event);
      return;
    }

    qCDebug(previewTableLog) << "dropped an input method selection";
    forwardWithoutTheCommit();
    return;
  }

  // Classify before touching the document. A payload which is nothing but
  // line separators is refused exactly as a paste is, and refusing it must not
  // delete what is selected - which is why this comes before the removal
  // below. The same separator policy otherwise: a cell holds one block.
  const QString sanitized = hasLineSeparator(commit)
                                ? (hasCellContent(commit) ? sanitizeForCell(commit) : QString())
                                : commit;
  if (sanitized.isEmpty() && replacementLength == 0) {
    qCDebug(previewTableLog) << "refused an input method commit which is nothing but line"
                             << "separators";
    forwardWithoutTheCommit();
    return;
  }

  if (sanitized != commit) {
    qCDebug(previewTableLog) << "sanitized a committed input method string";
  }

  // Everything below changes the document.
  clampCursorIntoTable();
  collapseComplexSelectionForMutation();

  SourceEditGuard sourceEdit(this);

  // Remove the - by now confined - selection here rather than letting the base
  // do it. QWidgetTextControl resolves replacementStart()/replacementLength()
  // against the cursor it is left with *after* that removal, so collapsing it
  // first is what makes the interval computed below the one it will really
  // use; clamping against the pre-removal caret would not bound anything.
  {
    QTextCursor selection = textCursor();
    if (selection.hasSelection()) {
      if (!sanitized.isEmpty() && replacementLength == 0 && p_event->replacementStart() == 0 &&
          p_event->preeditString().isEmpty()) {
        replaceCellSelection(selection, sanitized);
        setTextCursor(selection);
        resetInsertionFormat();
        p_event->accept();
        return;
      }
      replaceCellSelection(selection, QString());
      setTextCursor(selection);
    }
  }
  QTextTable *table = m_document ? m_document->table() : nullptr;
  const QTextCursor cursor = textCursor();
  const QTextTableCell cell = table ? table->cellAt(cursor.position()) : QTextTableCell();
  if (!cell.isValid()) {
    // Nothing to anchor the replacement against, and letting it land outside
    // the table is exactly what must not happen.
    p_event->accept();
    return;
  }

  const int position = cursor.position();
  const int first = cell.firstPosition();
  const int last = cell.lastPosition();

  // The range the base will apply, now that the cursor is collapsed:
  // [position + replacementStart(), + replacementLength()). A negative start
  // or an overlong length would reach across the frame boundary.
  const qint64 rawStart = qint64(position) + p_event->replacementStart();
  const int start = int(qBound(qint64(first), rawStart, qint64(last)));
  const int end = int(qBound(qint64(start), rawStart + replacementLength, qint64(last)));

  QInputMethodEvent replacement(p_event->preeditString(), attributes);
  replacement.setCommitString(sanitized, start - position, end - start);
  // The commit is an insertion like any other: it must not inherit the
  // highlighting of the character to its left.
  resetInsertionFormat();
  VTextEdit::inputMethodEvent(&replacement);
  p_event->accept();
}

bool TablePreviewSheet::canInsertFromMimeData(const QMimeData *p_source) const {
  if (!p_source) {
    return false;
  }
  bool handled = false;
  bool allowed = false;
  emit const_cast<TablePreviewSheet *>(this)->canInsertFromMimeDataRequested(p_source, &handled,
                                                                             &allowed);
  if (handled) {
    return allowed && !isReadOnly();
  }
  return p_source->hasText() && hasCellContent(p_source->text());
}

QMimeData *TablePreviewSheet::createMimeDataFromSelection() const {
  auto mime = new QMimeData();
  if (m_document && m_document->isIntact()) {
    const auto cursor = textCursor();
    if (cursor.hasComplexSelection()) {
      const QRect rectangle = m_document->selectionRect(cursor);
      QStringList rows;
      for (int row = rectangle.top(); row <= rectangle.bottom(); ++row) {
        QStringList cells;
        for (int column = rectangle.left(); column <= rectangle.right(); ++column) {
          if (m_document->isOrigin(row, column)) {
            const auto cell = m_document->table()->cellAt(row, column);
            cells.append(m_document->sourceText(cell.firstPosition(), cell.lastPosition()));
          } else {
            cells.append(QString());
          }
        }
        rows.append(cells.join(QLatin1Char('\t')));
      }
      mime->setText(rows.join(QLatin1Char('\n')));
    } else {
      const auto selection = getSelection();
      if (selection.isValid()) {
        int start = selection.start();
        int end = selection.end();
        expandSelectionInProjection(start, end);
        mime->setText(m_document->sourceText(start, end));
      }
    }
  }
  emit const_cast<TablePreviewSheet *>(this)->createMimeDataFromSelectionRequested(mime);
  return mime;
}

void TablePreviewSheet::insertFromMimeData(const QMimeData *p_source) {
  if (!p_source || isReadOnly()) {
    return;
  }

  // A drop puts the caret where it landed, which can be the block after the
  // table, and a paste replaces whatever is selected.
  clampCursorIntoTable();
  collapseComplexSelectionForMutation();

  bool handled = false;
  emit insertFromMimeDataRequested(p_source, &handled);
  if (handled) {
    return;
  }

  const QString text = p_source->text();
  if (!hasCellContent(text)) {
    qCDebug(previewTableLog) << "refused a payload which is nothing but line separators";
    return;
  }

  // Drops arrive here after Qt has resolved the decorated hit position.
  SourceEditGuard sourceEdit(this);
  const QString sanitized = sanitizeForCell(text);
  if (m_document && m_document->hasPersistentConcealment()) {
    QTextCursor cursor = textCursor();
    if (cursor.hasSelection()) {
      replaceCellSelection(cursor, sanitized);
      setTextCursor(cursor);
      resetInsertionFormat();
      return;
    }
  }
  resetInsertionFormat();
  // THE one controlled insertion route. Qualified so it reaches the base
  // implementation rather than the refusing shadow: everything dangerous about
  // insertPlainText() has already been answered above - the selection has been
  // collapsed into one cell, the caret is inside the table, and the payload has
  // been stripped of every separator the serializer rejects.
  QTextEdit::insertPlainText(sanitized);
}

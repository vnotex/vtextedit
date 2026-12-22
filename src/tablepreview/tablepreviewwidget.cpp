#include "tablepreviewwidget.h"

#include <QDialog>
#include <QFontMetricsF>
#include <QMenu>
#include <QScopedValueRollback>
#include <QScrollBar>
#include <QTextBlock>
#include <QTextDocument>
#include <QTextFragment>
#include <QTextLayout>
#include <QTextTable>
#include <QTimer>
#include <QVBoxLayout>
#include <QtMath>

#include <markdowneditor/previewlogging.h>
#include <texteditor/inputmodestatuswidget.h>

using namespace vte;
using namespace vte::table;

// ---------------------------------------------------------------------------
// TablePreviewWidget
// ---------------------------------------------------------------------------

const qreal TablePreviewWidget::c_widthFraction = 1.0;

const int TablePreviewWidget::c_commitDebounceMs = 1000;

TablePreviewWidget::TablePreviewWidget(PreviewWidgetContext *p_context, QWidget *p_parent)
    : PreviewWidget(p_context, p_parent), m_document(new TablePreviewDocument()) {
  auto layout = new QVBoxLayout(this);
  layout->setContentsMargins(0, 0, 0, 0);
  layout->setSpacing(0);

  m_sheet = new TablePreviewSheet(this);
  m_sheet->setTableDocument(m_document.data());
  m_sheet->m_canStartStructuralDialog = [this]() {
    return !m_suppressed && m_authoritative &&
           (!m_adapter || (!m_adapterSuspended && !hasPendingEdits()));
  };
  layout->addWidget(m_sheet);

  // The host only consults heightForWidth() when the policy advertises it, and
  // that is the only hook which sees the width the band actually gets.
  QSizePolicy policy = sizePolicy();
  policy.setHeightForWidth(true);
  setSizePolicy(policy);

  m_commitTimer = new QTimer(this);
  m_commitTimer->setSingleShot(true);
  m_commitTimer->setInterval(c_commitDebounceMs);
  connect(m_commitTimer, &QTimer::timeout, this, &TablePreviewWidget::handleCommitTimeout);

  connect(m_document->document(), &QTextDocument::contentsChanged, this,
          &TablePreviewWidget::handleContentsChanged);
  // Records which revision really changed characters; see
  // handleContentsChanged(). Connected first so the revision is up to date by
  // the time the paired contentsChanged is delivered - Qt emits
  // contentsChange before contentsChanged.
  connect(m_document->document(), &QTextDocument::contentsChange, this,
          [this](int p_position, int p_charsRemoved, int p_charsAdded) {
            if (m_applyingSource || m_document->isApplyingInlinePreviews() ||
                (p_charsRemoved == 0 && p_charsAdded == 0)) {
              return;
            }
            m_sourceChangePending = true;
            if (m_pendingHighlightStart >= 0) {
              // Further edits can shift the earlier interval's endpoints.
              m_pendingHighlightAll = true;
            } else {
              m_pendingHighlightStart = p_position;
              m_pendingHighlightEnd = p_position + p_charsAdded;
            }
          });
  connect(m_sheet, &TablePreviewSheet::cellLeft, this, &TablePreviewWidget::handleCellLeft);
  connect(m_sheet, &TablePreviewSheet::finishCellRequested, this, [this](bool p_cancel) {
    if (m_commitInFlight) {
      return;
    }
    if (p_cancel) {
      QPointer<TablePreviewWidget> guard(this);
      m_sheet->cancelComposition();
      if (guard && hasPendingCommit() && !m_suppressed && m_authoritative) {
        resetFromSource();
      }
      if (guard) {
        emit focusEscapeRequested(FocusEscapeDirection::Keep);
      }
    } else {
      flushPendingCommit();
    }
  });
  connect(m_sheet, &TablePreviewSheet::focusLost, this, &TablePreviewWidget::handleFocusLost);
  connect(m_sheet, &TablePreviewSheet::selectedTextHighlightChanged, this,
          [this](const QString &p_text) {
            if (m_applyingSource) {
              return;
            }
            emit selectedTextHighlightChanged(p_text);
            if (auto *ctx = previewContext()) {
              ctx->notifySelectedTextChanged();
            }
          });
  connect(m_sheet, &TablePreviewSheet::focusEscapeRequested, this,
          &TablePreviewWidget::handleEscapeRequested);
  connect(m_sheet, &TablePreviewSheet::undoRequested, this,
          &TablePreviewWidget::handleUndoRequested);
  connect(m_sheet, &TablePreviewSheet::redoRequested, this,
          &TablePreviewWidget::handleRedoRequested);
  connect(m_sheet, &TablePreviewSheet::deleteTableRequested, this,
          &TablePreviewWidget::handleDeleteTableRequested);
  connect(m_sheet, &TablePreviewSheet::contextMenuOpening, this,
          &TablePreviewWidget::handleContextMenuOpening);
  connect(m_sheet, &TablePreviewSheet::contextMenuClosed, this,
          &TablePreviewWidget::handleContextMenuClosed);
  connect(m_sheet, &TablePreviewSheet::inputModeStatusWidgetChanged, this,
          &TablePreviewWidget::inputModeStatusWidgetChanged);

  // The host's event filter watches this widget, not the sheet inside it, so
  // the sheet cannot reach it through updateGeometry() alone.
  connect(m_sheet, &TablePreviewSheet::preferredGeometryChanged, this,
          &TablePreviewWidget::handlePreferredGeometryChanged);
  connect(m_sheet, &TablePreviewSheet::inlinePreviewsReady, this,
          &TablePreviewWidget::applyDeferredInlinePreviews);

  if (p_context) {
    connect(p_context, &PreviewWidgetContext::replacementFinished, this,
            &TablePreviewWidget::handleReplacementFinished);
  }

  m_sheet->refreshFormats();
}

TablePreviewWidget::~TablePreviewWidget() {
  // The sheet renders the document m_document owns, and members are destroyed
  // before ~QObject tears the child widgets down. Drop the sheet here so it
  // can never lay out a document which is already gone.
  delete m_sheet;
  m_sheet = nullptr;
}

QVector<PreviewElementType> TablePreviewWidget::supportedTypes() const {
  return QVector<PreviewElementType>() << PreviewElementType::Table;
}

void TablePreviewWidget::setSyntaxStyles(const QVector<QTextCharFormat> &p_styles,
                                         int p_parseOptions) {
  QScopedValueRollback<bool> applying(m_applyingSource, true);
  m_document->setSyntaxStyles(p_styles, p_parseOptions);
  m_sheet->refreshPalette();
  if (m_document->refreshCellSyntaxFormats()) {
    updateGeometry();
  }
}

void TablePreviewWidget::setHeaderFormat(const QTextCharFormat &p_format) {
  if (!m_document->setHeaderFormat(p_format)) {
    return;
  }
  QScopedValueRollback<bool> applying(m_applyingSource, true);
  if (m_document->refreshCellSyntaxFormats()) {
    updateGeometry();
  }
}

void TablePreviewWidget::setConcealRules(const MarkdownConcealRules &p_rules,
                                         const QTextCharFormat &p_compactFormat) {
  if (m_document) {
    m_document->setConcealRules(p_rules, p_compactFormat);
    if (m_sheet) {
      const bool persistent = m_document->hasPersistentConcealment();
      m_sheet->setCursorProjectionEnabled(persistent);
      if (persistent) {
        m_sheet->normalizeCursorInProjection();
      }
    }
  }
}

void TablePreviewWidget::setInlinePreviews(PreviewData::Source p_source,
                                           const QVector<TableCellInlinePreview> &p_previews) {
  if (p_source != PreviewData::ImageLink && p_source != PreviewData::MathBlock) {
    return;
  }
  const auto structure = m_document->structureGeneration();
  if (structure != m_pendingInlinePreviewStructure) {
    m_pendingInlinePreviews.clear();
    m_pendingInlinePreviewStructure = structure;
  }
  if (p_previews.isEmpty()) {
    invalidateInlinePreviews(p_source);
  } else {
    m_pendingInlinePreviews.insert(p_source, p_previews);
  }
  applyDeferredInlinePreviews();
}

void TablePreviewWidget::invalidateInlinePreviews(PreviewData::Source p_source) {
  // No document mutation or callbacks: the host may be blocked in a layout or
  // factory callback. Bump the generation and retain the clear independently of new data.
  m_pendingInlinePreviews.remove(p_source);
  m_pendingInlinePreviewClears |= 1 << p_source;
  ++m_document->m_inlinePreviewGenerations[p_source];
}

void TablePreviewWidget::revalidateInlinePreviews() {
  m_inlinePreviewRevalidationPending = true;
  applyDeferredInlinePreviews();
}

void TablePreviewWidget::applyDeferredInlinePreviews() {
  const bool sizeRefreshPending = m_document && m_document->inlinePreviewSizeRefreshPending();
  if (!m_sheet || m_sheet->inlinePreviewsDeferred() || m_applyingCellPreviews ||
      (m_pendingInlinePreviews.isEmpty() && !m_pendingInlinePreviewClears &&
       !m_inlinePreviewRevalidationPending && !sizeRefreshPending)) {
    return;
  }
  {
    QScopedValueRollback<bool> applying(m_applyingCellPreviews, true);
    QScopedValueRollback<bool> clamping(m_sheet->m_clampingCursor, true);
    const auto selection = m_sheet->sourceSelection();
    const QTextCursor cursor = m_sheet->textCursor();
    const int horizontal = m_sheet->horizontalScrollBar()->value();
    const int vertical = m_sheet->verticalScrollBar()->value();
    do {
      const auto structure = m_pendingInlinePreviewStructure;
      auto pending = std::move(m_pendingInlinePreviews);
      const int clears = m_pendingInlinePreviewClears;
      m_pendingInlinePreviews.clear();
      m_pendingInlinePreviewClears = 0;
      m_inlinePreviewRevalidationPending = false;
      for (auto source : {PreviewData::ImageLink, PreviewData::MathBlock}) {
        if (clears & (1 << source)) {
          m_document->clearInlinePreviews(source);
        }
      }
      if (structure == m_document->structureGeneration()) {
        for (auto it = pending.cbegin(); it != pending.cend(); ++it) {
          m_document->setInlinePreviews(static_cast<PreviewData::Source>(it.key()), it.value());
        }
      }
      m_document->revalidateInlinePreviews();
      if (m_document->consumeInlinePreviewSizeRefreshPending()) {
        m_document->refreshInlinePreviewSizes();
      }
    } while (!m_sheet->inlinePreviewsDeferred() &&
             (!m_pendingInlinePreviews.isEmpty() || m_pendingInlinePreviewClears ||
              m_inlinePreviewRevalidationPending || m_document->inlinePreviewSizeRefreshPending()));
    if (selection.m_row >= 0) {
      m_sheet->restoreSourceSelection(selection);
    } else {
      // A table rectangle is not an ordinary source selection. Keep the live Qt
      // cursor intact without losing the grid selection.
      m_sheet->setTextCursor(cursor);
    }
    m_sheet->horizontalScrollBar()->setValue(horizontal);
    m_sheet->verticalScrollBar()->setValue(vertical);
    m_sheet->viewport()->update();
    if (previewTableLog().isDebugEnabled()) {
      qCDebug(previewTableLog) << "sheet inline previews applied" << "document"
                               << m_document->document() << "inlinePreviews"
                               << m_document->inlinePreviewCount();
    }
  }
  m_sheet->handleDocumentSizeChanged();
}

qreal TablePreviewWidget::preferredWidthFraction() const { return c_widthFraction; }

void TablePreviewWidget::clearSelection() {
  if (m_sheet) {
    m_sheet->clearSelection();
  }
}

void TablePreviewWidget::handleTypeAction(TypeAction p_action, const QVariant &p_data) {
  if (m_sheet) {
    m_sheet->handleTypeAction(p_action, p_data);
  }
}

QString TablePreviewWidget::focusedCellSelectedText() const {
  if (!m_sheet || !m_document || !m_document->isIntact()) {
    return QString();
  }
  const auto cursor = m_sheet->textCursor();
  if (cursor.hasComplexSelection()) {
    return QString();
  }
  const auto cell = m_document->table()->cellAt(cursor);
  if (!cell.isValid()) {
    return QString();
  }
  const auto selection = m_sheet->getSelection();
  if (!selection.isValid()) {
    return QString();
  }
  const int start = qBound(cell.firstPosition(), selection.start(), cell.lastPosition());
  const int end = qBound(cell.firstPosition(), selection.end(), cell.lastPosition());
  if (start >= end) {
    return QString();
  }
  return m_document->sourceText(start, end);
}

void TablePreviewWidget::setHighlightedSelectedText(const QString &p_text,
                                                    const QTextCharFormat &p_format) {
  if (m_sheet) {
    m_sheet->setHighlightedText(p_text, p_format);
  }
}

QString TablePreviewWidget::selectedTextForHighlight() const {
  return m_sheet ? m_sheet->selectedTextForHighlight() : QString();
}

void TablePreviewWidget::applyCellAction(const std::function<void(VTextEdit *)> &p_action) {
  if (adapter() && m_sheet && !m_sheet->isReadOnly()) {
    m_sheet->applyCellAction(p_action);
  }
}

bool TablePreviewWidget::setAdapter(const QSharedPointer<TablePreviewAdapter> &p_adapter) {
  if (!p_adapter || m_suppressed || m_table) {
    return false;
  }
  const auto &grid = p_adapter->grid();
  const auto rows = grid.m_cells.size();
  if (!rows || grid.m_cells.first().isEmpty() ||
      grid.m_cells.first().size() > TableGrid::c_maxColumns ||
      rows > TableGrid::c_maxCells / grid.m_cells.first().size()) {
    return false;
  }
  // Qt also finishes an empty edit block for a preedit-only input method
  // event. Observe it after handleContentsChanged has classified real edits.
  connect(m_document->document(), &QTextDocument::contentsChanged, this,
          &TablePreviewWidget::publishAdapterPending);

  m_adapter = p_adapter;
  m_authoritative = true;
  m_acceptedGrid = grid;
  m_committedSource = p_adapter->expectedSource();
  resetFromSource();
  return m_document->table() && m_document->isIntact();
}

void TablePreviewWidget::updateAdapter(const QSharedPointer<TablePreviewAdapter> &p_adapter) {
  // A newer reshape has already moved opaque field tags. They must keep their
  // original serializer until that edit (not the earlier echo) is acknowledged.
  if (!p_adapter || !m_adapter || m_suppressed ||
      m_document->structureGeneration() != m_acceptedStructure) {
    return;
  }
  // Rebase metadata, never overwrite keystrokes made after the host accepted a write.
  m_adapter = p_adapter;
  m_acceptedGrid = p_adapter->grid();
  m_committedSource = p_adapter->expectedSource();
  {
    QScopedValueRollback<bool> applying(m_applyingSource, true);
    m_document->updateAdapter(p_adapter);
    if (!m_sheet->inlinePreviewsDeferred() && m_document->refreshCellSyntaxFormats()) {
      updateGeometry();
    }
  }
  applyEditability();
}

bool TablePreviewWidget::setPreview(const QSharedPointer<const Preview> &p_preview) {
  if (m_adapter || !p_preview || p_preview->type() != PreviewElementType::Table) {
    qCDebug(previewTableLog) << "refused a snapshot which is not a table";
    return false;
  }

  auto table = p_preview.staticCast<const TablePreview>();
  if (table->rowCount() <= 0) {
    qCDebug(previewTableLog) << "refused an empty table";
    return false;
  }

  // A table too large to lay out interactively is left to the static source
  // rendering. A refused table never becomes an active item, so the factory
  // chain is re-walked on every parse generation: warning here would repeat
  // forever for a static, by-design condition.
  if (!TablePreviewDocument::isWithinLimits(*table)) {
    qCDebug(previewTableLog) << "refused an oversized table -" << table->cells().size()
                             << "row(s) x" << TablePreviewDocument::normalizedColumnCount(*table)
                             << "column(s) =" << TablePreviewDocument::normalizedCellCount(*table)
                             << "cells; limits are" << TablePreviewDocument::c_maxCells
                             << "cells and" << TablePreviewDocument::c_maxColumns << "columns";
    return false;
  }

  // Nothing authoritative changed: keep the live document, the caret and any
  // selection. Three things count as unchanged, and the third one is what
  // makes debounced editing safe:
  //
  //  - the same source as the snapshot currently bound,
  //  - what the document would serialize to right now,
  //  - the last Markdown this sheet successfully committed.
  //
  // Without the last one, committing A and then typing B before A's parse
  // echo arrives would rebuild the document from A and destroy both B and the
  // caret, because the incoming snapshot matches neither of the first two.
  if (m_table && m_authoritative) {
    const QString incoming = table->sourceMarkdown();
    bool unchanged = m_table->sourceMarkdown() == incoming;
    const char *reason = "identical source";

    if (!unchanged) {
      const QString current = m_document->toMarkdown(m_alignSource);
      unchanged = !current.isEmpty() && current == incoming;
      reason = "the sheet's own contents";
    }

    if (!unchanged && !m_committedSource.isEmpty() && m_committedSource == incoming) {
      unchanged = true;
      reason = "echo of this sheet's own commit";
    }

    if (unchanged) {
      qCDebug(previewTableLog) << "bound an unchanged snapshot - kept the document and the caret"
                               << "(" << reason << ")";
      m_table = table;

      // The document may already hold edits newer than the commit this
      // snapshot echoes. They are still owed a write-back, so re-arm rather
      // than let them be stranded by a debounce which has already fired.
      if (m_editGeneration != m_committedGeneration) {
        armCommit();
      }

      return true;
    }
  }

  qCDebug(previewTableLog) << "rebuilding the sheet from" << table->rowCount() << "row(s) x"
                           << table->columnCount() << "declared column(s), source characters"
                           << table->sourceMarkdown().size();

  m_table = table;
  // The next snapshot is what a rejected sheet waits for.
  m_authoritative = true;
  resetFromSource();
  return true;
}

void TablePreviewWidget::suspendAdapter() {
  if (!m_adapter || m_suppressed) {
    return;
  }
  m_adapterSuspended = true;
  m_commitTimer->stop();
  QPointer<TablePreviewWidget> guard(this);
  // Applying read-only cancels preedit. Preserve an active composition while
  // the source is being checked; a suspended adapter cannot write through.
  if (m_sheet->inlinePreviewsDeferred()) {
    return;
  }
  applyEditability();
  if (guard && m_sheet && m_sheet->m_activeMenu) {
    m_sheet->m_activeMenu->close();
  }
  if (guard && m_sheet && m_sheet->m_activeDialog) {
    m_sheet->m_activeDialog->reject();
  }
}

void TablePreviewWidget::resumeAdapter() {
  if (m_adapterSuspended && !m_suppressed) {
    m_adapterSuspended = false;
    applyEditability();
  }
}

void TablePreviewWidget::setReadOnly(bool p_readOnly) {
  if (m_readOnly == p_readOnly) {
    return;
  }

  m_readOnly = p_readOnly;
  applyEditability();
}

void TablePreviewWidget::setInputMode(InputMode p_mode) {
  if (m_inputModeApplied && m_inputMode == p_mode) {
    return;
  }

  m_inputMode = p_mode;
  m_inputModeApplied = true;

  // Deliberately nothing else: an input mode is orthogonal to the four ANDed
  // inputs applyEditability() folds together, and it neither changes what the
  // sheet would serialize to nor how tall it is. The mode's own isReadOnly()
  // is the sheet's, so a viewer refuses every mutation the mode drives without
  // the mode having to be uninstalled.
  //
  // Recorded rather than created: decision D5 builds the mode on first focus,
  // so a page of previewed tables does not allocate one KateVi manager and one
  // command bar per table.
  if (m_sheet) {
    m_sheet->setDesiredInputMode(p_mode);
  }
}

QSharedPointer<InputModeStatusWidget> TablePreviewWidget::inputModeStatusWidget() const {
  return m_sheet ? m_sheet->inputModeStatusWidget() : QSharedPointer<InputModeStatusWidget>();
}

void TablePreviewWidget::focusSheet() {
  if (m_sheet) {
    m_sheet->setFocus();
  }
}

void TablePreviewWidget::setSourceAlignEnabled(bool p_enabled) {
  if (m_alignSource == p_enabled) {
    return;
  }

  // Deliberately a pure setter: nothing about the live document, the caret,
  // the geometry or the editability changes, and the committed baseline is
  // left exactly as it is - it records what the document really holds, which
  // is what the echo check needs.
  //
  // What keeps a mere flip from reformatting the document is not done here but
  // in flushPendingCommit(), which reconciles the baseline at COMMIT time. That
  // is the only point which sees every ordering: a flip on a clean sheet, a
  // flip while an edit which cancels out is still pending, and a flip which
  // lands from a callback while a replacement is on the wire.
  m_alignSource = p_enabled;
  if (m_sheet) {
    m_sheet->setSourceAlignEnabled(p_enabled);
  }
}

void TablePreviewWidget::applyEditability() {
  if (!m_sheet) {
    return;
  }

  // Present the sheet as a viewer instead of silently swallowing edits which
  // the host would reject, or which could not be written back without changing
  // what the table renders to. Read-only still allows the caret, selection and
  // copy, which the retired NoEditTriggers did not.
  const bool roundTrippable = m_document->isRoundTrippable();
  const bool editable =
      !m_readOnly && roundTrippable && m_authoritative && !m_suppressed && !m_adapterSuspended;
  qCDebug(previewTableLog) << "sheet is" << (editable ? "editable" : "viewer only") << "- read-only"
                           << m_readOnly << "round-trippable" << roundTrippable << "authoritative"
                           << m_authoritative << "suppressed" << m_suppressed;

  const bool wasReadOnly = m_sheet->isReadOnly();

  if (!wasReadOnly && !editable) {
    // While the sheet can still take the event: a viewer refuses every input
    // method event outright, so a composition which is still open has to be
    // cancelled here rather than left rendered over it.
    m_sheet->cancelComposition();
  }

  m_sheet->setReadOnly(!editable);

  if (wasReadOnly && editable) {
    // Defence in depth on the way back to writable: nothing in a viewer can
    // exploit a caret or a selection which left its cell, so re-establish both
    // invariants before an edit can.
    m_sheet->clampCursorIntoTable();
    m_sheet->clampSelectionIntoOneCell();
  }
}

void TablePreviewWidget::rebindFromContext() {
  // The context is the authoritative binding: an accepted replacement rebases
  // it onto the text which is now in the document, while a cached snapshot
  // still describes the pre-commit source.
  auto context = previewContext();
  if (!context) {
    return;
  }

  const auto bound = context->preview();
  if (bound && bound->type() == PreviewElementType::Table) {
    m_table = bound.staticCast<const TablePreview>();
  }
}

void TablePreviewWidget::resetFromSource() {
  // Restoring from a stale cache would undo a commit the host has already
  // applied, and the sheet would then serialize the reverted matrix over the
  // user's accepted change.
  rebindFromContext();
  m_pendingInlinePreviews.clear();
  m_pendingInlinePreviewClears = 0;
  m_inlinePreviewRevalidationPending = false;

  {
    QScopedValueRollback<bool> guard(m_applyingSource, true);
    if (m_adapter) {
      m_document->setAdapter(m_adapter, &m_acceptedGrid);
      m_acceptedStructure = m_document->structureGeneration();
    } else {
      m_document->setTable(m_table);
    }
    if (m_sheet) {
      m_sheet->setCursorProjectionEnabled(m_document->hasPersistentConcealment());
      // Every ring entry describes a cell of the grid which has just been
      // thrown away, so none of them may survive the rebuild (decision D2).
      m_sheet->clearUndoRing();
      // Only the palette: build() has just written every per-cell format, and
      // repeating that pass is O(cells) of pure duplicate work.
      m_sheet->refreshPalette();
      m_sheet->updateSelectedTextHighlights();
    }
  }

  if (m_commitTimer) {
    m_commitTimer->stop();
  }

  // The document is the bound source again, so nothing is owed and no
  // self-commit is outstanding. The baseline is the source's *canonical* form
  // rather than the source itself: that is what a flush compares against, so
  // an edit which puts the cell back where it started - or a re-typed
  // identical value - stops there instead of rewriting the document with a
  // semantically identical table and pushing an undo step for it.
  m_pendingHighlightStart = -1;
  m_pendingHighlightEnd = -1;
  m_pendingHighlightAll = false;
  observeSourceChanges();
  m_sourceChangePending = false;
  m_changedCells = 0;
  m_editGeneration = 0;
  m_committedGeneration = 0;
  m_inFlightGeneration = 0;
  m_commitInFlight = false;
  m_inFlightSource.clear();
  if (!m_adapter) {
    m_committedSource = m_document->serializedSource(m_alignSource);
  }
  m_committedAligned = m_alignSource;

  applyEditability();
  updateGeometry();

  qCDebug(previewTableLog) << "sheet reset to" << m_document->rowCount() << "x"
                           << m_document->columnCount();
  if (m_adapter) {
    emit adapterReset();
    publishAdapterPending();
  }
}

void TablePreviewWidget::armCommit() {
  if (m_suppressed || !m_commitTimer) {
    return;
  }

  if (m_contextMenuOpen) {
    m_contextMenuDeferredArm = true;
    return;
  }

  m_commitTimer->start();
}

bool TablePreviewWidget::hasPendingEdits() const {
  if (m_suppressed || !m_adapter) {
    return false;
  }
  if (hasPendingCommit() || m_commitInFlight || m_sourceChangePending) {
    return true;
  }
  const auto block = m_sheet->textCursor().block();
  return block.isValid() && block.layout() && !block.layout()->preeditAreaText().isEmpty();
}

void TablePreviewWidget::publishAdapterPending() {
  if (!m_adapter || m_applyingSource || m_document->isApplyingInlinePreviews()) {
    return;
  }
  const bool pending = hasPendingEdits();
  if (pending != m_adapterPending) {
    m_adapterPending = pending;
    emit adapterPendingChanged();
  }
}

bool TablePreviewWidget::observeSourceChanges(int p_start, int p_end) {
  const bool structureChanged = m_observedStructure != m_document->structureGeneration();
  bool changed = structureChanged;
  if (structureChanged) {
    m_changedCells = 0;
    m_observedCells.clear();
    m_observedStructure = m_document->structureGeneration();
  }
  const int columns = m_document->columnCount();
  if (m_observedAlignments.size() != columns) {
    changed = true;
    m_observedAlignments.resize(columns);
  }
  for (int column = 0; column < columns; ++column) {
    const auto alignment = m_document->columnAlignment(column);
    if (m_observedAlignments[column] != alignment) {
      m_observedAlignments[column] = alignment;
      changed = true;
    }
    for (int row = 0; row < m_document->rowCount(); ++row) {
      if (!m_document->isOrigin(row, column)) {
        continue;
      }
      const auto cell = m_document->table()->cellAt(row, column);
      if (!structureChanged && p_start >= 0 && p_end >= 0 &&
          (cell.lastPosition() < p_start || cell.firstPosition() > p_end)) {
        continue;
      }
      const QString text = m_document->sourceText(cell.firstPosition(), cell.lastPosition());
      auto &previous = m_observedCells[row * columns + column];
      if (previous != text) {
        // Track returns to the accepted text (notably cell-local undo) without
        // serializing or reparsing a whole grid on every keystroke.
        if (m_adapter && !structureChanged && m_observedStructure == m_acceptedStructure) {
          const auto &accepted = m_acceptedGrid.m_cells.at(row).at(column);
          m_changedCells += int(text != accepted) - int(previous != accepted);
        }
        previous = text;
        changed = true;
      }
    }
  }
  return changed;
}

void TablePreviewWidget::handleContentsChanged() {
  if (m_applyingSource || m_suppressed || m_document->isApplyingInlinePreviews()) {
    return;
  }

  // Qt emits contentsChanged for an EMPTY edit block and for a rehighlight,
  // neither of which changed a character. That is not academic here: in Vi
  // insert mode ViInputMode::pre/postKeyPressDefaultHandle() open and close an
  // edit block around every key the mode did not claim, including the ones the
  // sheet answers by only moving the caret between cells. Counting those as
  // edits would advance the generation and arm a commit for a table nobody
  // touched, which then writes the source back to itself.
  //
  // Presentation changes may advance Qt revision, but never this source edge.
  if (!m_sourceChangePending) {
    return;
  }
  m_sourceChangePending = false;

  if (!m_document->isIntact()) {
    // Something took the table out of the document. Every guard which should
    // have made that impossible is upstream of here; this is the last one, and
    // rebuilding is the only safe answer - serializing a document which no
    // longer has a table would write an empty replacement, and the sheet would
    // be left holding a dangling QTextTable.
    qCWarning(previewTableLog) << "the sheet's table was removed from its document -"
                               << "rebuilding from the source";
    resetFromSource();
    return;
  }

  const int start = m_pendingHighlightAll ? -1 : m_pendingHighlightStart;
  const int end = m_pendingHighlightAll ? -1 : m_pendingHighlightEnd;
  m_pendingHighlightStart = -1;
  m_pendingHighlightEnd = -1;
  m_pendingHighlightAll = false;
  const bool sourceChanged = observeSourceChanges(start, end);
  {
    QScopedValueRollback<bool> applying(m_applyingSource, true);
    if (m_document->refreshCellSyntaxFormats(start, end)) {
      updateGeometry();
    }
  }
  revalidateInlinePreviews();
  if (m_sheet) {
    m_sheet->scheduleSelectedTextHighlightsUpdate();
  }

  if (!sourceChanged) {
    return;
  }
  ++m_editGeneration;
  if (m_adapter && !m_commitInFlight && m_observedStructure == m_acceptedStructure &&
      !m_changedCells && m_observedAlignments == m_acceptedGrid.m_alignments) {
    m_committedGeneration = m_editGeneration;
    m_commitTimer->stop();
    return;
  }
  // Restarts, so a burst of keystrokes writes back once.
  armCommit();
}

void TablePreviewWidget::handleCellLeft() {
  if (m_contextMenuOpen) {
    m_contextMenuDeferredFlush = true;
    return;
  }

  // Leaving a cell commits it immediately: the debounce exists to coalesce
  // keystrokes inside one cell, not to hold an edit the user has visibly
  // finished.
  flushPendingCommit();
}

void TablePreviewWidget::handleFocusLost() {
  if (m_contextMenuOpen) {
    m_contextMenuDeferredFocusFlush = true;
    return;
  }

  flushPendingCommit();
}

void TablePreviewWidget::handleCommitTimeout() {
  if (m_contextMenuOpen) {
    m_contextMenuDeferredArm = true;
    return;
  }

  flushPendingCommit();
}

TablePreviewWidget::FlushOutcome TablePreviewWidget::flushPendingCommit() {
  if (m_adapter && !m_suppressed &&
      (m_adapterSuspended || m_applyingSource || m_sourceChangePending ||
       m_sheet->m_inputMethodEventDepth > 0)) {
    return FlushOutcome::Deferred;
  }
  if (m_suppressed || m_adapterSuspended || m_applyingSource || (!m_table && !m_adapter)) {
    if (m_commitTimer) {
      m_commitTimer->stop();
    }

    return FlushOutcome::Settled;
  }

  if (m_commitInFlight) {
    // Re-entered while a request is on the wire. Issuing a second one would
    // target an anchor the outer edit has already collapsed, and would deliver
    // two completions for one logical commit. The timer is deliberately left
    // alone: the in-flight completion re-arms it when a newer generation is
    // still owed.
    qCDebug(previewTableLog) << "a commit is already in flight - not issuing a second one";
    return FlushOutcome::Deferred;
  }

  if (m_sheet) {
    // Before the generation check, never after it. A preedit is not in the
    // document yet, so it has not advanced the generation either: testing
    // first would report a composing sheet as clean, and the host's
    // pre-removal flush would then revoke authority and lose the composition.
    // Committing it is itself a document change, so the generation below is
    // read afterwards.
    QPointer<TablePreviewWidget> guard(this);
    m_sheet->commitPreedit();
    if (!guard || (m_adapter && m_suppressed)) {
      return FlushOutcome::Rejected;
    }
    m_sheet->flushPendingConcealCleanups();
    if (!guard || (m_adapter && m_suppressed)) {
      return FlushOutcome::Rejected;
    }
    if (m_adapter && (m_adapterSuspended || m_sheet->inlinePreviewsDeferred())) {
      return FlushOutcome::Deferred;
    }
  }

  // After the commit, which re-arms the debounce through contentsChanged.
  if (m_commitTimer) {
    m_commitTimer->stop();
  }

  if (m_editGeneration == m_committedGeneration) {
    // Nothing new since the last accepted commit.
    return FlushOutcome::Settled;
  }

  // The aligned option was flipped since the baseline was recorded. An edit
  // which cancelled out is not a reason to reformat the document, so the
  // question "did anything really change" has to be asked in the SHAPE the
  // baseline was recorded in - a comparison against the new shape would report
  // a divergence for every table.
  //
  // Deliberately here rather than in setSourceAlignEnabled(): this is the one
  // point which sees every ordering. A flip on a clean sheet, a flip while an
  // edit which cancels out is still pending, and a flip which lands from a
  // callback while a replacement is on the wire all arrive at the same test.
  if (!m_adapter && m_committedAligned != m_alignSource && !m_committedSource.isEmpty()) {
    const QString asRecorded = m_document->serializedSource(m_committedAligned);
    if (!asRecorded.isEmpty() && asRecorded == m_committedSource) {
      // Semantically settled. Adopt the new shape as the baseline WITHOUT
      // writing it: the document keeps the source it has, and the next real
      // content change is what carries the new shape into it.
      const QString reshaped = m_document->serializedSource(m_alignSource);
      if (!reshaped.isEmpty()) {
        qCDebug(previewTableLog) << "the aligned option changed but the contents did not -"
                                 << "re-derived the baseline instead of reformatting";
        m_committedSource = reshaped;
        m_committedAligned = m_alignSource;
        m_committedGeneration = m_editGeneration;
        return FlushOutcome::Settled;
      }
    }
  }

  // The same flag the baseline was recorded with, or every commit would look
  // like a divergence from it.
  TableGrid grid;
  if (m_adapter) {
    grid = m_document->grid();
  }
  const QString source =
      m_adapter ? m_adapter->serialize(grid) : m_document->serializedSource(m_alignSource);
  if (source.isEmpty()) {
    if (m_adapter) {
      // Only Escape or explicit document discard may throw away an edit
      // that the native serializer could not represent losslessly.
      return FlushOutcome::Rejected;
    }
    // Unsafe to rewrite: restore the source view.
    qCWarning(previewTableLog) << "the sheet was edited but cannot be serialized safely -"
                               << "restoring the source";
    resetFromSource();
    return FlushOutcome::Rejected;
  }

  auto context = previewContext();
  if (!context && !m_replaceSource) {
    qCDebug(previewTableLog) << "the sheet was edited but has no context to write through";
    return m_adapter ? FlushOutcome::Rejected : FlushOutcome::Settled;
  }

  const quint64 generation = m_editGeneration;
  if (source == m_committedSource) {
    // The document already holds what was last written - the edits cancelled
    // out, or a cell was re-typed with the value it had. Nothing to send, and
    // the generation is settled.
    m_committedGeneration = generation;
    publishAdapterPending();
    return FlushOutcome::Settled;
  }

  m_inFlightSource = source;
  m_inFlightGeneration = generation;
  // The shape this request was serialized in. Captured rather than re-read on
  // completion: a callback the replacement itself runs can flip the option
  // while this is on the wire, and the accepted baseline must describe the
  // text which actually landed.
  m_inFlightAligned = m_alignSource;
  m_commitInFlight = true;
  // Overwritten synchronously by the completion below. Only a request which
  // never reaches one - the host has no live identity for this sheet at all -
  // leaves this value standing, and that is a rejection.
  m_lastFlushOutcome = FlushOutcome::Rejected;

  qCDebug(previewTableLog) << "committing generation" << generation;
  QPointer<TablePreviewWidget> guard(this);
  if (m_adapter) {
    const auto structure = m_document->structureGeneration();
    const auto replace = m_replaceSource;
    const auto status = replace(source);
    if (!guard || m_suppressed) {
      return FlushOutcome::Rejected;
    }
    if (status == PreviewReplacementResult::Accepted) {
      m_acceptedGrid = std::move(grid);
      m_acceptedStructure = structure;
      m_changedCells = 0;
      if (m_editGeneration != generation && structure == m_observedStructure) {
        // A synchronous source observer edited the sheet again. The new
        // baseline is the in-flight grid, not the older accepted one.
        const int columns = m_document->columnCount();
        for (auto it = m_observedCells.cbegin(); it != m_observedCells.cend(); ++it) {
          m_changedCells +=
              it.value() != m_acceptedGrid.m_cells.at(it.key() / columns).at(it.key() % columns);
        }
      }
    }
    PreviewReplacementResult result;
    result.setStatus(status);
    handleReplacementFinished(result);
    if (guard) {
      publishAdapterPending();
    }
    if (guard && status == PreviewReplacementResult::Accepted) {
      emit adapterCommitAccepted();
    }
  } else {
    context->requestSourceReplacement(source);
  }
  if (!guard) {
    return FlushOutcome::Rejected;
  }

  // The host answers synchronously, so by now handleReplacementFinished() has
  // already run and recorded the outcome.
  if (m_committedGeneration >= generation) {
    if (m_adapter && hasPendingEdits()) {
      return FlushOutcome::Deferred;
    }
    return FlushOutcome::Settled;
  }

  return m_lastFlushOutcome;
}

void TablePreviewWidget::handleReplacementFinished(const vte::PreviewReplacementResult &p_result) {
  const bool wasInFlight = m_commitInFlight;
  m_commitInFlight = false;

  if (p_result.isAccepted()) {
    m_lastFlushOutcome = FlushOutcome::Settled;
    qCDebug(previewTableLog) << "the commit was accepted";
    m_authoritative = true;

    // The host has just rebased the context onto the text which is now in the
    // document. Leaving the cached snapshot describing the pre-commit source
    // would make setPreview()'s first test - "the incoming source equals the
    // bound one" - match an authoritative *revert* back to that very source,
    // which is precisely what the undo relay produces: the sheet would keep
    // rendering the committed table over a source which no longer holds it.
    rebindFromContext();

    if (m_sheet) {
      // The source generation the ring's entries were taken against is gone:
      // the editor's own undo stack is what reverts an accepted commit now, so
      // a surviving cell snapshot could only revert half of one (decision D2).
      m_sheet->clearUndoRing();
    }

    if (wasInFlight) {
      m_committedSource = m_inFlightSource;
      m_committedAligned = m_inFlightAligned;
      // Deliberately the in-flight generation, never the current one: the user
      // may have typed again while this was on the wire, and that edit is
      // still owed a write-back of its own.
      m_committedGeneration = m_inFlightGeneration;
    }

    applyEditability();

    if (m_editGeneration != m_committedGeneration) {
      armCommit();
    }

    return;
  }

  if (m_adapter && p_result.status() != PreviewReplacementResult::Deferred) {
    // The host denied the write. Keep both the original binding and the
    // live grid, so the user can correct, copy or explicitly cancel it.
    m_lastFlushOutcome = FlushOutcome::Rejected;
    return;
  }

  switch (p_result.status()) {
  case PreviewReplacementResult::Deferred:
    // Nothing was touched, so nothing may be given up: this sheet is still
    // authoritative, still holds the edit and still owes the write-back. Only
    // the debounce is re-armed, which is what retries it.
    m_lastFlushOutcome = FlushOutcome::Deferred;
    qCDebug(previewTableLog) << "the commit was postponed - retrying after the debounce";
    armCommit();
    return;

  case PreviewReplacementResult::StaleSnapshot:
  case PreviewReplacementResult::SourceMismatch:
  case PreviewReplacementResult::InvalidRange:
  case PreviewReplacementResult::UnknownIdentity:
    // External source always wins and this snapshot no longer describes the
    // document. Stop presenting it as the truth and wait for the authoritative
    // snapshot instead of restoring stale values.
    // The host already warned about the rejection itself.
    m_lastFlushOutcome = FlushOutcome::Rejected;
    qCDebug(previewTableLog) << "this sheet is no longer authoritative - read-only until the"
                             << "next snapshot";
    m_authoritative = false;
    applyEditability();
    break;

  default:
    // The document was not touched, so the bound snapshot is still the source
    // of truth: discard the edit.
    m_lastFlushOutcome = FlushOutcome::Rejected;
    qCDebug(previewTableLog) << "the document was not touched - discarding the edit";
    resetFromSource();
    break;
  }
}

void TablePreviewWidget::handleEscapeRequested(vte::FocusEscapeDirection p_direction) {
  flushPendingCommit();
  emit focusEscapeRequested(p_direction);
}

void TablePreviewWidget::handleUndoRequested() {
  // Forwarding straight through would undo an unrelated earlier operation
  // whenever the debounce has not fired yet, and the pending table edit would
  // then still be committed on top of whatever the undo restored.
  if (m_editGeneration != m_committedGeneration) {
    if (flushPendingCommit() != FlushOutcome::Settled) {
      qCDebug(previewTableLog) << "the pending edit could not be committed - not undoing";
      return;
    }
  }

  emit undoRequested();
}

void TablePreviewWidget::handleRedoRequested() {
  if (m_editGeneration != m_committedGeneration) {
    // Committing a new edit necessarily clears the editor's redo stack, so
    // there is nothing left to redo afterwards. Drop the redo rather than
    // apply it to a stack the flush has just invalidated.
    qCDebug(previewTableLog) << "flushing a pending edit - the redo is dropped";
    flushPendingCommit();
    return;
  }

  emit redoRequested();
}

void TablePreviewWidget::handleDeleteTableRequested() {
  if (m_readOnly || m_suppressed || !m_authoritative ||
      (m_adapter && (hasPendingCommit() || !m_document->canDeleteTable()))) {
    return;
  }

  emit deleteTableRequested();
}

void TablePreviewWidget::handleContextMenuOpening() {
  m_contextMenuOpen = true;
  m_sheet->m_pendingAtMenuOpen = m_adapter && hasPendingEdits();
  m_contextMenuDeferredFlush = false;
  m_contextMenuDeferredFocusFlush = false;
  m_contextMenuDeferredArm = false;
  if (m_commitTimer && m_commitTimer->isActive()) {
    m_commitTimer->stop();
    m_contextMenuDeferredArm = true;
  }
}

void TablePreviewWidget::handleContextMenuClosed() {
  m_contextMenuOpen = false;
  const bool flush = m_contextMenuDeferredFlush ||
                     (m_contextMenuDeferredFocusFlush && (!m_sheet || !m_sheet->hasFocus()));
  const bool arm = m_contextMenuDeferredArm ||
                   (m_contextMenuDeferredFocusFlush && m_editGeneration != m_committedGeneration);
  m_contextMenuDeferredFlush = false;
  m_contextMenuDeferredFocusFlush = false;
  m_contextMenuDeferredArm = false;

  if (m_suppressed || m_adapterSuspended) {
    return;
  }

  if (m_adapter && !m_sheet->m_pendingAtMenuOpen) {
    // Aligning a fully covered column can change only metadata, with no format write.
    if (observeSourceChanges()) {
      ++m_editGeneration;
      QPointer<TablePreviewWidget> guard(this);
      publishAdapterPending();
      if (!guard) {
        return;
      }
    }
    if (hasPendingCommit()) {
      flushPendingCommit();
      return;
    }
  }
  if (flush) {
    flushPendingCommit();
  } else if (arm) {
    armCommit();
  }
}

TablePreviewWidget::FlushOutcome TablePreviewWidget::flushNow() {
  if (m_suppressed) {
    return FlushOutcome::Settled;
  }

  qCDebug(previewTableLog) << "flushing while this sheet is still authoritative";
  return flushPendingCommit();
}

void TablePreviewWidget::revokeAuthority() {
  if (m_suppressed) {
    return;
  }

  m_suppressed = true;
  if (m_commitTimer) {
    m_commitTimer->stop();
  }

  qCDebug(previewTableLog) << "this sheet's authority has been revoked";
  if (m_sheet) {
    if (m_sheet->m_activeMenu) {
      m_sheet->m_activeMenu->close();
    }
    if (m_sheet->m_activeDialog) {
      m_sheet->m_activeDialog->reject();
    }
    m_sheet->flushPendingConcealCleanups();
  }
  applyEditability();
  publishAdapterPending();
}

QSize TablePreviewWidget::sizeHint() const {
  // Width 0: see TablePreviewSheet::sizeHint().
  return m_sheet ? m_sheet->sizeHint() : QSize(0, 0);
}

bool TablePreviewWidget::hasHeightForWidth() const { return true; }

int TablePreviewWidget::heightForWidth(int p_width) const {
  // The layout has no margins, so the sheet's outer width is this widget's.
  return m_sheet ? m_sheet->heightForWidth(p_width) : 0;
}

bool TablePreviewWidget::event(QEvent *p_event) {
  if (p_event->type() == QEvent::LayoutRequest) {
    // Whatever queued this has been delivered; the next settlement may queue
    // another one.
    m_layoutRequestPending = false;
  }

  return PreviewWidget::event(p_event);
}

void TablePreviewWidget::handlePreferredGeometryChanged() {
  if (m_layoutRequestPending) {
    return;
  }

  // updateGeometry() posts a layout request to the *parent*, which the host
  // does not watch. Posting one here is what makes the host drop its cached
  // measurement and re-publish the reservation.
  m_layoutRequestPending = true;
  updateGeometry();
  QCoreApplication::postEvent(this, new QEvent(QEvent::LayoutRequest));
}

void TablePreviewWidget::changeEvent(QEvent *p_event) {
  switch (p_event->type()) {
  case QEvent::FontChange:
  case QEvent::PaletteChange:
  case QEvent::StyleChange:
    if (m_sheet) {
      // Qt's style sheet machinery does not hand an application's editor font
      // down to a widget nested inside a styled ancestor, so the sheet would
      // keep measuring itself with the application default while being painted
      // with the inherited font. Forward it explicitly.
      if (p_event->type() == QEvent::FontChange && m_sheet->font() != font()) {
        m_sheet->setFont(font());
      }

      {
        // Formats only, never the cell text: rebuilding would destroy the
        // caret, which for a theme switch during typing is a silent loss of
        // the user's place. The guard keeps the format writes from being
        // mistaken for user edits.
        QScopedValueRollback<bool> guard(m_applyingSource, true);
        m_sheet->refreshFormats();
      }
      revalidateInlinePreviews();

      updateGeometry();
    }
    break;

  default:
    break;
  }

  PreviewWidget::changeEvent(p_event);
}

// ---------------------------------------------------------------------------
// TablePreviewWidgetFactory
// ---------------------------------------------------------------------------

TablePreviewWidgetFactory::TablePreviewWidgetFactory(QObject *p_parent)
    : PreviewWidgetFactory(p_parent) {}

QVector<PreviewElementType> TablePreviewWidgetFactory::supportedTypes() const {
  return QVector<PreviewElementType>() << PreviewElementType::Table;
}

QSizeF TablePreviewWidgetFactory::estimatedSize(const QSharedPointer<const Preview> &p_preview,
                                                qreal p_widthBasis, const QFont &p_font) const {
  // "Measure me properly" for anything whose shape cannot be read here.
  if (!p_preview || p_preview->type() != PreviewElementType::Table || p_widthBasis <= 0) {
    return QSizeF();
  }

  auto table = p_preview.dynamicCast<const TablePreview>();
  if (!table) {
    return QSizeF();
  }

  // The same gate TablePreviewWidget::setPreview() applies. Without it a table
  // past the row/column/cell ceilings would be reserved a band from an
  // estimate, and then be permanently unrealizable: setPreview() rejects it,
  // the factory chain declines, and the element would be left claiming a band
  // no widget will ever fill while the painted source fallback stays
  // suppressed. Declining here keeps such a table on the eager path, where
  // "nobody claims it" is decided once, at bind time, exactly as before.
  if (!TablePreviewDocument::isWithinLimits(*table)) {
    return QSizeF();
  }

  const int rows = table->gridRowCount();
  const int cols = table->gridColumnCount();
  if (rows <= 0 || cols <= 0) {
    return QSizeF();
  }

  // The chrome a live sheet reports comes from its style and its frame, and
  // there is no widget here to ask. TablePreviewSheet::horizontalChrome()
  // falls back to frameWidth() * 2 for exactly the same reason, and the frame
  // of a QTextEdit is 1 px per side in every style this ships with. The band
  // is corrected against the real measurement the moment the widget is built.
  const int frame = 2;

  const QFontMetricsF metrics(p_font);
  const qreal lineHeight = metrics.height();

  // Mirrors the QTextTableFormat TablePreviewDocument::build() applies:
  // cellPadding on all four sides, plus the border lines between rows. With
  // collapsing on, neighbouring rows share one line; with it off - Qt < 5.14 -
  // each row draws its own top and bottom, so a row costs two.
  const qreal borderPerRow = c_bordersCollapsed ? c_cellBorder : 2 * c_cellBorder;
  const qreal rowChrome = 2 * c_cellPadding + borderPerRow;

  // Every column is a VariableLength constraint, so Qt shares the width out by
  // content. Without laying the table out that share is unknowable, and an
  // equal split is both the cheapest and the least biased approximation.
  const qreal borderPerColumn = c_bordersCollapsed ? c_cellBorder : 2 * c_cellBorder;
  const qreal columnWidth = (p_widthBasis - frame - cols * borderPerColumn) / cols;
  if (columnWidth <= 0) {
    return QSizeF();
  }

  // Average character advance, so the wrap estimate below costs one text
  // measurement for the whole table rather than one per cell.
  const qreal charWidth = metrics.averageCharWidth();
  const int charsPerLine = charWidth > 0 ? qMax(1, static_cast<int>(columnWidth / charWidth)) : 1;

  const auto &cells = table->cells();
  // Frame plus the document margin the sheet keeps above and below the table,
  // plus the one border line the last row does not share with a successor.
  qreal height = frame + 2 * c_documentMargin + (c_bordersCollapsed ? c_cellBorder : 0);
  for (int r = 0; r < rows; ++r) {
    // The tallest cell of the row decides the row's height, and a cell is as
    // tall as the number of wrapped lines its text needs.
    if (r >= cells.size()) {
      height += lineHeight + rowChrome;
      continue;
    }

    // A reference, deliberately: binding this to the result of a conditional
    // expression would copy the row into a temporary on every iteration, and
    // this loop runs for every unrealized table on every publication.
    const auto &row = cells.at(r);
    int lines = 1;
    for (int c = 0; c < row.size(); ++c) {
      const int length = row.at(c).size();
      if (length <= charsPerLine) {
        continue;
      }

      // A cell long enough to wrap many times is where an equal-column-share
      // approximation stops being an approximation: Qt would have widened
      // that column at its neighbours' expense instead. Decline rather than
      // publish a height the realization would visibly correct.
      const int cellLines = (length + charsPerLine - 1) / charsPerLine;
      if (cellLines > 4) {
        return QSizeF();
      }

      lines = qMax(lines, cellLines);
    }

    // A cell spanning several grid rows contributes its height once, to the
    // row it starts in; the covered rows keep the one-line minimum. That is
    // already what taking the per-row maximum of ORIGIN text does, because a
    // covered slot holds an empty string.
    height += lines * lineHeight + rowChrome;
  }

  // Width: TablePreviewWidget::preferredWidthFraction() is 1.0, so the host
  // resolves the band to the whole available content width regardless of what
  // is returned here. Reported as the basis for consistency with what
  // preferredSize() would compute.
  return QSizeF(p_widthBasis, height);
}

PreviewWidget *
TablePreviewWidgetFactory::createWidget(PreviewWidgetContext *p_context,
                                        const QSharedPointer<const Preview> &p_preview,
                                        QWidget *p_parent) {
  if (!p_preview || p_preview->type() != PreviewElementType::Table) {
    return nullptr;
  }

  auto widget = new TablePreviewWidget(p_context, p_parent);
  widget->setReadOnly(m_readOnly);
  widget->setSourceAlignEnabled(m_alignSource);
  widget->setSyntaxStyles(m_syntaxStyles, m_parseOptions);
  widget->setHeaderFormat(m_headerFormat);
  widget->setConcealRules(m_concealRules, m_concealedFormat);
  // Install the desired input mode before the first keystroke so an editor
  // already in Vi mode does not spend its first keystrokes without one.
  widget->setInputMode(m_inputMode);

  // Relay the sheet's requests upwards with the widget attached: only the host
  // can resolve which identity - and therefore which live anchor - they belong
  // to.
  connect(widget, &TablePreviewWidget::focusEscapeRequested, this,
          [this, widget](FocusEscapeDirection p_direction) {
            emit focusEscapeRequested(widget, p_direction);
          });
  connect(widget, &TablePreviewWidget::undoRequested, this,
          [this, widget]() { emit undoRequested(widget); });
  connect(widget, &TablePreviewWidget::redoRequested, this,
          [this, widget]() { emit redoRequested(widget); });
  connect(widget, &TablePreviewWidget::deleteTableRequested, this,
          [this, widget]() { emit deleteTableRequested(widget); });
  connect(widget, &TablePreviewWidget::inputModeStatusWidgetChanged, this,
          [this, widget]() { emit inputModeStatusWidgetChanged(widget); });

  // Every host rebuild destroys the previous sheets. setReadOnly() does
  // compact the list, but it early-returns when the value is unchanged, which
  // is the steady state - so without this the vector would grow for the whole
  // lifetime of the editor.
  pruneWidgets();
  m_widgets.append(QPointer<TablePreviewWidget>(widget));
  return widget;
}

void TablePreviewWidgetFactory::pruneWidgets() {
  for (int i = m_widgets.size() - 1; i >= 0; --i) {
    if (m_widgets[i].isNull()) {
      m_widgets.removeAt(i);
    }
  }
}

void TablePreviewWidgetFactory::setReadOnly(bool p_readOnly) {
  if (m_readOnly == p_readOnly) {
    return;
  }

  m_readOnly = p_readOnly;

  pruneWidgets();
  for (auto &widget : m_widgets) {
    widget->setReadOnly(p_readOnly);
  }
}

void TablePreviewWidgetFactory::setInputMode(InputMode p_mode) {
  if (m_inputModeApplied && m_inputMode == p_mode) {
    return;
  }

  m_inputMode = p_mode;
  m_inputModeApplied = true;

  pruneWidgets();
  for (auto &widget : m_widgets) {
    widget->setInputMode(p_mode);
  }
}

bool TablePreviewWidgetFactory::setSyntaxStyles(const QVector<QTextCharFormat> &p_styles,
                                                int p_parseOptions) {
  if (m_syntaxStyles == p_styles && m_parseOptions == p_parseOptions) {
    return false;
  }

  m_syntaxStyles = p_styles;
  m_parseOptions = p_parseOptions;
  pruneWidgets();
  for (auto &widget : m_widgets) {
    widget->setSyntaxStyles(p_styles, p_parseOptions);
  }
  return true;
}

bool TablePreviewWidgetFactory::setHeaderFormat(const QTextCharFormat &p_format) {
  if (m_headerFormat == p_format) {
    return false;
  }

  m_headerFormat = p_format;
  pruneWidgets();
  for (auto &widget : m_widgets) {
    widget->setHeaderFormat(p_format);
  }
  return true;
}

bool TablePreviewWidgetFactory::setConcealRules(const MarkdownConcealRules &p_rules,
                                                const QTextCharFormat &p_compactFormat) {
  if (m_concealRules == p_rules && m_concealedFormat == p_compactFormat) {
    return false;
  }
  m_concealRules = p_rules;
  m_concealedFormat = p_compactFormat;
  pruneWidgets();
  for (auto &widget : m_widgets) {
    widget->setConcealRules(p_rules, p_compactFormat);
  }
  return true;
}

void TablePreviewWidgetFactory::setSourceAlignEnabled(bool p_enabled) {
  if (m_alignSource == p_enabled) {
    return;
  }

  m_alignSource = p_enabled;

  pruneWidgets();
  for (auto &widget : m_widgets) {
    widget->setSourceAlignEnabled(p_enabled);
  }
}

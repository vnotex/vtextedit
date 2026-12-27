#include "asciidocpreview.h"

#include <QApplication>
#include <QInputMethod>
#include <QKeyEvent>
#include <QLabel>
#include <QMimeData>
#include <QPixmap>
#include <QScopeGuard>
#include <QScopedValueRollback>
#include <QScrollBar>
#include <QTextBlock>
#include <QTextLayout>
#include <QTextTable>
#include <QTimer>

#include <algorithm>
#include <utility>

#include "asciidocediting.h"
#include <inputmode/abstractinputmode.h>
#include <tablepreview/tablepreviewwidget.h>
#include <texteditor/extraselectionmgr.h>
#include <texteditor/inputmodestatuswidget.h>
#include <vtextedit/vasciidoceditor.h>
#include <vtextedit/vtextedit.h>

#include "asciidoctablepreviewadapter.h"
#include "markdowneditor/textdocumentlayout.h"
#include "texteditor/textfolding.h"

namespace vte {
namespace {
using Kind = adoc::BlockKind;
using Config = AsciiDocEditorConfig;

bool isResourceMimeData(const QMimeData *p_source) {
  if (!p_source) {
    return false;
  }
  if (p_source->hasImage() || p_source->hasUrls()) {
    return true;
  }
  const auto formats = p_source->formats();
  for (const auto &format : formats) {
    if (format.startsWith(QLatin1String("image/"), Qt::CaseInsensitive)) {
      return true;
    }
  }
  return false;
}

bool enabled(Kind p_kind, Config::PreviewSources p_sources) {
  switch (p_kind) {
  case Kind::Image:
    return p_sources.testFlag(Config::Image);
  case Kind::Source:
    return p_sources.testFlag(Config::Source);
  case Kind::Stem:
    return p_sources.testFlag(Config::Stem);
  case Kind::Table:
    return p_sources.testFlag(Config::Table);
  case Kind::Admonition:
    return p_sources.testFlag(Config::Admonition);
  default:
    return false;
  }
}

class ImagePreview final : public QLabel {
public:
  ImagePreview(QImage p_image, bool p_inline, QWidget *p_parent)
      : QLabel(p_parent), m_inline(p_inline) {
    setPixmap(QPixmap::fromImage(std::move(p_image)));
    setScaledContents(true);
    setAttribute(Qt::WA_TransparentForMouseEvents);
  }

  QSize sizeHint() const override {
    const auto natural = QLabel::sizeHint();
    const int limit = fontMetrics().height() * 6;
    return m_inline && natural.height() > limit
               ? natural.scaled(natural.width(), limit, Qt::KeepAspectRatio)
               : natural;
  }

  int heightForWidth(int p_width) const override {
    const auto size = sizeHint();
    return qMax(1, qRound(qreal(size.height()) * p_width / qMax(1, size.width())));
  }

private:
  bool m_inline;
};

QWidget *imagePreview(const Config &p_config, Kind p_kind, const QString &p_target,
                      QStringView p_body, bool p_inline, bool p_ascii, QWidget *p_parent) {
  QPointer<QWidget> parent(p_parent);
  QImage image;
  if (p_kind == Kind::Image && p_config.m_imageReader && !p_target.isEmpty()) {
    image = p_config.m_imageReader(p_target);
  } else if (p_kind == Kind::Stem && p_config.m_typedStemRenderer) {
    image = p_config.m_typedStemRenderer(p_body.toString(), !p_inline, p_ascii);
  } else if (p_kind == Kind::Stem && p_config.m_stemRenderer) {
    image = p_config.m_stemRenderer(p_body.toString(), !p_inline);
  }
  if (image.isNull() || !parent) {
    return nullptr;
  }
  auto *label = new ImagePreview(std::move(image), p_inline, parent);
  label->setObjectName(p_kind == Kind::Image ? QStringLiteral("asciidocImagePreview")
                                             : QStringLiteral("asciidocStemPreview"));
  label->setAccessibleName(p_kind == Kind::Image ? p_target : p_body.toString());
  return label;
}

bool hasPreedit(const VTextEdit *p_edit) {
  const auto block = p_edit->textCursor().block();
  return block.isValid() && block.layout() && !block.layout()->preeditAreaText().isEmpty();
}

bool hasFocusWithin(QWidget *p_widget) {
  auto *focused = QApplication::focusWidget();
  return focused && (focused == p_widget || p_widget->isAncestorOf(focused));
}
} // namespace

AsciiDocPreview::AsciiDocPreview(VAsciiDocEditor *p_editor, TextDocumentLayout *p_layout,
                                 ExtraSelectionMgr *p_extraSelectionMgr)
    : QObject(p_editor), m_editor(p_editor), m_layout(p_layout),
      m_extraSelectionMgr(p_extraSelectionMgr) {
  auto *edit = p_editor->getTextEdit();
  edit->installEventFilter(this);
  edit->viewport()->installEventFilter(this);
  connect(edit->document(), &QTextDocument::contentsChanged, this, [this, edit]() {
    // A preedit changes the text layout, not the source revision.
    const bool composing = hasPreedit(edit);
    if (m_sourcePreedit != composing) {
      m_sourcePreedit = composing;
      publishPendingEdits();
    }
  });
  connect(edit->verticalScrollBar(), &QScrollBar::valueChanged, this,
          &AsciiDocPreview::placeWidgets);
  connect(edit->horizontalScrollBar(), &QScrollBar::valueChanged, this,
          &AsciiDocPreview::placeWidgets);
  connect(p_editor->getTextFolding(), &TextFolding::foldingRangesChanged, this,
          &AsciiDocPreview::scheduleReposition);
  connect(p_layout, &TextDocumentLayout::widgetPreviewGeometryChanged, this,
          &AsciiDocPreview::scheduleReposition);
  connect(p_layout, &TextDocumentLayout::becameIdle, this, &AsciiDocPreview::scheduleReposition);
  connect(p_editor, &VTextEditor::modeChanged, this, &AsciiDocPreview::applyTableSettings);
  connect(qApp, &QApplication::focusChanged, this,
          [this](QWidget *, QWidget *p_now) { focusChanged(p_now); });
  if (m_extraSelectionMgr) {
    connect(m_extraSelectionMgr.data(), &ExtraSelectionMgr::selectedTextHighlightChanged, this,
            &AsciiDocPreview::applySelectedTextHighlight);
    connect(m_extraSelectionMgr.data(), &ExtraSelectionMgr::selectedTextFormatChanged, this,
            &AsciiDocPreview::applySelectedTextHighlight);
  }
}

AsciiDocPreview::~AsciiDocPreview() {
  // The viewport (and its sheets) outlives the editor private. In particular,
  // unmount the Vi command bar before the mode owning it is destroyed.
  disconnect(qApp, nullptr, this, nullptr);
  m_focusedTable.clear();
  publishStatus();
  clearExternalSelectedTextHighlight();
  for (const auto &item : std::as_const(m_items)) {
    if (auto *table = item.table()) {
      disconnect(table, nullptr, this, nullptr);
      table->revokeAuthority();
    }
  }
}

TablePreviewWidget *AsciiDocPreview::Item::table() const {
  return m_replaceStart < 0 ? nullptr : static_cast<TablePreviewWidget *>(m_widget.data());
}

const AsciiDocPreview::Item *AsciiDocPreview::tableItem(TablePreviewWidget *p_table) const {
  if (p_table) {
    for (const auto &item : m_items) {
      if (item.table() == p_table) {
        return &item;
      }
    }
  }
  return nullptr;
}

QTextBlock AsciiDocPreview::anchorBlock(const Item &p_item) const {
  auto *document = m_editor->document();
  const auto first = document->findBlock(p_item.m_start);
  if (p_item.m_end <= p_item.m_start || !first.isValid() || !first.isVisible()) {
    return {};
  }
  if (p_item.m_inline) {
    return first;
  }
  const auto last = document->findBlock(p_item.m_end - 1);
  if (!last.isValid()) {
    return {};
  }
  if (!last.isVisible()) {
    // Promote only the preview of this exact fold, never a nested hidden element.
    auto *folding = m_editor->getTextFolding();
    const auto id = folding->outermostFoldedRangeOnBlock(last.blockNumber());
    int start = -1, end = -1;
    if (!folding->foldingRangeBlocks(id, &start, &end) || start != first.blockNumber() ||
        end != last.blockNumber()) {
      return {};
    }
    return first;
  }
  return last;
}

VAsciiDocEditor::PreviewHit AsciiDocPreview::previewAt(int p_position,
                                                       const QPoint &p_viewportPos) const {
  if (m_stale || m_resetPending || m_waitingForParse || m_writing) {
    return {};
  }
  auto *document = m_editor->document();
  auto *edit = m_editor->getTextEdit();
  const bool pointer = edit->viewport()->rect().contains(p_viewportPos);
  const auto posBlock = document->findBlock(p_position);
  const QPointF docPos = pointer ? QPointF(p_viewportPos.x() + edit->horizontalScrollBar()->value(),
                                           p_viewportPos.y() + edit->verticalScrollBar()->value())
                                 : QPointF(-1, -1);
  VAsciiDocEditor::PreviewHit source;
  for (const auto &item : m_items) {
    auto *widget = item.m_widget.data();
    if (!widget || item.m_renderer != m_renderer) {
      continue;
    }
    const auto anchor = anchorBlock(item);
    if (pointer && widget->isVisible() && widget->geometry().contains(p_viewportPos)) {
      const int verifyPos =
          item.m_inline ? item.m_start : (anchor.isValid() ? anchor.position() : item.m_start);
      return {widget, item.m_start, true, verifyPos};
    }
    if (!anchor.isValid()) {
      continue;
    }
    if (pointer && m_layout && !m_layout->blockBoundingRect(anchor).contains(docPos)) {
      continue;
    }
    if (item.m_inline) {
      if (p_position >= item.m_start && p_position <= item.m_end &&
          (p_position < item.m_end ||
           document->characterAt(p_position) == QChar::ParagraphSeparator)) {
        source = {widget, item.m_start, false, item.m_start};
        if (!pointer) {
          break;
        }
      }
    } else if (posBlock == anchor) {
      source = {widget, item.m_start, false, anchor.position()};
      if (!pointer) {
        break;
      }
    }
  }
  return source;
}

bool AsciiDocPreview::Item::matches(const adoc::Block &p_block, QStringView p_source) const {
  if (m_kind != p_block.m_kind || m_end != p_block.m_end || m_target != p_block.m_target ||
      m_asciiMath != p_block.m_asciiMath || m_language != p_block.m_language ||
      m_headerRows != p_block.m_headerRows || m_rows.size() != p_block.m_rows.size() ||
      p_source != m_expected) {
    return false;
  }
  // A host-rendered table may change shape when only its preceding attributes change.
  for (int r = 0; r < m_rows.size(); ++r) {
    const auto &old = m_rows.at(r);
    const auto &row = p_block.m_rows.at(r);
    if (old.size() != row.size()) {
      return false;
    }
    for (int c = 0; c < old.size(); ++c) {
      if (old[c].m_colSpan != row[c].m_colSpan || old[c].m_rowSpan != row[c].m_rowSpan ||
          old[c].m_text != row[c].m_text) {
        return false;
      }
    }
  }
  return true;
}

void AsciiDocPreview::invalidateRenderers() {
  ++m_renderer;
  m_resourcesPaused = true;
}

void AsciiDocPreview::sourceChanged(int p_position, int p_removed, int p_added, bool p_reset) {
  // A caller-initiated document replacement normally retires the old binding.
  // A replacement inside a commit callback is not permission to lose input.
  if (p_reset && (m_writing || m_flushing) && hasPendingEdits()) {
    p_reset = false;
  }
  if (m_layout && !p_reset) {
    // This precedes the synchronous QTextDocument layout pass. Deferring the
    // reservation shift would briefly put a band on the preceding paragraph.
    m_layout->rebaseWidgetPreviews(p_position, p_removed, p_added);
  }
  // Consume exactly one contentsChange, not a whole edit stack: a reentrant
  // source edit, even before the next parse, invalidates every old binding.
  if (std::exchange(m_ownInvalidation, false) && !p_reset) {
    m_waitingForParse = true;
    return; // replaceSource() updates the precise delimiter and write-back ranges.
  }
  const auto generation = ++m_generation;
  const bool alreadyStale = std::exchange(m_stale, true);
  if (p_reset) {
    m_resetPending = true;
    if (m_layout) {
      // updateConcealSource() already drops concealment on Qt's clear signal.
      m_layout->resetWidgetPreviews();
    }
    // Never carry rendered content across document identities. Avoid relayout
    // until Qt has finished its clear/setPlainText transaction.
    QTimer::singleShot(0, this, [this]() {
      if (m_resetPending) {
        clear();
      }
    });
  } else if (!m_resetPending) {
    const int after = p_position + p_removed;
    const int delta = p_added - p_removed;
    for (auto &item : m_items) {
      if (item.m_end <= p_position) {
        continue;
      }
      if (item.m_start >= after) {
        item.m_start += delta;
      } else if (item.m_start >= p_position) {
        item.m_start = p_position;
      }
      if (item.m_replaceStart >= after) {
        item.m_replaceStart += delta;
      }
      item.m_end = qMax(item.m_end, after) + delta;
    }
    scheduleReposition();
  }
  if (alreadyStale && !p_reset) {
    return;
  }
  // Suspend write authority until the fresh parse confirms the exact context.
  // A stale sheet may still hold the only copy of an uncommitted edit.
  QPointer<AsciiDocPreview> self(this);
  for (int i = 0; i < m_items.size(); ++i) {
    if (auto *table = m_items.at(i).table()) {
      if (p_reset) {
        table->revokeAuthority();
      } else {
        table->suspendAdapter();
      }
      if (!self || generation != m_generation) {
        break;
      }
    }
  }
}

bool AsciiDocPreview::hasPendingEdits() const {
  if (hasPreedit(m_editor->getTextEdit())) {
    return true;
  }
  for (const auto &item : m_items) {
    if (auto *table = item.table(); table && table->hasPendingEdits()) {
      return true;
    }
  }
  return false;
}

void AsciiDocPreview::publishPendingEdits(bool p_wake) {
  const bool pending = m_editor->hasPendingEdits();
  if (p_wake || m_pendingEdits != pending) {
    m_pendingEdits = pending;
    emit m_editor->pendingEditsChanged(pending);
  }
}

VAsciiDocEditor::FlushOutcome AsciiDocPreview::flushPendingEdits() {
  using Outcome = VAsciiDocEditor::FlushOutcome;
  if (m_flushing || m_writing) {
    return Outcome::Deferred;
  }
  QPointer<AsciiDocPreview> self(this);
  m_flushing = true;
  const auto finish = qScopeGuard([self]() {
    if (self) {
      self->m_flushing = false;
    }
  });
  auto *edit = m_editor->getTextEdit();
  if (hasPreedit(edit)) {
    if (QGuiApplication::focusObject() == edit && QGuiApplication::inputMethod()) {
      QGuiApplication::inputMethod()->commit();
    }
    if (!self || hasPreedit(edit)) {
      return Outcome::Deferred;
    }
  }
  const auto generation = m_generation;
  for (int i = 0; i < m_items.size(); ++i) {
    auto *table = m_items.at(i).table();
    if (!table || !table->hasPendingEdits()) {
      continue;
    }
    if (m_stale) {
      return m_editor->currentDocument() ? Outcome::Rejected : Outcome::Deferred;
    }
    const auto outcome = table->flushNow();
    if (!self || outcome == TablePreviewWidget::FlushOutcome::Rejected) {
      return Outcome::Rejected;
    }
    if (generation != m_generation || outcome == TablePreviewWidget::FlushOutcome::Deferred) {
      return Outcome::Deferred;
    }
  }
  // An observer of the source change can type again, even into an earlier sheet.
  return hasPendingEdits() ? Outcome::Deferred : Outcome::Settled;
}

void AsciiDocPreview::syncConcealSettings(const Config &p_config) {
  MarkdownConcealRules rules;
  if (const auto preset = p_config.m_concealPreset) {
    rules.setPreset(*preset);
  }
  m_concealRules = rules;
  m_concealedFormat = m_editor->theme()->editorStyle(Theme::ConcealedText).toTextCharFormat();
  m_tableHeaderFormat = m_editor->theme()->editorStyle(Theme::TableHeader).toTextCharFormat();
}

void AsciiDocPreview::applySettings(const Config &p_config) {
  m_tableEditingEnabled = p_config.m_tableEditingEnabled;
  syncConcealSettings(p_config);
  // A config change can race the parse of a just-flushed sheet. Its old
  // adapter still knows the source but must not call obsolete renderers.
  m_resourcesPaused = !m_editor->currentDocument();
  applyTableSettings();
}

void AsciiDocPreview::applyTableSettings() {
  QPointer<AsciiDocPreview> self(this);
  const auto generation = m_generation;
  auto *edit = m_editor->getTextEdit();
  const auto mode = m_editor->getInputMode();
  auto font = edit->font();
  if (m_editor->editorFontPointSize() > 0) {
    font.setPointSize(m_editor->editorFontPointSize());
  }
  const bool readOnly = m_stale || !m_tableEditingEnabled || edit->isReadOnly();
  for (int i = 0; i < m_items.size(); ++i) {
    QPointer<TablePreviewWidget> table = m_items.at(i).table();
    if (!table) {
      continue;
    }
    if (readOnly) {
      table->setReadOnly(true);
    }
    if (table && !readOnly) {
      table->setReadOnly(false);
    }
    if (table && table->font() != font) {
      table->setFont(font);
    }
    if (table) {
      table->setConcealRules(m_concealRules, m_concealedFormat);
      table->setHeaderFormat(m_tableHeaderFormat);
      table->setInputMode(mode ? mode->mode() : InputMode::NormalMode);
      table->sheet()->setAutoBracketsEnabled(edit->isAutoBracketsEnabled());
    }
    if (!self || generation != m_generation) {
      return;
    }
  }
}

void AsciiDocPreview::applySelectedTextHighlight() {
  if (!m_extraSelectionMgr) {
    return;
  }
  const QString text = m_extraSelectionMgr->activeSelectedText();
  const QTextCharFormat format = m_extraSelectionMgr->selectedTextFormat();
  for (int i = 0; i < m_items.size(); ++i) {
    if (auto *table = m_items.at(i).table()) {
      table->setHighlightedSelectedText(text, format);
    }
  }
}

void AsciiDocPreview::clearExternalSelectedTextHighlight() {
  m_externalHighlightOwner.clear();
  if (m_extraSelectionMgr) {
    m_extraSelectionMgr->clearExternalSelectedText();
  }
}

void AsciiDocPreview::publishStatus() {
  const auto status = m_focusedTable ? m_focusedTable->inputModeStatusWidget()
                                     : QSharedPointer<InputModeStatusWidget>();
  if (status == m_status) {
    return;
  }
  disconnect(m_statusFocusOut);
  m_status = status;
  if (status) {
    m_statusFocusOut = connect(status.data(), &InputModeStatusWidget::focusOut, this, [this]() {
      if (m_focusedTable && tableItem(m_focusedTable)) {
        m_focusedTable->focusSheet();
      }
    });
  }
  m_editor->overrideInputModeStatusWidget(status);
}

void AsciiDocPreview::focusChanged(QWidget *p_focus) {
  if (p_focus && m_status) {
    const auto host = m_status->widget();
    auto *proxy = p_focus->window()->focusProxy();
    if (host && (host.data() == p_focus || host->isAncestorOf(p_focus) ||
                 (proxy && host->isAncestorOf(proxy)))) {
      return; // The sheet's Vi command bar or its history popup.
    }
  }
  TablePreviewWidget *table = nullptr;
  for (auto *parent = p_focus; parent; parent = parent->parentWidget()) {
    if (auto *candidate = qobject_cast<TablePreviewWidget *>(parent)) {
      if (tableItem(candidate)) {
        table = candidate;
      }
      break;
    }
  }
  if (!table && p_focus == m_editor->getTextEdit() && m_externalHighlightOwner) {
    if (auto owner = m_externalHighlightOwner) {
      owner->clearSelection();
    }
    clearExternalSelectedTextHighlight();
  }
  if (table == m_focusedTable) {
    return;
  }
  QPointer<AsciiDocPreview> self(this);
  const auto previous = m_focusedTable;
  m_focusedTable = table;
  publishStatus();
  if (!self || m_focusedTable != table || p_focus != QApplication::focusWidget()) {
    return;
  }
  scheduleReposition();
  const auto mode = m_editor->getInputMode();
  if (table) {
    if (!previous && mode) {
      mode->focusOut();
    }
    if (m_extraSelectionMgr) {
      m_externalHighlightOwner = table;
      m_extraSelectionMgr->setExternalSelectedText(table->selectedTextForHighlight());
    }
  } else if (p_focus == m_editor->getTextEdit()) {
    if (previous) {
      previous->clearSelection();
    }
    clearExternalSelectedTextHighlight();
    if (mode) {
      mode->focusIn();
    }
  }
}

TablePreviewWidget *
AsciiDocPreview::createTable(const QSharedPointer<AsciiDocTablePreviewAdapter> &p_adapter) {
  auto *table = new TablePreviewWidget(nullptr, m_editor->getTextEdit()->viewport());
  table->setObjectName(QStringLiteral("asciidocTablePreview"));
  table->sheet()->setObjectName(QStringLiteral("asciidocTableSheet"));
  const auto name = QCoreApplication::translate("vte::TablePreviewSheet", "Table");
  table->setAccessibleName(name);
  table->sheet()->setAccessibleName(name);
  table->setConcealRules(m_concealRules, m_concealedFormat);
  table->setHeaderFormat(m_tableHeaderFormat);
  if (m_extraSelectionMgr && !m_extraSelectionMgr->activeSelectedText().isEmpty()) {
    table->setHighlightedSelectedText(m_extraSelectionMgr->activeSelectedText(),
                                      m_extraSelectionMgr->selectedTextFormat());
  }
  if (!table->setAdapter(p_adapter)) {
    delete table;
    return nullptr;
  }
  table->m_replaceSource = [self = QPointer<AsciiDocPreview>(this), table](const QString &p_text) {
    return self ? self->replaceSource(table, p_text) : PreviewReplacementResult::UnknownIdentity;
  };
  connect(table, &TablePreviewWidget::adapterPendingChanged, this,
          [this]() { publishPendingEdits(); });
  const auto refresh = [this, widget = QPointer<TablePreviewWidget>(table)]() {
    if (!m_stale && !m_resourcesPaused && tableItem(widget)) {
      const auto adapter = widget->adapter().staticCast<AsciiDocTablePreviewAdapter>();
      if (adapter) {
        adapter->refreshPreviews(widget);
      }
    }
  };
  connect(table, &TablePreviewWidget::adapterCommitAccepted, this, refresh, Qt::QueuedConnection);
  connect(
      table, &TablePreviewWidget::adapterReset, this,
      [this, refresh]() {
        if (m_stale && m_editor->currentDocument()) {
          // A conflicting sheet was explicitly cancelled; reconcile the new binding.
          m_editor->refreshPendingPreviews();
        } else {
          refresh();
        }
      },
      Qt::QueuedConnection);
  connect(table, &TablePreviewWidget::deleteTableRequested, this,
          [this, table]() { deleteTable(table); });
  connect(table, &TablePreviewWidget::focusEscapeRequested, this,
          [this, table](FocusEscapeDirection p_direction) { escape(table, p_direction); });
  connect(table, &TablePreviewWidget::inputModeStatusWidgetChanged, this, [this, table]() {
    if (m_focusedTable == table) {
      publishStatus();
    }
  });
  connect(table, &TablePreviewWidget::selectedTextHighlightChanged, this,
          [this, table](const QString &p_text) {
            if (m_focusedTable == table && m_extraSelectionMgr) {
              m_externalHighlightOwner = table;
              m_extraSelectionMgr->setExternalSelectedText(p_text);
            }
          });
  connect(table, &TablePreviewWidget::undoRequested, this, [this, table]() {
    QTextCursor cursor;
    if (validate(table, cursor) == PreviewReplacementResult::Accepted) {
      m_editor->getTextEdit()->undo();
    }
  });
  connect(table, &TablePreviewWidget::redoRequested, this, [this, table]() {
    QTextCursor cursor;
    if (validate(table, cursor) == PreviewReplacementResult::Accepted) {
      m_editor->getTextEdit()->redo();
    }
  });
  table->sheet()->setAutoBracketsEnabled(m_editor->getTextEdit()->isAutoBracketsEnabled());
  QPointer<TablePreviewWidget> tableGuard(table);
  connect(table->sheet(), &VTextEdit::canInsertFromMimeDataRequested, this,
          [this](const QMimeData *p_source, bool *p_handled, bool *p_allowed) {
            if (!isResourceMimeData(p_source)) {
              return;
            }
            emit m_editor->getTextEdit()->canInsertFromMimeDataRequested(p_source, p_handled,
                                                                         p_allowed);
          });
  connect(table->sheet(), &VTextEdit::insertFromMimeDataRequested, this,
          [this, tableGuard](const QMimeData *p_source, bool *p_handled) {
            if (!tableGuard || !isResourceMimeData(p_source)) {
              return;
            }
            QPointer<AsciiDocPreview> selfGuard(this);
            const QPointer<TablePreviewWidget> prev = m_activeMimeTable;
            m_activeMimeTable = tableGuard;
            const auto restore = qScopeGuard([selfGuard, prev]() {
              if (selfGuard) {
                selfGuard->m_activeMimeTable = prev;
              }
            });
            emit m_editor->getTextEdit()->insertFromMimeDataRequested(p_source, p_handled);
          });
  connect(table->sheet(), &TablePreviewSheet::ctrlClickedAt, this,
          [this, tableGuard](int p_position) { handleTableCtrlClick(tableGuard, p_position); });
  return table;
}

PreviewReplacementResult::Status AsciiDocPreview::validate(TablePreviewWidget *p_table,
                                                           QTextCursor &p_cursor) const {
  using Result = PreviewReplacementResult;
  const auto *item = tableItem(p_table);
  if (!item || !p_table->adapter()) {
    return Result::UnknownIdentity;
  }
  auto *doc = m_editor->document();
  if (m_stale || !m_layout || doc->documentLayout() != m_layout) {
    return Result::StaleSnapshot;
  }
  if (!p_table->isVisible() || !m_tableEditingEnabled || m_editor->getTextEdit()->isReadOnly() ||
      p_table->sheet()->isReadOnly()) {
    return Result::ReadOnly;
  }
  if (m_writing || m_layout->isBusy()) {
    return Result::Deferred;
  }
  if (item->m_end > doc->characterCount() - 1 || item->m_expected.isEmpty() ||
      item->m_end - item->m_replaceStart != item->m_expected.size()) {
    return Result::InvalidRange;
  }
  p_cursor = QTextCursor(doc);
  p_cursor.setPosition(item->m_replaceStart);
  p_cursor.setPosition(item->m_end, QTextCursor::KeepAnchor);
  if (p_cursor.selectedText().replace(QChar::ParagraphSeparator, '\n') != item->m_expected) {
    return Result::SourceMismatch;
  }
  return Result::Accepted;
}

PreviewReplacementResult::Status AsciiDocPreview::replaceSource(TablePreviewWidget *p_table,
                                                                const QString &p_text) {
  using Result = PreviewReplacementResult;
  QTextCursor cursor;
  const auto status = validate(p_table, cursor);
  if (status != Result::Accepted) {
    return status;
  }
  const int start = cursor.selectionStart();
  const int end = cursor.selectionEnd();
  const auto *binding = tableItem(p_table);
  const auto expected = binding->m_expected;
  const int delta = int(p_text.size()) - int(expected.size());
  // The serializer has verified the fragment with the native parser. The
  // opening delimiter can move when a new cols line precedes it.
  const auto original = QStringView(expected).sliced(binding->m_start - start);
  const auto delimiter = original.first(original.indexOf(u'\n') + 1);
  const int opening = int(p_text.indexOf(delimiter));
  if (delimiter.isEmpty() || opening < 0 || (opening > 0 && p_text.at(opening - 1) != u'\n')) {
    return Result::ParseFailure;
  }
  // Leave unchanged delimiters, fold anchors and surrounding cursors alone.
  int prefix = 0;
  const int common = int(qMin(expected.size(), p_text.size()));
  while (prefix < common && expected.at(prefix) == p_text.at(prefix)) {
    ++prefix;
  }
  if (prefix && expected.at(prefix - 1).isHighSurrogate()) {
    --prefix;
  }
  int suffix = 0;
  while (suffix < common - prefix &&
         expected.at(expected.size() - 1 - suffix) == p_text.at(p_text.size() - 1 - suffix)) {
    ++suffix;
  }
  if (suffix && expected.at(expected.size() - suffix).isLowSurrogate()) {
    --suffix;
  }
  cursor.setPosition(start + prefix);
  cursor.setPosition(end - suffix, QTextCursor::KeepAnchor);
  auto *edit = m_editor->getTextEdit();
  QPointer<QScrollBar> vbar = edit ? edit->verticalScrollBar() : nullptr;
  QPointer<QScrollBar> hbar = edit ? edit->horizontalScrollBar() : nullptr;
  const int vvalue = vbar ? vbar->value() : 0;
  const int hvalue = hbar ? hbar->value() : 0;

  QPointer<AsciiDocPreview> self(this);
  QPointer<TablePreviewWidget> table(p_table);
  m_writing = m_ownInvalidation = true;
  cursor.beginEditBlock();
  cursor.insertText(p_text.sliced(prefix, p_text.size() - prefix - suffix));
  cursor.endEditBlock();

  if (vbar) {
    const int clampedV = qBound(vbar->minimum(), vvalue, vbar->maximum());
    if (vbar->value() != clampedV) {
      vbar->setValue(clampedV);
    }
  }
  if (hbar) {
    const int clampedH = qBound(hbar->minimum(), hvalue, hbar->maximum());
    if (hbar->value() != clampedH) {
      hbar->setValue(clampedH);
    }
  }
  if (!self) {
    return Result::UnknownIdentity;
  }
  m_writing = m_ownInvalidation = false;
  if (m_stale || !table || !tableItem(table)) {
    return Result::StaleSnapshot;
  }
  // Until the asynchronous parse acknowledges this edit, these exact ranges
  // are the authority, including for a rapid Tab into another table.
  for (auto &item : m_items) {
    if (item.table() == table) {
      item.m_start = start + opening;
      item.m_expected = p_text;
    } else if (item.m_start >= end) {
      item.m_start += delta;
      if (item.m_replaceStart >= end) {
        item.m_replaceStart += delta;
      }
    }
    if (item.m_end >= end) {
      item.m_end += delta;
    }
  }
  scheduleReposition();
  return Result::Accepted;
}

void AsciiDocPreview::deleteTable(TablePreviewWidget *p_table) {
  QTextCursor cursor;
  if (validate(p_table, cursor) != PreviewReplacementResult::Accepted ||
      !p_table->tableDocument()->canDeleteTable()) {
    return;
  }
  if (cursor.selectionEnd() < cursor.document()->characterCount() - 1) {
    cursor.movePosition(QTextCursor::NextCharacter, QTextCursor::KeepAnchor);
  }
  // Unlike a write-back, this invalidates the sheet itself.
  cursor.beginEditBlock();
  cursor.removeSelectedText();
  cursor.endEditBlock();
}

void AsciiDocPreview::escape(TablePreviewWidget *p_table, FocusEscapeDirection p_direction) {
  const auto *item = tableItem(p_table);
  if (!item || m_stale || !m_layout || !p_table->isVisible()) {
    return;
  }
  QPointer<VTextEdit> edit = m_editor->getTextEdit();
  bool movedCaret = false;
  if (p_direction != FocusEscapeDirection::Keep) {
    auto block = edit->document()->findBlock(item->m_end - 1);
    if (!block.isVisible()) {
      block = edit->document()->findBlock(item->m_start);
    }
    bool following = false;
    if (p_direction == FocusEscapeDirection::Down) {
      auto next = edit->document()->findBlock(item->m_end - 1).next();
      while (next.isValid() && !next.isVisible()) {
        next = next.next();
      }
      if (next.isValid()) {
        block = next;
        following = true;
      }
    }
    if (block.isValid() && block.isVisible()) {
      QTextCursor cursor(block);
      if (!following) {
        cursor.movePosition(QTextCursor::EndOfBlock);
      }
      edit->setTextCursor(cursor);
      movedCaret = true;
    }
  }
  if (edit) {
    edit->setFocus(Qt::OtherFocusReason);
    if (movedCaret) {
      edit->ensureCursorVisible();
      edit->checkCenterCursor();
    }
  }
}

std::optional<bool> AsciiDocPreview::handleTableAction(AsciiDocAction p_action,
                                                       const QVariant &p_data) {
  const auto table = m_focusedTable;
  if (!table) {
    return std::nullopt;
  }
  QTextCursor cursor;
  if (!hasFocusWithin(table) || validate(table, cursor) != PreviewReplacementResult::Accepted) {
    return false;
  }
  const auto adapter = table->adapter().staticCast<AsciiDocTablePreviewAdapter>();
  return adapter->handleAction(table, p_action, p_data);
}

quint64 AsciiDocPreview::beginTableAction(QString *p_selectedText) {
  TablePreviewWidget *table = m_activeMimeTable.data();
  if (!table) {
    table = m_focusedTable.data();
    if (table && !hasFocusWithin(table)) {
      table = nullptr;
    }
  }
  QTextCursor outerCursor;
  if (!table || validate(table, outerCursor) != PreviewReplacementResult::Accepted) {
    return 0;
  }
  auto *sheet = table->sheet();
  if (!sheet || sheet->isReadOnly()) {
    return 0;
  }
  QPointer<TablePreviewWidget> widget(table);
  sheet->commitPreedit();
  if (!widget || !widget->sheet() || widget->sheet()->isReadOnly() ||
      validate(widget, outerCursor) != PreviewReplacementResult::Accepted) {
    return 0;
  }
  sheet = widget->sheet();
  sheet->clampCursorIntoTable();
  sheet->collapseComplexSelectionForMutation();
  auto *doc = sheet->tableDocument();
  if (!doc || !doc->isIntact()) {
    return 0;
  }
  const auto cursor = sheet->textCursor();
  const auto cell = doc->table()->cellAt(cursor);
  if (!cell.isValid() || m_nextTableActionTarget == 0) {
    return 0;
  }
  const auto selection = sheet->getSelection();
  const bool backward = cursor.position() < cursor.anchor();
  const int first = cell.firstPosition();
  const int last = cell.lastPosition();
  const int start =
      selection.isValid() ? qBound(first, selection.start(), last) : cursor.position();
  const int end = selection.isValid() ? qBound(first, selection.end(), last) : cursor.position();

  cancelTableAction(m_tableActionTarget.m_id);
  TableActionTarget target;
  target.m_id = m_nextTableActionTarget++;
  target.m_widget = widget;
  target.m_structureGeneration = doc->structureGeneration();
  target.m_row = cell.row();
  target.m_column = cell.column();
  target.m_anchor = doc->sourceOffset(cell.row(), cell.column(), backward ? end : start);
  target.m_caret = doc->sourceOffset(cell.row(), cell.column(), backward ? start : end);
  target.m_cellText = sheet->cellTextAt(sheet->currentCellIndex());
  m_tableActionTarget = target;
  m_tableActionTarget.m_changeConnection =
      connect(doc->document(), &QTextDocument::contentsChanged, this, [this]() {
        const auto &pending = m_tableActionTarget;
        auto *pendingWidget = pending.m_widget.data();
        auto *pendingDoc = pendingWidget ? pendingWidget->tableDocument() : nullptr;
        if (pendingDoc && pendingDoc->isApplyingInlinePreviews()) {
          return;
        }
        if (!pendingDoc || !pendingDoc->isIntact() ||
            pendingDoc->structureGeneration() != pending.m_structureGeneration ||
            !pendingDoc->isOrigin(pending.m_row, pending.m_column) ||
            pendingWidget->sheet()->cellTextAt(pending.m_row * pendingDoc->columnCount() +
                                               pending.m_column) != pending.m_cellText) {
          cancelTableAction(pending.m_id);
        }
      });
  if (p_selectedText) {
    *p_selectedText = doc->sourceText(start, end);
  }
  return target.m_id;
}

bool AsciiDocPreview::completeTableAction(quint64 p_targetId, AsciiDocAction p_action,
                                          const QVariant &p_data) {
  return completeTableActions(p_targetId, {{p_action, p_data}});
}

bool AsciiDocPreview::completeTableActions(
    quint64 p_targetId, const QList<QPair<AsciiDocAction, QVariant>> &p_actions) {
  if (p_targetId == 0 || p_targetId != m_tableActionTarget.m_id || p_actions.isEmpty()) {
    return false;
  }
  const auto target = m_tableActionTarget;
  cancelTableAction(p_targetId);
  auto *widget = target.m_widget.data();
  QTextCursor outerCursor;
  if (!widget || validate(widget, outerCursor) != PreviewReplacementResult::Accepted) {
    return false;
  }
  auto *sheet = widget->sheet();
  auto *doc = widget->tableDocument();
  if (!sheet || sheet->isReadOnly() || !doc || !doc->isIntact() ||
      doc->structureGeneration() != target.m_structureGeneration ||
      !doc->isOrigin(target.m_row, target.m_column) ||
      sheet->cellTextAt(target.m_row * doc->columnCount() + target.m_column) != target.m_cellText) {
    return false;
  }
  sheet->clearSelection();
  QTextCursor cursor(doc->document());
  cursor.setPosition(doc->documentPosition(target.m_row, target.m_column, target.m_anchor));
  cursor.setPosition(doc->documentPosition(target.m_row, target.m_column, target.m_caret),
                     QTextCursor::KeepAnchor);
  sheet->setTextCursor(cursor);
  const auto adapter = widget->adapter().staticCast<AsciiDocTablePreviewAdapter>();
  if (!adapter) {
    return false;
  }
  for (const auto &entry : p_actions) {
    if (!adoc::validCellAction(entry.first, entry.second)) {
      return false;
    }
  }
  bool first = true;
  for (const auto &entry : p_actions) {
    if (!first && entry.first == AsciiDocAction::Link) {
      widget->applyCellAction([](VTextEdit *p_edit) {
        auto c = p_edit->textCursor();
        c.insertText(QStringLiteral(" "));
        p_edit->setTextCursor(c);
      });
    }
    first = false;
    if (!adapter->handleAction(widget, entry.first, entry.second)) {
      return false;
    }
  }
  return true;
}

void AsciiDocPreview::cancelTableAction(quint64 p_targetId) {
  if (p_targetId == 0 || p_targetId != m_tableActionTarget.m_id) {
    return;
  }
  disconnect(m_tableActionTarget.m_changeConnection);
  m_tableActionTarget = TableActionTarget();
}

QString AsciiDocPreview::focusedTableSelectedText() const {
  auto *table = m_focusedTable.data();
  if (!table || !hasFocusWithin(table)) {
    return QString();
  }
  return table->focusedCellSelectedText();
}

void AsciiDocPreview::handleTableCtrlClick(TablePreviewWidget *p_table, int p_position) {
  if (!p_table || !tableItem(p_table) || !p_table->tableDocument() ||
      !p_table->tableDocument()->isIntact()) {
    return;
  }
  auto *doc = p_table->tableDocument();
  const auto cell = doc->table()->cellAt(p_position);
  if (!cell.isValid()) {
    return;
  }
  const QString cellSource = doc->sourceText(cell.firstPosition(), cell.lastPosition());
  if (cellSource.isEmpty()) {
    return;
  }
  const int offset = doc->sourceOffset(cell.row(), cell.column(), p_position);
  const auto adapter = p_table->adapter().staticCast<AsciiDocTablePreviewAdapter>();
  if (!adapter) {
    return;
  }
  if (const auto span = adapter->referenceAt(cellSource, offset)) {
    m_editor->activateInlineSpan(*span);
  }
}

void AsciiDocPreview::clear() {
  if (!m_resetPending && hasPendingEdits()) {
    return;
  }
  cancelTableAction(m_tableActionTarget.m_id);
  ++m_generation;
  m_resetPending = false;
  m_waitingForParse = false;
  const auto items = std::exchange(m_items, {});
  QPointer<AsciiDocPreview> self(this);
  if (m_layout && !m_layout->widgetPreviews().isEmpty()) {
    m_layout->setWidgetPreviews({});
  }
  if (self) {
    retire(items);
  }
}

void AsciiDocPreview::retire(const QVector<Item> &p_items) {
  QPointer<AsciiDocPreview> self(this);
  for (const auto &item : p_items) {
    if (!self) {
      return;
    }
    if (auto widget = item.m_widget) {
      widget->removeEventFilter(this);
      const bool focused = hasFocusWithin(widget) || m_focusedTable.data() == widget.data();
      if (auto *table = item.table()) {
        table->revokeAuthority();
      }
      if (self && focused) {
        m_editor->getTextEdit()->setFocus(Qt::OtherFocusReason);
      }
      if (self && widget && m_focusedTable.data() == widget.data()) {
        m_focusedTable.clear();
        publishStatus();
      }
      if (self && widget && m_externalHighlightOwner.data() == widget.data()) {
        clearExternalSelectedTextHighlight();
      }
      if (widget) {
        widget->deleteLater();
        widget->hide();
      }
    }
  }
}

QSet<int> AsciiDocPreview::update(const AsciiDocDocumentPtr &p_document, const Config &p_config) {
  // A host callback can change the config or the source. Keep its inputs alive and
  // never install anything produced for a superseded snapshot or generation.
  const auto document = p_document;
  const auto config = p_config;
  QPointer<AsciiDocPreview> self(this);
  const auto generation = ++m_generation;
  const auto current = [&]() {
    if (!self || !document || generation != m_generation || !m_layout) {
      return false;
    }
    const auto live = m_editor->currentDocument();
    return live && live->source() == document->source();
  };
  if (!config.m_inplacePreviewSources || !current()) {
    return {};
  }
  syncConcealSettings(config);
  auto *edit = m_editor->getTextEdit();
  auto *parent = edit->viewport();
  const QStringView source(document->source());
  // Stage new widgets alongside the live set. A failed callback must neither
  // retire a focused sheet nor leave partially bound widgets in the viewport.
  QHash<int, int> live;
  QHash<int, int> liveInline;
  if (!m_resetPending) {
    for (int i = 0; i < m_items.size(); ++i) {
      const auto &item = m_items.at(i);
      if (item.m_widget && item.m_end > item.m_start) {
        (item.m_inline ? liveInline : live).insert(item.m_start, i);
      }
    }
  }
  QVector<Item> next;
  QVector<QPointer<QWidget>> created;
  auto cleanup = qScopeGuard([&created]() {
    for (const auto &widget : std::as_const(created)) {
      if (widget) {
        widget->deleteLater();
      }
    }
  });
  QSet<int> reused;
  QSet<quint64> refreshTables;
  QSet<int> previewed;
  const auto add = [&](QWidget *p_widget, int p_start, int p_end, bool p_inline, Kind p_kind,
                       const QString &p_target) {
    if (self && p_widget) {
      created.append(p_widget);
    }
    if (!current()) {
      return false;
    }
    if (p_widget) {
      p_widget->installEventFilter(this);
      auto &item = next.emplaceBack();
      item.m_widget = p_widget;
      item.m_start = p_start;
      item.m_end = p_end;
      item.m_inline = p_inline;
      item.m_kind = p_kind;
      item.m_target = p_target;
      item.m_identity = ++m_nextIdentity;
      item.m_renderer = m_renderer;
    }
    return true;
  };
  for (const auto &block : document->blocks()) {
    if (!enabled(block.m_kind, config.m_inplacePreviewSources)) {
      continue;
    }
    const auto raw = source.sliced(block.m_start, block.m_end - block.m_start);
    const auto index = live.value(block.m_start, -1);
    if (index >= 0) {
      const auto &item = m_items.at(index);
      bool matches =
          item.m_renderer == m_renderer && item.m_kind == block.m_kind && item.m_end == block.m_end;
      if (matches) {
        if (auto *table = item.table()) {
          const auto adapter = table->cachedAdapter().staticCast<AsciiDocTablePreviewAdapter>();
          matches = adapter && item.m_replaceStart == block.m_end - item.m_expected.size() &&
                    item.m_expected == adapter->expectedSource() &&
                    adapter->matches(document, block);
          if (matches && adapter->hasMissingPreviews()) {
            refreshTables.insert(item.m_identity);
          }
        } else {
          matches = item.matches(block, raw);
        }
      }
      if (matches) {
        reused.insert(index);
        next.append(item);
        previewed.insert(block.m_firstLine);
        continue;
      }
    }
    QWidget *widget = nullptr;
    if (config.m_previewFactory) {
      widget = config.m_previewFactory(block, raw.toString(), parent);
      if (!current()) {
        if (self && widget) {
          widget->deleteLater();
        }
        return {};
      }
    }
    if (!widget) {
      const auto body = source.sliced(block.m_bodyStart, block.m_bodyEnd - block.m_bodyStart);
      switch (block.m_kind) {
      case Kind::Image:
      case Kind::Stem:
        widget = imagePreview(config, block.m_kind, block.m_target, body, false, block.m_asciiMath,
                              parent);
        break;
      case Kind::Admonition: {
        auto *label = new QLabel(parent);
        label->setObjectName(QStringLiteral("asciidocAdmonitionPreview"));
        label->setTextFormat(Qt::PlainText);
        label->setWordWrap(true);
        label->setMargin(8);
        label->setFrameShape(QFrame::StyledPanel);
        label->setBackgroundRole(QPalette::AlternateBase);
        label->setAutoFillBackground(true);
        auto text = block.m_target.toUpper();
        text += QStringLiteral(": ");
        label->setText(text.append(body.trimmed()));
        widget = label;
        break;
      }
      case Kind::Table: {
        const auto adapter = QSharedPointer<AsciiDocTablePreviewAdapter>::create(
            document, block, config,
            m_editor->editorFontPointSize() - m_editor->baseEditorFontPointSize());
        if (adapter->grid().m_cells.isEmpty()) {
          break;
        }
        const auto expected = adapter->expectedSource();
        if (index >= 0 && !m_stale) {
          const auto item = m_items.at(index);
          QPointer<TablePreviewWidget> table = item.table();
          if (table && table->adapter() && item.m_replaceStart == adapter->start() &&
              item.m_end == adapter->end() && item.m_expected == expected) {
            if (item.m_renderer == m_renderer) {
              const auto old = table->adapter().staticCast<AsciiDocTablePreviewAdapter>();
              adapter->reuseResources(*old);
            }
            table->updateAdapter(adapter);
            if (!current() || !table) {
              return {};
            }
            // A newer uncommitted reshape still owns tags from its old serializer.
            // Keep the live sheet, but never resume callbacks on that old adapter.
            // A commit schedules a new parse; on rollback we can rebind immediately.
            if (table->adapter() != adapter) {
              m_resourcesPaused = true;
              const auto outcome = table->flushNow();
              if (!current() || !table || outcome != TablePreviewWidget::FlushOutcome::Settled) {
                return {};
              }
              table->updateAdapter(adapter);
              if (!current() || !table || table->adapter() != adapter) {
                return {};
              }
            }
            reused.insert(index);
            next.append(item);
            next.last().m_renderer = m_renderer;
            refreshTables.insert(item.m_identity);
            previewed.insert(block.m_firstLine);
            continue;
          }
        }
        auto *table = createTable(adapter);
        if (!add(table, block.m_start, block.m_end, false, block.m_kind, block.m_target)) {
          return {};
        }
        if (table) {
          next.last().m_replaceStart = adapter->start();
          next.last().m_expected = expected;
          refreshTables.insert(next.last().m_identity);
          previewed.insert(block.m_firstLine);
        }
        continue;
      }
      default:
        break;
      }
    }
    if (!add(widget, block.m_start, block.m_end, false, block.m_kind, block.m_target)) {
      return {};
    }
    if (widget) {
      next.last().m_expected = raw.toString();
      next.last().m_language = block.m_language;
      next.last().m_asciiMath = block.m_asciiMath;
      next.last().m_headerRows = block.m_headerRows;
      next.last().m_rows = block.m_rows;
      previewed.insert(block.m_firstLine);
    }
  }
  for (const auto &span : document->inlines()) {
    if (span.m_kind != adoc::InlineKind::Image && span.m_kind != adoc::InlineKind::Stem) {
      continue;
    }
    const auto kind = span.m_kind == adoc::InlineKind::Image ? Kind::Image : Kind::Stem;
    if (enabled(kind, config.m_inplacePreviewSources)) {
      const auto raw = source.sliced(span.m_start, span.m_end - span.m_start);
      const int index = liveInline.value(span.m_start, -1);
      if (index >= 0) {
        const auto &item = m_items.at(index);
        if (item.m_renderer == m_renderer && item.m_kind == kind && item.m_end == span.m_end &&
            item.m_asciiMath == span.m_asciiMath && item.m_target == span.m_target &&
            item.m_expected == raw) {
          reused.insert(index);
          next.append(item);
          continue;
        }
      }
      const auto body = source.sliced(span.m_bodyStart, span.m_bodyEnd - span.m_bodyStart);
      auto *widget =
          imagePreview(config, kind, span.m_target, body, true, span.m_asciiMath, parent);
      if (!add(widget, span.m_start, span.m_end, true, kind, span.m_target)) {
        return {};
      }
      if (widget) {
        next.last().m_expected = raw.toString();
        next.last().m_asciiMath = span.m_asciiMath;
      }
    }
  }
  // A factory may start claiming a table on this parse. Never retire a
  // newer edit along with it; a successful flush will request a fresh parse.
  for (int index = 0; index < m_items.size(); ++index) {
    auto *table = m_items.at(index).table();
    if (table && !reused.contains(index) && table->hasPendingEdits()) {
      if (m_stale || table->flushNow() != TablePreviewWidget::FlushOutcome::Settled || !current()) {
        return {};
      }
    }
  }
  for (int index : std::as_const(reused)) {
    m_items[index].m_widget.clear();
  }
  next.swap(m_items);
  cleanup.dismiss();
  m_resetPending = false;
  m_stale = false;
  retire(next);
  if (!current()) {
    return {};
  }
  if (m_items.isEmpty()) {
    m_layout->setWidgetPreviews({});
    return {};
  }
  applySettings(config);
  for (int i = 0; current() && i < m_items.size(); ++i) {
    if (QPointer<TablePreviewWidget> table = m_items.at(i).table()) {
      const bool refresh = refreshTables.contains(m_items.at(i).m_identity);
      table->resumeAdapter();
      if (!refresh || !current() || !table) {
        continue;
      }
      const auto adapter = table->adapter().staticCast<AsciiDocTablePreviewAdapter>();
      if (adapter) {
        adapter->refreshPreviews(table);
      }
    }
  }
  return previewed;
}

bool AsciiDocPreview::eventFilter(QObject *p_object, QEvent *p_event) {
  if (p_object == m_editor->getTextEdit()) {
    if (p_event->type() == QEvent::ReadOnlyChange || p_event->type() == QEvent::FontChange) {
      applyTableSettings();
    }
  } else if (p_object == m_editor->getTextEdit()->viewport()) {
    if (p_event->type() == QEvent::Resize || p_event->type() == QEvent::Show) {
      scheduleReposition();
    }
  } else if (p_event->type() == QEvent::LayoutRequest || p_event->type() == QEvent::FontChange) {
    scheduleReposition();
  } else if (p_event->type() == QEvent::KeyPress && !qobject_cast<TablePreviewWidget *>(p_object) &&
             static_cast<QKeyEvent *>(p_event)->key() == Qt::Key_Escape) {
    m_editor->getTextEdit()->setFocus(Qt::OtherFocusReason);
    return true;
  }
  return QObject::eventFilter(p_object, p_event);
}

void AsciiDocPreview::scheduleReposition() {
  if (m_repositionPending || m_items.isEmpty()) {
    return;
  }
  m_repositionPending = true;
  QTimer::singleShot(0, this, [this]() {
    m_repositionPending = false;
    reposition();
  });
}

void AsciiDocPreview::reposition() {
  if (!m_layout || m_items.isEmpty() || m_resetPending || m_writing) {
    return;
  }
  if (m_layout->isBusy()) {
    m_layout->requestIdleNotification();
    return;
  }
  QPointer<AsciiDocPreview> self(this);
  const auto generation = m_generation;
  auto *document = m_editor->document();
  const auto width = m_layout->availableContentWidth();
  QVector<TextDocumentLayout::WidgetPreviewSpec> specs;
  specs.reserve(m_items.size());
  for (int i = 0; i < m_items.size(); ++i) {
    const auto item = m_items.at(i);
    auto widget = item.m_widget;
    const auto anchor = anchorBlock(item);
    if (!widget || !anchor.isValid()) {
      continue;
    }
    TextDocumentLayout::WidgetPreviewSpec spec;
    spec.m_id = item.m_identity;
    spec.m_startPos = item.m_start;
    spec.m_endPos = item.m_end;
    qreal available = width;
    if (item.m_inline) {
      spec.m_placement = PreviewPlacement::InlineAboveLine;
      spec.m_fullWidth = true;
      qreal x = 0;
      m_layout->inlinePlacementWidth(item.m_start, item.m_end, &x);
      available -= x - document->documentMargin();
    } else if (anchor.blockNumber() != document->findBlock(item.m_end - 1).blockNumber()) {
      spec.m_startPos = anchor.position();
      spec.m_endPos = anchor.position() + anchor.length() - 1;
    }
    auto size = widget->sizeHint();
    if (!self || generation != m_generation || !widget) {
      return;
    }
    if (!size.isValid()) {
      size = widget->size();
    }
    size = size.expandedTo(widget->minimumSize()).boundedTo(widget->maximumSize());
    if (item.table()) {
      spec.m_width = available > 0 ? available : m_editor->getTextEdit()->viewport()->width();
    } else {
      spec.m_width = available > 0 ? qMin<qreal>(available, size.width()) : size.width();
    }
    const int height = widget->heightForWidth(qRound(spec.m_width));
    if (!self || generation != m_generation || !widget) {
      return;
    }
    spec.m_height = height > 0 ? height : size.height();
    specs.append(spec);
  }
  // TextDocumentLayout computes its delta by merging identity-sorted ranges.
  const auto byId = [](const auto &p_a, const auto &p_b) { return p_a.m_id < p_b.m_id; };
  if (!std::is_sorted(specs.cbegin(), specs.cend(), byId)) {
    std::sort(specs.begin(), specs.end(), byId);
  }
  m_layout->setWidgetPreviews(specs);
  if (self && generation == m_generation) {
    if (m_editor->currentDocument()) {
      m_waitingForParse = false;
    }
    placeWidgets();
  }
}

void AsciiDocPreview::placeWidgets() {
  if (!m_layout || m_items.isEmpty() || m_resetPending || m_writing) {
    return;
  }
  if (m_layout->isBusy()) {
    m_layout->requestIdleNotification();
    return;
  }
  const auto *edit = m_editor->getTextEdit();
  const auto viewport = edit->viewport()->rect();
  const int dx = -edit->horizontalScrollBar()->value();
  const int dy = -edit->verticalScrollBar()->value();
  QPointer<AsciiDocPreview> self(this);
  const auto generation = m_generation;
  for (int i = 0; i < m_items.size(); ++i) {
    auto widget = m_items.at(i).m_widget;
    if (!widget) {
      continue;
    }
    const auto rect =
        m_layout->widgetPreviewRect(m_items.at(i).m_identity).translated(dx, dy).toAlignedRect();
    // Keep a focused editor alive while scrolling, but not when its source folds away.
    const bool focused = hasFocusWithin(widget) || m_focusedTable.data() == widget.data();
    // While an edit is being laid out a still-live anchor may not yet have a
    // rectangle. Do not flash its widget off just to move it in the next pass.
    if (rect.isEmpty() && ((m_stale && m_repositionPending) ||
                           (focused && m_waitingForParse && m_items.at(i).table()))) {
      continue;
    }
    const bool visible = !rect.isEmpty() && (focused || viewport.intersects(rect));
    if (visible && widget->geometry() != rect) {
      widget->setGeometry(rect);
    } else if (!visible && focused) {
      m_editor->getTextEdit()->setFocus(Qt::OtherFocusReason);
    }
    if (!self || generation != m_generation || !widget) {
      return;
    }
    if (widget->isHidden() == visible) {
      widget->setVisible(visible);
    }
    if (!self || generation != m_generation) {
      return;
    }
  }
}
} // namespace vte

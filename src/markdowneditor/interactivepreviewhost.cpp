#include "interactivepreviewhost.h"

#include <algorithm>
#include <climits>
#include <limits>

#include <QApplication>
#include <QEvent>
#include <QMimeData>
#include <QScopeGuard>
#include <QScopedValueRollback>
#include <QScrollBar>
#include <QTextBlock>
#include <QTextDocument>
#include <QTextTable>
#include <QTimer>
#include <QWidget>

#include <inputmode/abstractinputmode.h>
#include <texteditor/extraselectionmgr.h>
#include <texteditor/inputmodestatuswidget.h>
#include <texteditor/textfolding.h>
#include <vtextedit/htmlimgscanner.h>
#include <vtextedit/markdownhighlighter.h>
#include <vtextedit/previewmgr.h>
#include <vtextedit/theme.h>
#include <vtextedit/vmarkdowneditor.h>
#include <vtextedit/vtextedit.h>

#include "markdownastwalker.h"
#include "previewbuilder.h"
#include "previewfromast.h"
#include "previewlogging.h"
#include <tablepreview/tablepreviewwidget.h>

using namespace vte;

namespace {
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

const char *statusName(PreviewReplacementResult::Status p_status) {
  switch (p_status) {
  case PreviewReplacementResult::Accepted:
    return "Accepted";
  case PreviewReplacementResult::UnknownIdentity:
    return "UnknownIdentity";
  case PreviewReplacementResult::StaleSnapshot:
    return "StaleSnapshot";
  case PreviewReplacementResult::SourceMismatch:
    return "SourceMismatch";
  case PreviewReplacementResult::InvalidRange:
    return "InvalidRange";
  case PreviewReplacementResult::ReadOnly:
    return "ReadOnly";
  case PreviewReplacementResult::ParseFailure:
    return "ParseFailure";
  case PreviewReplacementResult::ElementCountMismatch:
    return "ElementCountMismatch";
  case PreviewReplacementResult::TypeMismatch:
    return "TypeMismatch";
  case PreviewReplacementResult::Deferred:
    return "Deferred";
  default:
    return "?";
  }
}
} // namespace

const char *InteractivePreviewHost::c_objectName = "vte_interactive_preview_host";

const char *InteractivePreviewHost::c_enabledTypeMaskProperty = "vte_preview_enabled_type_mask";

const char *InteractivePreviewHost::c_reconcileDeliveryCountProperty =
    "vte_preview_reconcile_deliveries";

const char *InteractivePreviewHost::c_foldRefreshCountProperty = "vte_preview_fold_refreshes";

const char *InteractivePreviewHost::c_owedWorkDrainCountProperty = "vte_preview_owed_work_drains";

const char *InteractivePreviewHost::c_previewsBoundProperty = "vte_preview_previews_bound";

const char *InteractivePreviewHost::c_widgetsRealizedProperty = "vte_preview_widgets_realized";

const char *InteractivePreviewHost::c_widgetsDestroyedProperty = "vte_preview_widgets_destroyed";

const char *InteractivePreviewHost::c_publishesProperty = "vte_preview_publishes";

const char *InteractivePreviewHost::c_geometrySetCallsProperty = "vte_preview_geometry_set_calls";

const char *InteractivePreviewHost::c_identityFallbackHitsProperty =
    "vte_preview_identity_fallback_hits";

const char *InteractivePreviewHost::c_rebuildAllsProperty = "vte_preview_rebuild_alls";

const char *InteractivePreviewHost::c_measurementsProperty = "vte_preview_measurements";

const char *InteractivePreviewHost::c_tableCellsBuiltProperty = "vte_preview_table_cells_built";

const char *InteractivePreviewHost::c_snippetParsesProperty = "vte_preview_snippet_parses";

const char *InteractivePreviewHost::c_countersResetProperty = "vte_preview_counters_reset";

const int InteractivePreviewHost::c_replacementRetryBudget = 8;

InteractivePreviewHost::BlockGuard::BlockGuard(InteractivePreviewHost *p_host, Reason p_reason)
    : m_host(p_host), m_reason(p_reason) {
  ++m_host->m_blockDepth;
  if (m_reason == Reason::FactoryCallback) {
    ++m_host->m_factoryCallbackDepth;
  }
  if (m_reason == Reason::SourceReplacement) {
    ++m_host->m_sourceReplacementDepth;
  }
}

InteractivePreviewHost::BlockGuard::~BlockGuard() {
  Q_ASSERT(m_host->m_blockDepth > 0);
  if (m_reason == Reason::FactoryCallback) {
    Q_ASSERT(m_host->m_factoryCallbackDepth > 0);
    --m_host->m_factoryCallbackDepth;
  }
  if (m_reason == Reason::SourceReplacement) {
    Q_ASSERT(m_host->m_sourceReplacementDepth > 0);
    --m_host->m_sourceReplacementDepth;
  }

  if (--m_host->m_blockDepth > 0) {
    return;
  }

  // Outermost guard: whatever was owed while the block was held can be
  // delivered now. This only arms a timer, so it is safe during unwinding.
  m_host->scheduleOwedWork();
}

// Exclusive offset after the last non-whitespace character.
//
// findSoleMatchingElement() accepts trailing whitespace after the matched
// element, so an accepted replacement's span and the parsed element's span can
// differ: the anchor keeps spanning the whole replacement while the folding
// region ends at the last non-blank line. Both the query and the restore have
// to describe the element, not the anchor.
static int trimmedEndOffset(const QString &p_text) {
  int end = p_text.size();
  while (end > 0 && p_text.at(end - 1).isSpace()) {
    --end;
  }
  return end;
}

static int typeOrder(PreviewElementType p_type) { return static_cast<int>(p_type); }

static int typeIndex(PreviewElementType p_type) {
  const int index = static_cast<int>(p_type);
  Q_ASSERT(index >= 0 && index < c_previewElementTypeCount);
  return index;
}

InteractivePreviewHost::InteractivePreviewHost(VMarkdownEditor *p_editor)
    : QObject(p_editor), m_editor(p_editor) {
  setObjectName(QLatin1String(c_objectName));

  registerPreviewMetaTypes();

  m_textEdit = m_editor->getTextEdit();
  m_doc = m_editor->document();
  m_layout = m_editor->documentLayout();

  connect(m_layout, &TextDocumentLayout::widgetPreviewGeometryChanged, this,
          &InteractivePreviewHost::syncWidgetGeometry);

  // The second of the two unblock edges. The first is the outermost BlockGuard.
  connect(m_layout, &TextDocumentLayout::becameIdle, this,
          &InteractivePreviewHost::scheduleOwedWork);

  if (m_textEdit) {
    connect(m_textEdit, &VTextEdit::resized, this, &InteractivePreviewHost::schedulePublish);
    // Read-only is not observable through any signal, so watch the event.
    m_textEdit->installEventFilter(this);
    // The viewport's Show is the demand edge that realizes the previews of an
    // editor which was hidden - a background tab, or one never shown yet.
    if (auto *vp = m_textEdit->viewport()) {
      vp->installEventFilter(this);
    }
    // Scrolling only shifts the viewport mapping, so it takes the cheap path.
    if (auto vbar = m_textEdit->verticalScrollBar()) {
      connect(vbar, &QScrollBar::valueChanged, this, &InteractivePreviewHost::applyScrollOffset);
    }
    if (auto hbar = m_textEdit->horizontalScrollBar()) {
      connect(hbar, &QScrollBar::valueChanged, this, &InteractivePreviewHost::applyScrollOffset);
    }
  }

  // A preview's focusable widget is a descendant of the preview root, whose
  // FocusIn an event filter on the root never sees, hence the global watch.
  connect(qApp, &QApplication::focusChanged, this,
          &InteractivePreviewHost::handleApplicationFocusChanged);

  connect(m_editor->getPreviewMgr(), &PreviewMgr::previewDataUpdated, this,
          &InteractivePreviewHost::capturePreviewData, Qt::DirectConnection);

  if (m_doc) {
    // Rebase layout widget preview ranges synchronously on contentsChange so a
    // folded preview's reservation stays anchored to its first block during the
    // documentChanged() relayout instead of transiently collapsing the document
    // height and clamping the vertical scrollbar.
    connect(m_doc, &QTextDocument::contentsChange, this,
            [this](int p_position, int p_removed, int p_added) {
              // Ignore document-wide formatting notifications (0, charCount, charCount),
              // which do not mutate source positions.
              if (p_position == 0 && p_removed == p_added && p_added == m_doc->characterCount()) {
                return;
              }
              if (m_layout && !m_items.isEmpty()) {
                m_layout->rebaseWidgetPreviews(p_position, p_removed, p_added);
              }
            });
    // The live anchors follow every edit, so resubmit the reservations as soon
    // as the event loop turns instead of waiting for the next parse.
    connect(m_doc, &QTextDocument::contentsChanged, this, [this]() {
      if (!m_items.isEmpty()) {
        scheduleTableCellPreviewRefresh();
        schedulePublish();
      }
    });
  }

  // Built-in renderers use priority 0 so applications can override them.
  m_tableFactory = new TablePreviewWidgetFactory(this);
  m_tableFactory->setSyntaxStyles(m_editor->getHighlighter()->getSyntaxStyles(),
                                  m_editor->getHighlighter()->documentParseOptions());
  if (m_editor && m_editor->theme()) {
    m_tableFactory->setHeaderFormat(
        m_editor->theme()->editorStyle(Theme::TableHeader).toTextCharFormat());
  }
  connect(m_editor->getHighlighter(), &MarkdownHighlighter::syntaxStylesChanged, this,
          &InteractivePreviewHost::schedulePublish);
  connect(m_editor->getHighlighter(), &MarkdownHighlighter::documentParseOptionsChanged, this,
          &InteractivePreviewHost::schedulePublish);
  connect(m_tableFactory.data(), &TablePreviewWidgetFactory::focusEscapeRequested, this,
          [this](TablePreviewWidget *p_widget, FocusEscapeDirection p_direction) {
            handleFocusEscape(p_widget, p_direction);
          });
  connect(m_tableFactory.data(), &TablePreviewWidgetFactory::undoRequested, this,
          [this](TablePreviewWidget *p_widget) { handleSheetUndo(p_widget); });
  connect(m_tableFactory.data(), &TablePreviewWidgetFactory::redoRequested, this,
          [this](TablePreviewWidget *p_widget) { handleSheetRedo(p_widget); });
  connect(m_tableFactory.data(), &TablePreviewWidgetFactory::deleteTableRequested, this,
          [this](TablePreviewWidget *p_widget) { handleDeleteTable(p_widget); });
  connect(m_tableFactory.data(), &TablePreviewWidgetFactory::inputModeStatusWidgetChanged, this,
          [this](TablePreviewWidget *p_widget) {
            // Only for the sheet which owns the FOCUS, so a background sheet
            // swapping its mode cannot take the slot away from the focused
            // one. Deliberately not compared against m_inputModeStatusOwnerId,
            // which is 0 whenever the focused sheet's mode has no status
            // widget of its own - the Normal and vscode modes have none, and
            // that is exactly the case where switching to Vi has to mount one.
            const quint64 id = identityOf(p_widget);
            if (id != 0 && id == m_focusDomainId) {
              publishInputModeStatusWidget(id);
            }
          });
  registerFactory(m_tableFactory.data(), 0);

  if (m_editor) {
    // Decision D6: the sheets follow the editor's configured input mode and
    // track changes to it.
    connect(m_editor, &VTextEditor::modeChanged, this, &InteractivePreviewHost::applyInputMode);
    applyInputMode();
    if (auto *mgr = m_editor->extraSelectionMgr()) {
      connect(mgr, &ExtraSelectionMgr::selectedTextHighlightChanged, this,
              &InteractivePreviewHost::applySelectedTextHighlight);
      connect(mgr, &ExtraSelectionMgr::selectedTextFormatChanged, this,
              &InteractivePreviewHost::applySelectedTextHighlight);
    }
  }
  publishEnabledTypeMask();
}

InteractivePreviewHost::~InteractivePreviewHost() {
  cancelImageInsertion(m_imageInsertionRequest.m_id);
  cancelTableImageEdit(m_tableImageEditRequest.m_id);
  removeAllItems(true);
  // Nothing may survive the editor, including removals whose deferred deletion
  // has not been delivered yet.
  flushPendingDeletions();
}

QWidget *InteractivePreviewHost::viewport() const {
  return m_textEdit ? m_textEdit->viewport() : nullptr;
}

// ---------------------------------------------------------------------------
// Factories
// ---------------------------------------------------------------------------

bool InteractivePreviewHost::registerFactory(PreviewWidgetFactory *p_factory, int p_priority) {
  // Reject reentrant registration: a factory must not mutate the registry from
  // inside its own callback, and reparenting itself must not recurse either.
  if (!p_factory || m_reconciling || inFactoryCallback() || m_mutatingFactories) {
    return false;
  }

  for (const auto &entry : m_factories) {
    if (entry.m_factory.data() == p_factory) {
      return false;
    }
  }

  m_mutatingFactories = true;

  FactoryEntry entry;
  entry.m_factory = p_factory;
  entry.m_priority = p_priority;
  entry.m_order = m_nextFactoryOrder++;
  m_factories.append(entry);

  // Ownership transfers to the host.
  p_factory->setParent(this);

  m_mutatingFactories = false;

  qCDebug(previewHostLog) << "registered factory" << p_factory->metaObject()->className()
                          << "priority" << p_priority << "- now" << m_factories.size()
                          << "factory(ies)";

  publishEnabledTypeMask();
  // A new factory may claim a type nothing claimed before, whose snapshots the
  // last publication therefore never built. It may also outrank an incumbent
  // for every type it advertises, which is a rebuild of all of them - but that
  // half is served by the replay; only the newly claimable types need the
  // highlighter.
  reconcileLater(true);
  return true;
}

bool InteractivePreviewHost::unregisterFactory(PreviewWidgetFactory *p_factory) {
  if (!p_factory) {
    return false;
  }

  for (int i = 0; i < m_factories.size(); ++i) {
    if (m_factories[i].m_factory.data() != p_factory) {
      continue;
    }

    // Erase first so a reentrant callback cannot resolve it anymore.
    m_factories.removeAt(i);

    p_factory->deleteLater();

    qCDebug(previewHostLog) << "unregistered factory" << p_factory->metaObject()->className()
                            << "- now" << m_factories.size() << "factory(ies)";

    publishEnabledTypeMask();
    // Unregistering can only ever remove a claim, never add one. Whatever
    // types the remaining factories still claim were already claimable, so
    // m_lastPreviews holds their snapshots and the replay is sufficient.
    reconcileLater(false);
    return true;
  }

  return false;
}

QVector<InteractivePreviewHost::FactoryEntry> InteractivePreviewHost::orderedFactories() const {
  QVector<FactoryEntry> result;
  result.reserve(m_factories.size());
  for (const auto &entry : m_factories) {
    if (!entry.m_factory.isNull()) {
      result.append(entry);
    }
  }

  std::stable_sort(result.begin(), result.end(),
                   [](const FactoryEntry &p_a, const FactoryEntry &p_b) {
                     if (p_a.m_priority != p_b.m_priority) {
                       // Descending explicit priority.
                       return p_a.m_priority > p_b.m_priority;
                     }
                     return p_a.m_order < p_b.m_order;
                   });

  return result;
}

bool InteractivePreviewHost::isFactoryActive(PreviewWidgetFactory *p_factory) const {
  for (const auto &entry : m_factories) {
    if (entry.m_factory.data() == p_factory) {
      return true;
    }
  }

  return false;
}

bool InteractivePreviewHost::isTypeClaimable(PreviewElementType p_type) {
  // supportedTypes() is application code and may unregister a factory (or
  // register another one) from inside the call, which mutates m_factories.
  // Iterate a snapshot and mark the span as a callback, exactly as
  // createWidgetFor() does; without the guard a reentrant registerFactory()
  // would even be accepted and could reallocate the vector under us.
  const auto factories = orderedFactories();
  for (const auto &entry : factories) {
    QPointer<PreviewWidgetFactory> factory = entry.m_factory;
    if (factory.isNull() || !isFactoryActive(factory.data())) {
      continue;
    }

    QVector<PreviewElementType> supported;
    {
      BlockGuard guard(this, BlockGuard::Reason::FactoryCallback);
      supported = factory->supportedTypes();
    }

    // The factory may have been deactivated or destroyed by its own callback.
    if (factory.isNull() || !isFactoryActive(factory.data())) {
      continue;
    }

    if (supported.contains(p_type)) {
      return true;
    }
  }

  return false;
}

void InteractivePreviewHost::publishEnabledTypeMask() {
  auto highlighter = m_editor ? m_editor->getHighlighter() : nullptr;
  if (!highlighter) {
    return;
  }

  int mask = 0;
  if (m_enabled) {
    for (int i = 0; i < c_previewElementTypeCount; ++i) {
      const auto type = static_cast<PreviewElementType>(i);
      // Building a snapshot only pays off when something can render it.
      if (m_typeEnabled[i] && isTypeClaimable(type)) {
        mask |= (1 << i);
      }
    }
  }

  highlighter->setProperty(c_enabledTypeMaskProperty, mask);

  if (previewHostLog().isDebugEnabled()) {
    QStringList enabled;
    for (int i = 0; i < c_previewElementTypeCount; ++i) {
      const auto type = static_cast<PreviewElementType>(i);
      if (mask & (1 << i)) {
        enabled << QLatin1String(previewTypeName(type));
      } else if (m_typeEnabled[i]) {
        // Configured on, but nothing can render it.
        enabled << (QLatin1String(previewTypeName(type)) + QLatin1String("(unclaimed)"));
      }
    }

    qCDebug(previewHostLog) << "enabled type mask" << Qt::hex << mask << Qt::dec << "-"
                            << (enabled.isEmpty() ? QStringLiteral("nothing")
                                                  : enabled.join(QLatin1String(", ")));
  }
}

// ---------------------------------------------------------------------------
// Enablement
// ---------------------------------------------------------------------------

void InteractivePreviewHost::setEnabled(bool p_enabled) {
  if (m_enabled == p_enabled) {
    return;
  }

  m_enabled = p_enabled;
  if (!p_enabled) {
    invalidateTableCellPreviews(PreviewData::ImageLink);
    invalidateTableCellPreviews(PreviewData::MathBlock);
  }
  scheduleTableCellPreviewRefresh();
  publishEnabledTypeMask();
  // Enabling widens the mask the highlighter builds for; disabling only ever
  // removes items, which the replay of m_lastPreviews does on its own.
  reconcileLater(p_enabled);
}

void InteractivePreviewHost::setTypeEnabled(PreviewElementType p_type, bool p_enabled) {
  const int idx = typeIndex(p_type);
  if (m_typeEnabled[idx] == p_enabled) {
    return;
  }

  m_typeEnabled[idx] = p_enabled;
  if (!p_enabled && (p_type == PreviewElementType::Image || p_type == PreviewElementType::Math)) {
    invalidateTableCellPreviews(p_type == PreviewElementType::Image ? PreviewData::ImageLink
                                                                    : PreviewData::MathBlock);
  }
  scheduleTableCellPreviewRefresh();
  publishEnabledTypeMask();
  reconcileLater(p_enabled);
}

bool InteractivePreviewHost::isTypeEnabled(PreviewElementType p_type) const {
  return m_typeEnabled[typeIndex(p_type)];
}

// ---------------------------------------------------------------------------
// Reconciliation
// ---------------------------------------------------------------------------

void InteractivePreviewHost::flushDirtySheets() {
  // Identities are allocated monotonically and never reused, and a flush is
  // reentrant - it applies a document edit and calls schedulePublish() - so
  // every item is re-resolved by id rather than held across the call.
  const auto ids = m_items.keys();
  for (quint64 id : ids) {
    auto it = m_items.find(id);
    if (it == m_items.end()) {
      continue;
    }

    QPointer<TablePreviewWidget> sheet =
        qobject_cast<TablePreviewWidget *>(it.value().m_widget.data());
    if (sheet) {
      const auto outcome = sheet->flushNow();
      // A rebuild does not start while blocked, so this flush always runs on a
      // clean stack and can never be postponed. See removeItem().
      Q_ASSERT(outcome != TablePreviewWidget::FlushOutcome::Deferred);
      Q_UNUSED(outcome);
    }
  }
}

void InteractivePreviewHost::rebuildAll() {
  if (isBlocked()) {
    // Before flushDirtySheets() and before m_carriedItems is populated: a
    // flush which is postponed leaves the anchors describing pre-flush source,
    // and snapshotting those is exactly what the comment below warns against.
    // This is also what makes removeItem()'s mandatory flush structurally
    // unable to be answered with Deferred - a rebuild never starts blocked.
    m_reconcilePending = true;
    scheduleOwedWork();
    qCDebug(previewHostLog) << "postponed the rebuild - the host is blocked";
    return;
  }

  // A rebuild which actually starts. A postponed one deliberately does not
  // count: the counter measures teardown/rebuild work performed, and the
  // re-armed delivery counts itself.
  ++m_rebuildAlls;

  // Consumed here, so a reason raised DURING this rebuild (a factory
  // registering from inside a callback) is owed to the next one rather than
  // being swallowed by this one.
  const bool mayWiden = m_reconcileMayWiden;
  m_reconcileMayWiden = false;

  // A sheet with a pending write-back applies a document edit when it is
  // flushed, and insertText() over the anchored range collapses that anchor -
  // including the copy carried below, because a QTextCursor copy shares one
  // registered private with the original. Flushing first is what makes the
  // anchors snapshotted here the retargeted ones; without it the rebuild would
  // see a collapsed range and drop the element to the painted path.
  flushDirtySheets();

  // Carry the live state across the rebuild: m_lastPreviews holds the
  // positions of parse generation m_revision, which the document may have
  // moved since, whereas the anchors have been tracking every edit. An
  // accepted replacement may also have rebased the bound snapshot, which the
  // replayed generation snapshot no longer describes.
  //
  // Key on the generation snapshot, since that is what the replay hands to
  // createItem().
  m_carriedItems.clear();
  for (auto it = m_items.constBegin(); it != m_items.constEnd(); ++it) {
    const auto &item = it.value();
    const auto &key = item.m_generationPreview ? item.m_generationPreview : item.m_preview;
    if (!key) {
      continue;
    }

    CarriedItem carried;
    carried.m_anchor = item.m_anchor;
    carried.m_foldState = item.m_foldState;
    // Only a rebased snapshot is worth carrying; otherwise the replay already
    // hands back the very same object.
    if (item.m_preview && item.m_preview != key) {
      carried.m_bound = item.m_preview;
    }

    m_carriedItems.insert(key.data(), carried);
  }

  removeAllItems();
  updatePreviews(m_revision, m_lastPreviews);
  m_carriedItems.clear();

  // The enabled type mask may have GROWN, in which case the replayed
  // generation has no snapshots for the newly enabled types and only the
  // highlighter can produce them. It re-emits synchronously when its result is
  // already current, so this is not free: on a document with hundreds of
  // previews it is a full snapshot rebuild and republication.
  //
  // A NARROWING change - a type disabled, a factory unregistered - needs none
  // of that. m_lastPreviews still holds every snapshot those items were built
  // from, the replay above has already applied the new mask while filtering
  // candidates, and the items of the removed type are simply gone.
  if (!mayWiden) {
    qCDebug(previewHostLog) << "rebuild replayed" << m_lastPreviews.size()
                            << "cached snapshot(s); no reparse - the mask only narrowed";
    return;
  }

  if (auto highlighter = m_editor ? m_editor->getHighlighter() : nullptr) {
    highlighter->updateHighlight();
  }
}

void InteractivePreviewHost::reconcileLater(bool p_mayWiden) {
  m_reconcilePending = true;
  // OR, never assignment: a narrowing reason must not cancel a widening one
  // that is already owed and has not been delivered yet.
  m_reconcileMayWiden = m_reconcileMayWiden || p_mayWiden;
  scheduleOwedWork();
}

void InteractivePreviewHost::scheduleFoldRefresh() {
  m_foldRefreshPending = true;
  scheduleOwedWork();
}

void InteractivePreviewHost::capturePreviewData(PreviewData::Source p_source,
                                                const QVector<QTextBlock> &p_blocks) {
  if (p_source != PreviewData::ImageLink && p_source != PreviewData::MathBlock) {
    return;
  }
  const auto type =
      p_source == PreviewData::ImageLink ? PreviewElementType::Image : PreviewElementType::Math;
  if (!m_enabled || !isTypeEnabled(type)) {
    invalidateTableCellPreviews(p_source);
    return;
  }
  QVector<CapturedPreviewBlock> captured;
  captured.reserve(p_blocks.size());
  for (const auto &block : p_blocks) {
    if (!block.isValid() || block.document() != m_doc) {
      continue;
    }
    const auto data = BlockPreviewData::get(block);
    if (!data) {
      continue;
    }
    CapturedPreviewBlock entry;
    entry.m_block = block;
    entry.m_revision = block.revision();
    entry.m_text = block.text();
    for (const auto preview : data->getPreviewData()) {
      if (!preview || preview->source() != p_source) {
        continue;
      }
      const auto image = preview->getImageData();
      if (!image || image->m_startPos < 0 || image->m_endPos <= image->m_startPos ||
          image->m_endPos > entry.m_text.size()) {
        continue;
      }
      const auto pixmap = m_editor->findImageFromDocumentResourceMgr(image->m_imageName);
      if (!pixmap || pixmap->isNull() || image->m_imageSize.width() <= 0 ||
          image->m_imageSize.height() <= 0) {
        continue;
      }
      CapturedPreviewImage record;
      record.m_data = *image;
      record.m_sourceText =
          entry.m_text.mid(image->m_startPos, image->m_endPos - image->m_startPos);
      record.m_image = *pixmap;
      entry.m_images.append(std::move(record));
    }
    if (!entry.m_images.isEmpty()) {
      captured.append(std::move(entry));
    }
  }
  if (captured.isEmpty()) {
    invalidateTableCellPreviews(p_source);
    return;
  }
  ++m_capturedPreviewGenerations[p_source];
  m_emptyPreviewPublication[p_source] = false;
  m_capturedPreviews[p_source] = std::move(captured);
  scheduleTableCellPreviewRefresh();
}

void InteractivePreviewHost::invalidateTableCellPreviews(PreviewData::Source p_source) {
  ++m_capturedPreviewGenerations[p_source];
  m_capturedPreviews[p_source].clear();
  m_emptyPreviewPublication[p_source] = true;
  // A later publication can arrive before the host drains, including during a
  // source edit or IME transaction. Invalidate copies now without touching the
  // sheet document: the clear edge must survive coalescing with that publication.
  for (const auto &item : m_items) {
    if (auto widget = qobject_cast<TablePreviewWidget *>(item.m_widget.data())) {
      widget->invalidateInlinePreviews(p_source);
    }
  }
  scheduleTableCellPreviewRefresh();
}

void InteractivePreviewHost::scheduleTableCellPreviewRefresh() {
  m_tableCellPreviewsPending = true;
  scheduleOwedWork();
}

void InteractivePreviewHost::refreshTableCellPreviews() {
  if (isBlocked()) {
    scheduleTableCellPreviewRefresh();
    return;
  }

  // Snapshot identities, not iterators: applying a sheet's geometry can call
  // back into the host. Off-screen bound items are never realized by this pass.
  const auto identities = m_items.keys();
  for (quint64 identity : identities) {
    QPointer<TablePreviewWidget> widget;
    QSharedPointer<const TablePreview> table;
    QTextCursor anchor;
    {
      const auto it = m_items.constFind(identity);
      if (it == m_items.constEnd() || !it->m_preview ||
          it->m_preview->type() != PreviewElementType::Table) {
        continue;
      }
      widget = qobject_cast<TablePreviewWidget *>(it->m_widget.data());
      if (!widget) {
        continue;
      }
      table = it->m_preview.staticCast<const TablePreview>();
      anchor = it->m_anchor;
    }

    QVector<TableCellInlinePreview> records[PreviewData::MaxSource];
    quint64 publicationGenerations[PreviewData::MaxSource] = {};
    for (auto source : {PreviewData::ImageLink, PreviewData::MathBlock}) {
      publicationGenerations[source] = m_capturedPreviewGenerations[source];
    }
    bool sourceCurrent = table->syntax() == PreviewTableSyntax::Markdown &&
                         previewSourceText(m_doc, anchor.selectionStart(), anchor.selectionEnd()) ==
                             table->sourceMarkdown();
    bool stale[PreviewData::MaxSource] = {false, false, false};
    if (sourceCurrent) {
      const auto header = m_doc->findBlock(anchor.selectionStart());
      for (int row = 0; row < table->rowCount(); ++row) {
        const auto block = m_doc->findBlockByNumber(header.blockNumber() + row + (row > 0 ? 1 : 0));
        QString prefix;
        QVector<QString> cells;
        QVector<int> offsets;
        if (!block.isValid() || !md::splitTableRow(block.text(), prefix, cells, &offsets) ||
            row >= table->cells().size() || row >= table->rowPrefixes().size() ||
            prefix != table->rowPrefixes()[row] || cells != table->cells()[row]) {
          sourceCurrent = false;
          break;
        }
        for (auto source : {PreviewData::ImageLink, PreviewData::MathBlock}) {
          for (const auto &published : m_capturedPreviews[source]) {
            if (published.m_block != block) {
              continue;
            }
            if (block.revision() != published.m_revision || block.text() != published.m_text) {
              stale[source] = true;
              continue;
            }
            for (const auto &image : published.m_images) {
              const auto &data = image.m_data;
              if (published.m_text.mid(data.m_startPos, data.m_endPos - data.m_startPos) !=
                  image.m_sourceText) {
                continue;
              }
              for (int column = 0; column < cells.size(); ++column) {
                if (data.m_startPos < offsets[column] ||
                    data.m_endPos > offsets[column] + cells[column].size()) {
                  continue;
                }
                TableCellInlinePreview record;
                record.m_row = row;
                record.m_column = column;
                record.m_start = data.m_startPos - offsets[column];
                record.m_end = data.m_endPos - offsets[column];
                record.m_sourceCell = cells[column];
                record.m_elementSource = image.m_sourceText;
                record.m_source = source;
                record.m_image = image.m_image;
                record.m_logicalSize = data.m_imageSize;
                record.m_backgroundColor = data.m_backgroundColor;
                records[source].append(std::move(record));
                break;
              }
            }
          }
        }
      }
    }

    BlockGuard guard(this, BlockGuard::Reason::FactoryCallback);
    for (auto source : {PreviewData::ImageLink, PreviewData::MathBlock}) {
      if (!widget) {
        break;
      }
      // Applying the previous source can deliver callbacks which clear or
      // replace either publication. Never replay the pre-callback copies after
      // that clear edge has been consumed by the widget.
      if (publicationGenerations[source] != m_capturedPreviewGenerations[source]) {
        scheduleTableCellPreviewRefresh();
        continue;
      }
      const auto type =
          source == PreviewData::ImageLink ? PreviewElementType::Image : PreviewElementType::Math;
      if (!m_enabled || !isTypeEnabled(type) || m_emptyPreviewPublication[source] ||
          table->syntax() != PreviewTableSyntax::Markdown) {
        widget->setInlinePreviews(source, {});
      } else if (sourceCurrent && !stale[source]) {
        widget->setInlinePreviews(source, records[source]);
      } else {
        // Dirty source/snapshot or publication: keep only already-bound, still
        // valid constructs. Never apply offsets from another text generation.
        widget->revalidateInlinePreviews();
      }
    }
  }
}

void InteractivePreviewHost::scheduleOwedWork() {
  if (m_owedWorkScheduled || m_drainingOwedWork) {
    // Exactly one delivery is armed at a time, and a running drain arms its
    // own follow-up once it has finished its ordered pass.
    return;
  }

  if (!m_replacementRetryPending && !m_hasDeferredGeneration && !m_reconcilePending &&
      !m_tableCellPreviewsPending && !m_publishPending && !m_geometrySyncPending &&
      !m_scrollApplyPending && !m_realizationCompensationPending && !m_foldRefreshPending &&
      !m_cursorLineSyncPending) {
    return;
  }

  // Never arm a bare zero timer while blocked: a widget callback may run a
  // real nested event loop, which would keep delivering each newly armed timer
  // while the block is held by a stack frame that loop is holding open. There
  // are exactly two unblock edges - the outermost BlockGuard and the layout's
  // becameIdle() - and both come back here.
  if (isBlocked()) {
    if (m_layout && m_layout->isBusy()) {
      m_layout->requestIdleNotification();
    }

    return;
  }

  m_owedWorkScheduled = true;
  QTimer::singleShot(0, this, [this]() {
    m_owedWorkScheduled = false;
    drainOwedWork();
  });
}

void InteractivePreviewHost::drainOwedWork() {
  if (isBlocked()) {
    // Delivered from inside a nested event loop a callback opened. An unblock
    // hook re-arms it; running here would mutate the document mid-pass.
    scheduleOwedWork();
    return;
  }

  setProperty(c_owedWorkDrainCountProperty, ++m_owedWorkDrainCount);

  {
    QScopedValueRollback<bool> guard(m_drainingOwedWork, true);
    runOwedWorkSteps();
  }

  // Every settled point publishes the counters, not just publish() and the
  // placement pass. Realization happens in the drain and would otherwise not
  // reach the properties until the next publication, so an observer reading
  // them from a settled event loop would see a stale window.
  publishCounters();

  // Whatever a step re-owed, or declined because a pass was running, gets its
  // own delivery - one, not one per owed item.
  scheduleOwedWork();
}

// The highest ranking category which is currently owed *and* runnable, or
// OwedWork::None. A category gated on m_reconciling does not count while a
// reconciliation pass is running: it cannot be run, so it must not hold the
// steps below it back either.
InteractivePreviewHost::OwedWork InteractivePreviewHost::highestOwedWork() const {
  if (m_replacementRetryPending) {
    return OwedWork::ReplacementRetry;
  }

  if (m_hasDeferredGeneration && !m_reconciling) {
    return OwedWork::DeferredGeneration;
  }

  if (m_reconcilePending && !m_reconciling) {
    return OwedWork::Reconcile;
  }

  if (m_tableCellPreviewsPending) {
    return OwedWork::TableCellPreviews;
  }

  if (m_publishPending) {
    return OwedWork::Publish;
  }

  if (m_geometrySyncPending) {
    return OwedWork::GeometrySync;
  }

  if (m_scrollApplyPending) {
    return OwedWork::ScrollApply;
  }

  if (m_realizationCompensationPending) {
    return OwedWork::RealizationCompensation;
  }

  if (m_foldRefreshPending && !m_reconciling) {
    return OwedWork::FoldRefresh;
  }

  if (m_cursorLineSyncPending) {
    return OwedWork::CursorLineSync;
  }

  return OwedWork::None;
}

// Whether the drain must stop before the step ranking at @p_step.
//
// Every step calls into code which can owe new work, and a step which raised
// something ranking above what is about to run has invalidated the rest of
// this scan: the ordering below is load-bearing, so the drain stops and the
// single follow-up delivery restarts it at the new highest debt. Stopping
// rather than looping in place is deliberate - a step which merely re-owes
// itself would otherwise spin synchronously.
bool InteractivePreviewHost::stopOwedWorkBefore(OwedWork p_step) const {
  if (isBlocked()) {
    return true;
  }

  return highestOwedWork() < p_step;
}

// The order is load-bearing: a replacement must settle before the reconcile
// which would remove its item, and the item set must settle before geometry
// and folding observe it.
void InteractivePreviewHost::runOwedWorkSteps() {
  if (m_replacementRetryPending) {
    m_replacementRetryPending = false;
    retryDeferredReplacements();
  }

  if (stopOwedWorkBefore(OwedWork::DeferredGeneration)) {
    return;
  }

  if (m_hasDeferredGeneration && !m_reconciling) {
    replayDeferredGeneration();
  }

  if (stopOwedWorkBefore(OwedWork::Reconcile)) {
    return;
  }

  if (m_reconcilePending && !m_reconciling) {
    m_reconcilePending = false;
    setProperty(c_reconcileDeliveryCountProperty, ++m_reconcileDeliveryCount);
    // A factory set change may make a different factory win, so rebuild.
    rebuildAll();
  }

  if (stopOwedWorkBefore(OwedWork::TableCellPreviews)) {
    return;
  }
  if (m_tableCellPreviewsPending) {
    m_tableCellPreviewsPending = false;
    refreshTableCellPreviews();
  }

  if (stopOwedWorkBefore(OwedWork::Publish)) {
    return;
  }

  if (m_publishPending) {
    publish();
  }

  if (stopOwedWorkBefore(OwedWork::GeometrySync)) {
    return;
  }

  if (m_geometrySyncPending) {
    // The wrappers own the flag bookkeeping - a full sync subsuming a pending
    // scroll apply, in particular. Their blocked check is a no-op here.
    syncWidgetGeometry();
  }

  if (stopOwedWorkBefore(OwedWork::ScrollApply)) {
    return;
  }

  if (m_scrollApplyPending) {
    applyScrollOffset();
  }

  if (stopOwedWorkBefore(OwedWork::RealizationCompensation)) {
    return;
  }

  if (m_realizationCompensationPending) {
    applyRealizationScrollCompensation();
  }

  if (stopOwedWorkBefore(OwedWork::FoldRefresh)) {
    return;
  }

  if (m_foldRefreshPending && !m_reconciling) {
    m_foldRefreshPending = false;
    setProperty(c_foldRefreshCountProperty, ++m_foldRefreshCount);
    if (m_editor) {
      m_editor->applyPreviewFolding();
    }
  }

  if (stopOwedWorkBefore(OwedWork::CursorLineSync)) {
    return;
  }

  if (m_cursorLineSyncPending) {
    m_cursorLineSyncPending = false;
    syncCursorLineToItem(m_cursorLineSyncId);
  }
}

void InteractivePreviewHost::replayDeferredGeneration() {
  Q_ASSERT(m_hasDeferredGeneration);

  // Newer than what the items hold, so it wins. The replay does its own
  // publish.
  m_hasDeferredGeneration = false;
  const quint64 revision = m_deferredRevision;
  const auto previews = m_deferredPreviews;
  m_deferredPreviews.clear();
  updatePreviews(revision, previews);
}

void InteractivePreviewHost::dropDeferredGeneration() {
  if (!m_hasDeferredGeneration) {
    return;
  }

  qCDebug(previewHostLog) << "dropped the stashed revision" << m_deferredRevision
                          << "- it describes source the document no longer holds";
  m_hasDeferredGeneration = false;
  m_deferredPreviews.clear();
}

void InteractivePreviewHost::retryDeferredReplacements() {
  const auto identities = m_deferredReplacements.keys();
  for (quint64 id : identities) {
    // Re-resolved on every iteration: a flush is reentrant and can tear items
    // down, and it can add entries here again.
    const auto attempt = m_deferredReplacements.constFind(id);
    if (attempt == m_deferredReplacements.constEnd()) {
      continue;
    }

    const auto it = m_items.constFind(id);
    QPointer<TablePreviewWidget> sheet =
        it == m_items.constEnd() ? nullptr
                                 : qobject_cast<TablePreviewWidget *>(it.value().m_widget.data());
    if (!sheet) {
      // Gone, or owned by an application-defined widget. A third-party
      // request is deliberately not replayed here: that would deliver two
      // completions for one logical request. The widget owns its own retry.
      m_deferredReplacements.remove(id);
      continue;
    }

    if (attempt.value() >= c_replacementRetryBudget) {
      qCWarning(previewReplaceLog)
          << "gave up retrying the postponed replacement of identity" << id << "after"
          << c_replacementRetryBudget << "attempts - the sheet keeps its edit and its debounce";
      // Only the host's retry bookkeeping is dropped: never the item, never
      // its authority, never its debounce.
      m_deferredReplacements.remove(id);
      continue;
    }

    m_deferredReplacements.insert(id, attempt.value() + 1);

    const auto outcome = sheet->flushNow();
    if (outcome == TablePreviewWidget::FlushOutcome::Deferred) {
      // Still not applicable. The entry stays, with the attempt spent.
      m_replacementRetryPending = true;
    } else {
      m_deferredReplacements.remove(id);
    }

    // Every block is stack-scoped RAII and this runs at depth 0, so a block
    // entered by the flush is unwound before it returns. Asserting it rather
    // than branching on it keeps a future non-RAII block from silently taking
    // an untested path.
    Q_ASSERT(!isBlocked());
  }
}

QVector<PreviewedRange> InteractivePreviewHost::previewedRanges() const {
  QVector<PreviewedRange> ranges;
  if (!m_doc) {
    return ranges;
  }

  const int limit = m_doc->characterCount() - 1;
  ranges.reserve(m_items.size());
  for (auto it = m_items.constBegin(); it != m_items.constEnd(); ++it) {
    const auto &item = it.value();
    // A valid snapshot and a live anchor, NOT a widget. Folding is driven from
    // these ranges (VMarkdownEditor::applyPreviewFolding), so requiring a
    // widget would silently stop every unrealized table from auto-folding its
    // source - and an unrealized table is the common case in a large file.
    if (!item.m_preview) {
      continue;
    }

    // A destructive edit over the source collapses the anchor, and the stale
    // item survives until the next parse removes it. Reporting an unvalidated
    // conversion of that would describe a range which is not there.
    if (item.m_anchor.isNull()) {
      continue;
    }

    const int start = item.m_anchor.selectionStart();
    const int end = item.m_anchor.selectionEnd();
    if (start < 0 || end <= start || end > limit) {
      continue;
    }

    const QTextBlock firstBlock = m_doc->findBlock(start);
    // The anchor spans [start, end), so the last character of the source is at
    // end - 1.
    const QTextBlock lastBlock = m_doc->findBlock(end - 1);
    if (!firstBlock.isValid() || !lastBlock.isValid() ||
        lastBlock.blockNumber() < firstBlock.blockNumber()) {
      continue;
    }

    PreviewedRange range;
    range.m_identity = item.m_id;
    range.m_startBlock = firstBlock.blockNumber();
    range.m_endBlock = lastBlock.blockNumber();
    range.m_type = item.m_preview->type();
    range.m_foldState = item.m_foldState;
    ranges.append(range);
  }

  return ranges;
}

PreviewWidget *InteractivePreviewHost::visiblePreviewWidget(quint64 p_identity,
                                                            QRect &p_rect) const {
  auto *vp = viewport();
  if (!m_enabled || isBlocked() || !m_doc || !vp || !vp->isVisible() || vp->rect().isEmpty() ||
      !m_placedIds.contains(p_identity)) {
    return nullptr;
  }

  const auto it = m_items.constFind(p_identity);
  if (it == m_items.constEnd()) {
    return nullptr;
  }
  const auto &item = it.value();
  auto *widget = item.m_widget.data();
  if (!item.m_preview || !widget || !isTypeEnabled(item.m_preview->type()) ||
      item.m_anchor.isNull() || widget->parentWidget() != vp || !widget->isVisible()) {
    return nullptr;
  }

  // Match previewedRanges()'s live-anchor checks. Source blocks may be folded:
  // the realized widget's visibility, not its source visibility, is decisive.
  const int start = item.m_anchor.selectionStart();
  const int end = item.m_anchor.selectionEnd();
  if (start < 0 || end <= start || end > m_doc->characterCount() - 1) {
    return nullptr;
  }
  const QTextBlock firstBlock = m_doc->findBlock(start);
  const QTextBlock lastBlock = m_doc->findBlock(end - 1);
  if (!firstBlock.isValid() || !lastBlock.isValid() ||
      lastBlock.blockNumber() < firstBlock.blockNumber()) {
    return nullptr;
  }

  p_rect = widget->geometry().intersected(vp->rect());
  return p_rect.isEmpty() ? nullptr : widget;
}

QVector<PreviewWidgetLocation> InteractivePreviewHost::getVisiblePreviewWidgetLocations() const {
  QVector<PreviewWidgetLocation> locations;
  auto *vp = viewport();
  if (!m_enabled || isBlocked() || !m_doc || !vp || !vp->isVisible() || vp->rect().isEmpty()) {
    return locations;
  }
  locations.reserve(m_placedIds.size());
  for (quint64 id : m_placedIds) {
    QRect rect;
    if (visiblePreviewWidget(id, rect)) {
      locations.append({id, rect});
    }
  }
  std::sort(locations.begin(), locations.end(),
            [](const PreviewWidgetLocation &p_left, const PreviewWidgetLocation &p_right) {
              if (p_left.m_rect.top() != p_right.m_rect.top()) {
                return p_left.m_rect.top() < p_right.m_rect.top();
              }
              if (p_left.m_rect.left() != p_right.m_rect.left()) {
                return p_left.m_rect.left() < p_right.m_rect.left();
              }
              return p_left.m_identity < p_right.m_identity;
            });
  return locations;
}

bool InteractivePreviewHost::focusPreviewWidget(quint64 p_identity) {
  QRect rect;
  const QPointer<PreviewWidget> widget = visiblePreviewWidget(p_identity, rect);
  if (!widget) {
    return false;
  }

  // Focus events are application callbacks. They may destroy either the widget
  // or this host, or replace the item, so retain no hash iterator across them.
  const QPointer<InteractivePreviewHost> self(this);
  if (auto *table = qobject_cast<TablePreviewWidget *>(widget.data())) {
    table->focusSheet();
  } else {
    widget->setFocus(Qt::ShortcutFocusReason);
  }

  if (!self || !widget || self->visiblePreviewWidget(p_identity, rect) != widget.data()) {
    return false;
  }
  auto *focus = QApplication::focusWidget();
  return focus && (focus == widget.data() || widget->isAncestorOf(focus));
}

void InteractivePreviewHost::setPreviewFoldStates(
    const QVector<QPair<quint64, PreviewFoldState>> &p_states) {
  for (const auto &state : p_states) {
    auto it = m_items.find(state.first);
    if (it == m_items.end()) {
      continue;
    }

    it.value().m_foldState = state.second;
  }
}

void InteractivePreviewHost::updatePreviews(
    quint64 p_revision, const QVector<QSharedPointer<const Preview>> &p_previews) {
  if (m_reconciling || isBlocked()) {
    // Re-entered from a nested event loop a widget callback opened, or
    // delivered from inside a layout pass. Stash the newest generation instead
    // of discarding it: nothing else would ever replay it, and every bound
    // snapshot would keep describing superseded source until the next document
    // edit produced another parse.
    //
    // The whole generation is deferred rather than the individual items it
    // would remove: a pass which cannot start is the structural reason
    // removeItem()'s mandatory flush is never answered with Deferred, and no
    // item is ever left in m_items in a "queued for removal" state.
    m_deferredRevision = p_revision;
    m_deferredPreviews = p_previews;
    m_hasDeferredGeneration = true;
    // m_hasDeferredGeneration is itself an owed-work item: the drain replays
    // it. Deliberately not m_reconcilePending, which means "a rebuild is
    // owed" - a deferred parse generation does not need every widget torn
    // down and recreated.
    scheduleOwedWork();
    qCDebug(previewHostLog) << "deferred revision" << p_revision << "-" << p_previews.size()
                            << "snapshot(s) delivered during a running pass";
    return;
  }

  m_reconciling = true;

  m_revision = p_revision;
  m_lastPreviews = p_previews;

  QVector<QSharedPointer<const Preview>> candidates;
  if (m_enabled) {
    candidates.reserve(p_previews.size());
    for (const auto &preview : p_previews) {
      if (preview && isTypeEnabled(preview->type())) {
        candidates.append(preview);
      }
    }
  }

  QSet<quint64> used;
  QVector<QPair<quint64, QSharedPointer<const Preview>>> matched;
  QVector<QSharedPointer<const Preview>> fresh;
  rebuildAnchorIndex();
  for (const auto &preview : candidates) {
    const quint64 id = findIdentity(preview, used);
    if (id) {
      used.insert(id);
      matched.append(qMakePair(id, preview));
    } else {
      fresh.append(preview);
    }
  }
  // Nothing below keeps the anchors still, so the index must not outlive the
  // matching loop.
  m_anchorIndex.clear();

  const auto existing = m_items.keys();
  int removed = 0;
  for (quint64 id : existing) {
    if (!used.contains(id)) {
      removeItem(id);
      ++removed;
    }
  }

  qCDebug(previewHostLog) << "reconcile revision" << p_revision << "-" << p_previews.size()
                          << "snapshot(s)," << candidates.size() << "enabled," << matched.size()
                          << "matched," << fresh.size() << "new," << removed << "removed (enabled"
                          << m_enabled << ")";

  for (const auto &pair : matched) {
    updateItem(pair.first, pair.second);
  }

  for (const auto &preview : fresh) {
    createItem(preview);
  }

  m_reconciling = false;
  scheduleTableCellPreviewRefresh();

  // Replay a generation which arrived while this pass was running, unless a
  // postponed replacement outranks it: that replacement mutates the document,
  // which would make the stashed positions stale, and the reconcile the replay
  // performs would reach the flush that replacement still owes.
  if (m_hasDeferredGeneration && !m_replacementRetryPending) {
    replayDeferredGeneration();
    return;
  }

  // A registration or enablement change made during the pass is owed a
  // rebuild, and the owed-work machine declined to arm while m_reconciling was
  // true. The same holds for a fold refresh and for a replay left to the drain.
  scheduleOwedWork();

  qCDebug(previewHostLog) << "reconcile done -" << m_items.size() << "live item(s)";

  publish();
}

void InteractivePreviewHost::rebuildAnchorIndex() {
  m_anchorIndex.clear();
  m_anchorIndex.reserve(m_items.size());
  for (auto it = m_items.constBegin(); it != m_items.constEnd(); ++it) {
    const auto &item = it.value();
    m_anchorIndex[qMakePair(item.m_anchor.selectionStart(), item.m_anchor.selectionEnd())].append(
        item.m_id);
  }
}

quint64 InteractivePreviewHost::findIdentity(const QSharedPointer<const Preview> &p_preview,
                                             const QSet<quint64> &p_used) const {
  // Fast path: the anchor has been tracking every edit since the last
  // generation, so an element which merely moved with the text still reports
  // exactly its anchor's range. That is the overwhelmingly common case, and
  // resolving it by scanning every live item is what makes this quadratic.
  const auto exact = m_anchorIndex.constFind(qMakePair(p_preview->startPos(), p_preview->endPos()));
  if (exact != m_anchorIndex.constEnd()) {
    for (quint64 id : exact.value()) {
      if (p_used.contains(id)) {
        continue;
      }

      const auto item = m_items.constFind(id);
      // A type change never retains an identity.
      if (item == m_items.constEnd() || !item.value().m_preview ||
          item.value().m_preview->type() != p_preview->type()) {
        continue;
      }

      return id;
    }
  }

  // Counted before the scan, not on a successful match: the cost being
  // measured is the O(N) walk itself, which is paid whether or not it finds
  // anything.
  ++m_identityFallbackHits;

  quint64 best = 0;
  int bestOverlap = 0;
  int bestDistance = INT_MAX;
  bool ambiguous = false;

  for (auto it = m_items.constBegin(); it != m_items.constEnd(); ++it) {
    const auto &item = it.value();
    if (p_used.contains(item.m_id)) {
      continue;
    }

    // A type change never retains an identity.
    if (!item.m_preview || item.m_preview->type() != p_preview->type()) {
      continue;
    }

    const int start = item.m_anchor.selectionStart();
    const int end = item.m_anchor.selectionEnd();
    if (start == p_preview->startPos() && end == p_preview->endPos()) {
      return item.m_id;
    }

    const int overlap = qMin(end, p_preview->endPos()) - qMax(start, p_preview->startPos());
    if (overlap <= 0) {
      continue;
    }

    const int distance = qAbs(start - p_preview->startPos());
    if (overlap > bestOverlap) {
      bestOverlap = overlap;
      bestDistance = distance;
      best = item.m_id;
      ambiguous = false;
    } else if (overlap == bestOverlap) {
      if (distance < bestDistance) {
        bestDistance = distance;
        best = item.m_id;
        ambiguous = false;
      } else if (distance == bestDistance) {
        ambiguous = true;
      }
    }
  }

  // Allocate a new identity on ambiguous overlap instead of guessing.
  return ambiguous ? 0 : best;
}

QTextCursor InteractivePreviewHost::makeAnchor(int p_startPos, int p_endPos) const {
  // rebuildAll() replays a parse generation whose positions the document may
  // have outgrown since; every sibling consumer bound-checks, and setPosition()
  // would otherwise warn and leave a collapsed cursor behind, which the rest of
  // the host would treat as a live source range.
  const int limit = m_doc ? m_doc->characterCount() - 1 : -1;
  if (p_startPos < 0 || p_endPos <= p_startPos || p_endPos > limit) {
    return QTextCursor();
  }

  QTextCursor cursor(m_doc);
  cursor.setPosition(p_startPos);
  cursor.setPosition(p_endPos, QTextCursor::KeepAnchor);
  return cursor;
}

PreviewWidget *
InteractivePreviewHost::createWidgetFor(const QSharedPointer<const Preview> &p_preview,
                                        PreviewWidgetContext *p_context,
                                        PreviewWidgetFactory **p_usedFactory) {
  *p_usedFactory = nullptr;

  // Iterate over a snapshot: a factory may unregister itself (or a sibling)
  // from inside any of the callbacks below, which mutates m_factories.
  const auto factories = orderedFactories();
  for (const auto &entry : factories) {
    QPointer<PreviewWidgetFactory> factory = entry.m_factory;
    if (factory.isNull() || !isFactoryActive(factory.data())) {
      continue;
    }

    QVector<PreviewElementType> supported;
    {
      BlockGuard guard(this, BlockGuard::Reason::FactoryCallback);
      supported = factory->supportedTypes();
    }

    // The factory may have been deactivated or destroyed by its own callback.
    if (factory.isNull() || !isFactoryActive(factory.data()) ||
        !supported.contains(p_preview->type())) {
      continue;
    }

    QPointer<PreviewWidget> widget;
    {
      BlockGuard guard(this, BlockGuard::Reason::FactoryCallback);
      widget = factory->createWidget(p_context, p_preview, viewport());
    }

    if (widget.isNull()) {
      continue;
    }

    if (factory.isNull() || !isFactoryActive(factory.data())) {
      delete widget.data();
      continue;
    }

    bool widgetSupports = false;
    {
      BlockGuard guard(this, BlockGuard::Reason::FactoryCallback);
      widgetSupports = widget->supportedTypes().contains(p_preview->type());
    }

    if (widget.isNull()) {
      continue;
    }

    if (!widgetSupports || factory.isNull() || !isFactoryActive(factory.data())) {
      delete widget.data();
      continue;
    }

    bool accepted = false;
    {
      BlockGuard guard(this, BlockGuard::Reason::FactoryCallback);
      accepted = widget->setPreview(p_preview);
    }

    if (widget.isNull()) {
      continue;
    }

    if (!accepted || factory.isNull() || !isFactoryActive(factory.data())) {
      delete widget.data();
      continue;
    }

    *p_usedFactory = factory.data();
    return widget.data();
  }

  return nullptr;
}

void InteractivePreviewHost::createItem(const QSharedPointer<const Preview> &p_preview,
                                        PreviewFoldState p_carried) {
  auto *vp = viewport();
  if (!vp) {
    return;
  }

  // Nothing can render this element: leave it to the static painted path
  // instead of allocating a context and walking the factory chain per parse.
  if (!isTypeClaimable(p_preview->type())) {
    qCDebug(previewHostLog) << "no factory supports" << previewTypeName(p_preview->type())
                            << "- leaving it to the painted path";
    return;
  }

  // A rebuild reuses the state which has been tracking the document since the
  // parse generation: the widget must be bound to the source the anchor
  // actually spans, not to the superseded generation snapshot.
  //
  // Presence in m_carriedItems is meaningful in itself. A carried entry whose
  // cursor has collapsed means the source this item tracked was deleted; that
  // is not the same as having no carried state. Falling back to the replayed
  // generation's coordinates there would re-anchor the widget onto whatever
  // text now occupies those positions, which after a mid-document deletion can
  // still be perfectly in bounds.
  //
  // Both are resolved before the context and the widget are allocated, so
  // declining strands nothing.
  QSharedPointer<const Preview> bound = p_preview;
  QTextCursor anchor;
  bool carriedAnchor = false;
  bool carriedBinding = false;
  // A rebuild of the same logical element must not re-decide its initial fold
  // state. A carried map entry wins over the parameter; the two are
  // operationally disjoint, because m_carriedItems is only populated by
  // rebuildAll(), which removes every item before replaying.
  PreviewFoldState foldState = p_carried;

  const auto carried = m_carriedItems.constFind(p_preview.data());
  if (carried != m_carriedItems.constEnd()) {
    if (carried.value().m_bound) {
      bound = carried.value().m_bound;
      carriedBinding = true;
    }

    foldState = carried.value().m_foldState;

    anchor = carried.value().m_anchor;
    if (anchor.isNull() || anchor.selectionEnd() <= anchor.selectionStart()) {
      qCDebug(previewHostLog) << "the source carried across the rebuild is gone - leaving"
                              << previewTypeName(p_preview->type()) << "to the painted path";
      return;
    }
    carriedAnchor = true;
  } else {
    anchor = makeAnchor(p_preview->startPos(), p_preview->endPos());
    if (anchor.isNull()) {
      qCDebug(previewHostLog) << "no resolvable range for" << previewTypeName(p_preview->type())
                              << "at [" << p_preview->startPos() << "," << p_preview->endPos()
                              << ") - leaving it to the painted path";
      return;
    }
  }

  const quint64 id = m_nextIdentity++;

  auto context = new PreviewWidgetContext(id, this);
  context->setPreview(bound);
  connect(context, &PreviewWidgetContext::sourceReplacementRequested, this,
          &InteractivePreviewHost::handleSourceReplacementRequested);
  connect(context, &PreviewWidgetContext::selectedTextHighlightSourceChanged, this,
          [this, id]() { handlePreviewSelectionHighlightChanged(id); });

  ActiveItem item;
  item.m_id = id;
  item.m_preview = bound;
  item.m_generationPreview = p_preview;
  item.m_context = context;
  item.m_anchor = anchor;
  item.m_foldState = foldState;

  // Try to bind WITHOUT building anything. The estimate is what reserves the
  // band, and it is the whole point of the lazy path: a document with hundreds
  // of tables would otherwise construct hundreds of QTextDocuments and
  // QTextTables before the first paint, almost all of them off screen.
  item.m_factory = estimatingFactoryFor(bound->type());
  // The same basis rule publish() will apply, so a freshly bound item is not
  // re-estimated on the very next publication.
  const qreal widthBasis = m_layout ? widthBasisFor(item, m_layout->availableContentWidth()) : -1;
  const QSizeF estimate = estimatedSize(item, widthBasis);
  if (estimate.isValid()) {
    // The anchor and the context were resolved before this point, so the
    // guarded estimator callback above cannot have stranded either.
    item.m_measuredSize = estimate;
    item.m_measuredWidthBasis = widthBasis;
    item.m_measureDirty = false;
    item.m_sizeIsEstimate = true;
    m_items.insert(id, item);

    ++m_previewsBound;

    qCDebug(previewHostLog) << "bound item" << id << previewTypeName(bound->type()) << "at ["
                            << item.m_anchor.selectionStart() << "," << item.m_anchor.selectionEnd()
                            << ") without a widget, estimate" << estimate
                            << (carriedBinding
                                    ? "(rebuilt, carried the rebased source)"
                                    : (carriedAnchor ? "(rebuilt, carried the live anchor)" : ""));
    return;
  }

  // No estimate: this factory wants to be measured properly, so fall back to
  // the eager path this host has always taken.
  PreviewWidgetFactory *usedFactory = nullptr;
  PreviewWidget *widget = createWidgetFor(bound, context, &usedFactory);
  if (!widget) {
    // Nobody claims it: keep the static painted fallback (or source only).
    qCDebug(previewHostLog) << "no factory claimed" << previewTypeName(bound->type()) << "at ["
                            << bound->startPos() << "," << bound->endPos()
                            << ") - keeping the painted fallback";
    delete context;
    return;
  }

  QPointer<PreviewWidget> guarded(widget);
  QPointer<PreviewWidgetFactory> guardedFactory(usedFactory);
  QPointer<PreviewWidgetContext> guardedContext(context);
  {
    BlockGuard guard(this, BlockGuard::Reason::FactoryCallback);
    widget->setParent(vp);
    // Measure and paint with the same font. See applyEditorFont().
    widget->setFont(editorFont());
    widget->hide();
    widget->installEventFilter(this);
  }
  if (!guarded.isNull()) {
    applySelectedTextHighlightToWidget(guarded.data());
  }
  if (guarded.isNull()) {
    delete guardedContext.data();
    return;
  }

  item.m_widget = guarded.data();
  item.m_factory = guardedFactory.data();
  m_items.insert(id, item);

  ++m_previewsBound;
  ++m_widgetsRealized;

  qCDebug(previewHostLog) << "created item" << id << previewTypeName(bound->type()) << "at ["
                          << item.m_anchor.selectionStart() << "," << item.m_anchor.selectionEnd()
                          << ") widget" << guarded->metaObject()->className() << "factory"
                          << (guardedFactory ? guardedFactory->metaObject()->className() : "?")
                          << (carriedBinding
                                  ? "(rebuilt, carried the rebased source)"
                                  : (carriedAnchor ? "(rebuilt, carried the live anchor)" : ""));
}

void InteractivePreviewHost::updateItem(quint64 p_id,
                                        const QSharedPointer<const Preview> &p_preview) {
  auto it = m_items.find(p_id);
  if (it == m_items.end()) {
    return;
  }

  auto &item = it.value();

  // Re-delivery of the very same generation carries no new information, and
  // rebuildAll() forces one through updateHighlight(). Rebinding to it would
  // resurrect the source an accepted replacement already superseded and
  // re-anchor at that generation's stale positions.
  const bool sameGeneration = item.m_generationPreview == p_preview;
  const bool rebased = item.m_preview && item.m_preview != item.m_generationPreview;
  const bool keepBinding = sameGeneration && rebased;

  const auto bound = keepBinding ? item.m_preview : p_preview;

  // Whether the newly bound snapshot renders differently from the one it
  // replaces, which is the ONLY reason a rebind can invalidate the cached
  // preferred size.
  //
  // This matters because a rebind happens for EVERY live element on every
  // parse generation, i.e. on every keystroke anywhere in the note, while a
  // realized table sheet measures by laying its whole QTextDocument out.
  // Before this, typing one character in a paragraph re-laid-out every table
  // on screen.
  //
  // The comparison is previewRenderEquals(), NOT equal source text. A snapshot
  // carries resolved state its own source does not determine - an image's
  // destination comes from a reference definition elsewhere, and a table's
  // cell highlight runs are subject to a document-wide budget that other
  // tables can exhaust - so equal source is not equal rendering. That function
  // answers false for anything it cannot fully account for, which costs a
  // re-measurement rather than risking a band of the wrong height.
  //
  // The other two inputs to a measurement are covered elsewhere: the width
  // basis by publish()'s own comparison, and the font by applyEditorFont().
  // Position is deliberately not an input - an element that merely slid down
  // the document is the same shape.
  const bool contentChanged = !previewRenderEquals(item.m_preview.data(), bound.data());

  // Resolve the new anchor before rebinding anything: a replayed generation
  // can describe a range the document has outgrown, and rebinding first would
  // leave the item quoting the new source over a collapsed range.
  QTextCursor anchor = item.m_anchor;
  if (!keepBinding) {
    anchor = makeAnchor(p_preview->startPos(), p_preview->endPos());
    if (anchor.isNull()) {
      qCDebug(previewHostLog) << "item" << p_id << previewTypeName(p_preview->type())
                              << "has no resolvable range at [" << p_preview->startPos() << ","
                              << p_preview->endPos() << ") - rebuilding it";
      // The rebuild is of the *same* logical element, so its settled fold
      // state is carried across it.
      const PreviewFoldState foldState = item.m_foldState;
      removeItem(p_id);
      createItem(p_preview, foldState);
      return;
    }
  }

  item.m_preview = bound;
  item.m_generationPreview = p_preview;
  item.m_anchor = anchor;

  if (item.m_context) {
    item.m_context->setPreview(bound);
  }

  // An UNREALIZED item has no widget to hand the snapshot to. Rebinding it is
  // just the three assignments above plus a re-estimate, which publish()
  // performs from m_measureDirty. Realizing it here to deliver a setPreview()
  // nobody is looking at would defeat the whole lazy path - and it is safe
  // precisely because an unrealized widget cannot hold an edit, a pending
  // commit or a deferred replacement.
  if (!item.m_widget) {
    if (contentChanged) {
      item.m_measureDirty = true;
    }
    ++m_previewsBound;
    qCDebug(previewHostLog) << "rebound unrealized item" << p_id << previewTypeName(bound->type())
                            << "at [" << item.m_anchor.selectionStart() << ","
                            << item.m_anchor.selectionEnd() << ")";
    return;
  }

  // Update in place to preserve focus and editing state. The widget may
  // destroy itself or its factory from inside the callback, so re-validate
  // everything afterwards.
  QPointer<PreviewWidget> widget = item.m_widget;
  QPointer<PreviewWidgetFactory> factory = item.m_factory;
  bool accepted = false;
  if (!widget.isNull()) {
    BlockGuard guard(this, BlockGuard::Reason::FactoryCallback);
    accepted = widget->setPreview(bound);
  }

  if (accepted && !widget.isNull() && !factory.isNull() && isFactoryActive(factory.data())) {
    // The callback may have torn this item down. Identities are allocated
    // monotonically and never reused, so re-resolving by id is exact.
    it = m_items.find(p_id);
    if (it == m_items.end()) {
      return;
    }

    auto &live = it.value();
    // Only a snapshot which renders differently invalidates the measurement.
    // See contentChanged above.
    if (contentChanged) {
      live.m_measureDirty = true;
    }
    ++m_previewsBound;
    qCDebug(previewHostLog) << "updated item" << p_id << previewTypeName(bound->type())
                            << "in place at [" << live.m_anchor.selectionStart() << ","
                            << live.m_anchor.selectionEnd() << ")"
                            << (keepBinding ? "- kept the rebased binding" : "");
    return;
  }

  // The instance refused the snapshot or vanished: rebuild through the
  // remaining factory chain, falling back to static rendering if none claims.
  qCDebug(previewHostLog) << "item" << p_id << previewTypeName(p_preview->type())
                          << "refused the snapshot or vanished - rebuilding it";
  // Rebuilding the renderer of an existing element is not a new initial
  // decision, so its settled fold state is carried across. Re-resolved by id
  // because the callback above may have torn the item down and a nested
  // refresh may have written a newer state onto it.
  PreviewFoldState foldState = PreviewFoldState::Undecided;
  {
    const auto live = m_items.constFind(p_id);
    if (live != m_items.constEnd()) {
      foldState = live.value().m_foldState;
    }
  }
  removeItem(p_id);
  createItem(p_preview, foldState);
}

void InteractivePreviewHost::removeItem(quint64 p_id) { removeItem(p_id, false); }

void InteractivePreviewHost::removeItem(quint64 p_id, bool p_synchronous) {
  if (m_imageInsertionRequest.m_identity == p_id) {
    cancelImageInsertion(m_imageInsertionRequest.m_id);
  }
  if (m_tableImageEditRequest.m_identity == p_id) {
    cancelTableImageEdit(m_tableImageEditRequest.m_id);
  }
  // A removal flushes the sheet's owed write-back, and that flush is
  // mandatory: it is the last point at which the identity is still
  // authoritative. It may therefore never be answered with Deferred, which is
  // guaranteed structurally - updatePreviews() and rebuildAll() both decline
  // to start a pass while blocked, so every caller reaches here on a clean
  // stack. Destroying the host from inside a layout pass or a widget callback
  // is a programming error, and this is where it is caught.
  Q_ASSERT(!isBlocked());

  auto it = m_items.find(p_id);
  if (it == m_items.end()) {
    return;
  }

  // A sheet may still owe a debounced write-back, and its context, its
  // snapshot and its anchor are only authoritative while the identity is in
  // m_items. Flushing after the erase below would be rejected as an
  // UnknownIdentity and the edit silently lost - and the focus move further
  // down would trigger exactly that flush. So: flush first, then revoke, so a
  // late timeout, the hide, the focus-out and the deferred deletion all become
  // no-ops.
  QPointer<TablePreviewWidget> sheet =
      qobject_cast<TablePreviewWidget *>(it.value().m_widget.data());
  if (sheet) {
    const auto outcome = sheet->flushNow();
    // Mandatory: see the assertion at the top of this function.
    Q_ASSERT(outcome != TablePreviewWidget::FlushOutcome::Deferred);
    Q_UNUSED(outcome);
    if (sheet) {
      sheet->revokeAuthority();
    }

    // The flush applies a document edit and calls schedulePublish(), so it can
    // re-enter this host and tear the very item down. Identities are allocated
    // monotonically and never reused, so re-resolving by id is exact.
    it = m_items.find(p_id);
    if (it == m_items.end()) {
      return;
    }
  }

  ActiveItem item = it.value();
  m_items.erase(it);
  if (p_id == m_externalHighlightOwnerId) {
    clearExternalSelectedTextHighlight();
  }

  // Whether this item owned the focus. Captured BEFORE the status slot is
  // handed back, because handing it back synchronously hides and unparents the
  // mounted widget (StatusIndicator::updateInputModeStatusWidget), and if that
  // widget is a Vi command bar the user is typing in, hiding it emits a focus
  // change - which runs applyFocusDomain() re-entrantly and zeroes
  // m_focusDomainId before this line would have read it.
  //
  // m_focusDomainId is deliberately NOT cleared here either: the focus move
  // below is a real transition and has to be seen as one by applyFocusDomain(),
  // which is where the EDITOR's input mode is told it has the focus again.
  // Zeroing it first would make that transition look like "already there". The
  // identity is dead but harmless - identities are allocated monotonically and
  // never reused, so nothing can match it again.
  const bool ownedFocus = (p_id == m_focusDomainId);

  // The editor's status slot must be handed back BEFORE the widget - and with
  // it the sheet's input mode - is destroyed: publishing is what unparents the
  // mounted status widget, and ViInputMode::~ViInputMode() asserts its status
  // bar is no longer parented. Reached after the erase on purpose, so
  // tableWidgetOf() can no longer resolve this identity and the slot really
  // does come back to the editor.
  if (p_id == m_inputModeStatusOwnerId) {
    publishInputModeStatusWidget(0);
  }

  // Drop it from the placement bookkeeping. A stale entry would be tolerated -
  // both consumers re-resolve through m_items and skip what is gone - but
  // leaving one behind would let the indices grow without bound across a
  // document's worth of edits.
  forgetGeometryOrderEntry(p_id);

  qCDebug(previewHostLog) << "removing item" << p_id
                          << (item.m_preview ? previewTypeName(item.m_preview->type()) : "?")
                          << (p_synchronous ? "(synchronously)" : "(deferred)");

  if (item.m_widget) {
    ++m_widgetsDestroyed;

    // Move focus back to the editor before destroying a focused widget.
    //
    // ownedFocus is checked as well as the widget subtree, because a sheet's
    // published Vi command bar is deliberately NOT a descendant of the preview
    // - it is mounted in the editor's status slot - so the subtree test alone
    // would leave the focus on a bar whose mode is about to be destroyed. It
    // is a snapshot taken before that bar was unmounted; see above.
    QWidget *focus = QApplication::focusWidget();
    const bool focusInside =
        focus && (focus == item.m_widget.data() || item.m_widget->isAncestorOf(focus));
    if (m_textEdit && (focusInside || ownedFocus) && !m_textEdit->hasFocus()) {
      m_textEdit->setFocus();
    }

    item.m_widget->hide();
  }

  if (p_synchronous) {
    // Destroy the widget before its context so a widget destructor can still
    // reach the context.
    delete item.m_widget.data();
    delete item.m_context.data();
    return;
  }

  if (item.m_widget) {
    item.m_widget->setParent(nullptr);
    item.m_widget->deleteLater();
  }

  if (item.m_context) {
    item.m_context->deleteLater();
  }

  // Remember the pair: if the editor goes away before the deferred deletion is
  // delivered, the destructor must still tear it down.
  if (!item.m_widget.isNull() || !item.m_context.isNull()) {
    PendingDeletion pending;
    pending.m_widget = item.m_widget;
    pending.m_context = item.m_context;
    m_pendingDeletions.append(pending);
  }

  prunePendingDeletions();
}

void InteractivePreviewHost::prunePendingDeletions() {
  for (int i = m_pendingDeletions.size() - 1; i >= 0; --i) {
    if (m_pendingDeletions[i].m_widget.isNull() && m_pendingDeletions[i].m_context.isNull()) {
      m_pendingDeletions.removeAt(i);
    }
  }
}

void InteractivePreviewHost::flushPendingDeletions() {
  const auto pending = m_pendingDeletions;
  m_pendingDeletions.clear();
  for (const auto &item : pending) {
    delete item.m_widget.data();
    delete item.m_context.data();
  }
}

void InteractivePreviewHost::removeAllItems(bool p_synchronous) {
  // Invalidate the band-ordered indices wholesale BEFORE the loop, so each
  // removal skips its per-item scan. Erasing from an N-element vector once per
  // item makes a full teardown quadratic, and every widening reconcile runs
  // one. The next geometry sync rebuilds both indices from scratch anyway.
  m_geometryOrder.clear();
  m_realizationOrder.clear();
  m_placedIds.clear();
  m_geometryOrderDirty = true;

  const auto ids = m_items.keys();
  for (quint64 id : ids) {
    removeItem(id, p_synchronous);
  }
  if (m_externalHighlightOwnerId != 0) {
    clearExternalSelectedTextHighlight();
  }
}

// ---------------------------------------------------------------------------
// Sheet relays
// ---------------------------------------------------------------------------

quint64 InteractivePreviewHost::identityOf(const PreviewWidget *p_widget) const {
  if (!p_widget) {
    return 0;
  }

  for (auto it = m_items.constBegin(); it != m_items.constEnd(); ++it) {
    if (it.value().m_widget.data() == p_widget) {
      return it.value().m_id;
    }
  }

  return 0;
}

quint64 InteractivePreviewHost::identityForFocusWidget(QWidget *p_focus) const {
  if (!p_focus) {
    return 0;
  }

  for (auto it = m_items.constBegin(); it != m_items.constEnd(); ++it) {
    QWidget *widget = it.value().m_widget.data();
    if (widget && (widget == p_focus || widget->isAncestorOf(p_focus))) {
      return it.value().m_id;
    }
  }

  return 0;
}

bool InteractivePreviewHost::handleTypeAction(TypeAction p_action, const QVariant &p_data) {
  const quint64 id = identityForFocusWidget(QApplication::focusWidget());
  if (id == 0) {
    return false;
  }

  QPointer<PreviewWidget> widget;
  {
    const auto it = m_items.constFind(id);
    if (it == m_items.constEnd()) {
      return false;
    }
    widget = it.value().m_widget;
  }

  if (!widget) {
    return false;
  }

  auto tableWidget = qobject_cast<TablePreviewWidget *>(widget.data());
  if (p_action == TypeAction::TypeImage && tableWidget) {
    if (p_data.isValid()) {
      return true;
    }
    QString selectedText;
    const quint64 requestId = beginCellInsertionForTable(id, tableWidget, &selectedText);
    if (requestId != 0) {
      emit m_editor->imageInsertionRequested(requestId, selectedText);
    }
    return true;
  }
  if (p_action == TypeAction::TypeLink && tableWidget && !p_data.isValid()) {
    // Let the application open LinkInsertDialog with beginTableCellInsertion().
    return false;
  }

  auto handler = qobject_cast<PreviewTypeActionHandler *>(widget.data());
  if (handler) {
    BlockGuard guard(this, BlockGuard::Reason::FactoryCallback);
    handler->handleTypeAction(p_action, p_data);
  }

  return true;
}

void InteractivePreviewHost::cancelImageInsertion(quint64 p_requestId) {
  if (p_requestId == 0 || p_requestId != m_imageInsertionRequest.m_id) {
    return;
  }
  disconnect(m_imageInsertionRequest.m_changeConnection);
  m_imageInsertionRequest = ImageInsertionRequest();
}

quint64 InteractivePreviewHost::beginTableCellInsertion(QString *p_selectedText) {
  TablePreviewWidget *tableWidget = m_activeMimeTable.data();
  quint64 id = 0;
  if (tableWidget) {
    for (auto it = m_items.constBegin(); it != m_items.constEnd(); ++it) {
      if (it.value().m_widget.data() == tableWidget) {
        id = it.key();
        break;
      }
    }
  } else {
    id = identityForFocusWidget(QApplication::focusWidget());
    tableWidget = tableWidgetOf(id);
  }
  if (id == 0 || !tableWidget) {
    return 0;
  }
  return beginCellInsertionForTable(id, tableWidget, p_selectedText);
}

quint64 InteractivePreviewHost::beginCellInsertionForTable(quint64 p_identity,
                                                           TablePreviewWidget *p_tableWidget,
                                                           QString *p_selectedText) {
  if (p_identity == 0 || !p_tableWidget || isBlocked() || m_editor->isReadOnly() ||
      !p_tableWidget->m_authoritative || p_tableWidget->m_suppressed) {
    return 0;
  }
  QPointer<TablePreviewWidget> widget(p_tableWidget);
  QPointer<TablePreviewSheet> sheet = p_tableWidget->m_sheet;
  QPointer<InteractivePreviewHost> self(this);
  if (!sheet || sheet->isReadOnly()) {
    return 0;
  }
  sheet->commitPreedit();
  if (!self || !widget || !sheet || sheet->isReadOnly() || tableWidgetOf(p_identity) != widget) {
    return 0;
  }
  sheet->clampCursorIntoTable();
  sheet->collapseComplexSelectionForMutation();
  auto document = sheet->tableDocument();
  if (!document || !document->isIntact()) {
    return 0;
  }
  const auto cursor = sheet->textCursor();
  const auto cell = document->table()->cellAt(cursor);
  if (!cell.isValid()) {
    return 0;
  }
  const auto selection = sheet->getSelection();
  const bool backward = cursor.position() < cursor.anchor();
  const int first = cell.firstPosition();
  const int last = cell.lastPosition();
  const int start =
      selection.isValid() ? qBound(first, selection.start(), last) : cursor.position();
  const int end = selection.isValid() ? qBound(first, selection.end(), last) : cursor.position();
  // Never reuse an ID, even if a theoretical quint64 exhaustion is reached.
  if (m_nextImageInsertionRequest == 0) {
    return 0;
  }
  cancelImageInsertion(m_imageInsertionRequest.m_id);
  ImageInsertionRequest request;
  request.m_id = m_nextImageInsertionRequest++;
  request.m_identity = p_identity;
  request.m_widget = widget;
  request.m_structureGeneration = document->structureGeneration();
  request.m_row = cell.row();
  request.m_column = cell.column();
  request.m_anchor = document->sourceOffset(cell.row(), cell.column(), backward ? end : start);
  request.m_caret = document->sourceOffset(cell.row(), cell.column(), backward ? start : end);
  request.m_cellText = sheet->cellTextAt(sheet->currentCellIndex());
  m_imageInsertionRequest = request;
  m_imageInsertionRequest.m_changeConnection =
      connect(document->document(), &QTextDocument::contentsChanged, this, [this]() {
        const auto &pending = m_imageInsertionRequest;
        auto pendingWidget = pending.m_widget.data();
        auto doc = pendingWidget ? pendingWidget->m_document.data() : nullptr;
        if (doc && doc->isApplyingInlinePreviews()) {
          return;
        }
        if (!doc || !doc->isIntact() ||
            doc->structureGeneration() != pending.m_structureGeneration ||
            !doc->isOrigin(pending.m_row, pending.m_column) ||
            pendingWidget->m_sheet->cellTextAt(pending.m_row * doc->columnCount() +
                                               pending.m_column) != pending.m_cellText) {
          cancelImageInsertion(pending.m_id);
        }
      });
  if (p_selectedText) {
    *p_selectedText = document->sourceText(start, end);
  }
  return request.m_id;
}

bool InteractivePreviewHost::completeImageInsertion(quint64 p_requestId,
                                                    const QString &p_imageSource) {
  return completeCellInsertion(p_requestId, p_imageSource, true);
}

bool InteractivePreviewHost::completeTableCellInsertion(quint64 p_requestId,
                                                        const QString &p_text) {
  return completeCellInsertion(p_requestId, p_text, false);
}

bool InteractivePreviewHost::completeCellInsertion(quint64 p_requestId, const QString &p_text,
                                                   bool p_requireImageReference) {
  if (p_requestId == 0 || p_requestId != m_imageInsertionRequest.m_id) {
    return false;
  }
  const auto request = m_imageInsertionRequest;
  cancelImageInsertion(p_requestId);
  if (isBlocked() || m_editor->isReadOnly() || p_text.isEmpty()) {
    return false;
  }
  for (const QChar ch : p_text) {
    if (ch == QLatin1Char('\n') || ch == QLatin1Char('\r') || ch == QChar::LineSeparator ||
        ch == QChar::ParagraphSeparator) {
      return false;
    }
  }
  auto widget = request.m_widget.data();
  if (!widget || tableWidgetOf(request.m_identity) != widget || !widget->m_authoritative ||
      widget->m_suppressed || !widget->m_sheet || widget->m_sheet->isReadOnly()) {
    return false;
  }
  auto doc = widget->m_document.data();
  auto sheet = widget->m_sheet;
  if (!doc || !doc->isIntact() || doc->structureGeneration() != request.m_structureGeneration ||
      !doc->isOrigin(request.m_row, request.m_column) ||
      sheet->cellTextAt(request.m_row * doc->columnCount() + request.m_column) !=
          request.m_cellText) {
    return false;
  }
  if (p_requireImageReference) {
    if (doc->isMarkdownBacked()) {
      const auto parsed = md::walkAndConvert(p_text.toUtf8(), 1, 0, 0, false, false,
                                             m_editor->getHighlighter()->documentParseOptions());
      if (parsed.imageElements.size() != 1) {
        return false;
      }
      const auto &image = parsed.imageElements.first();
      if (image.m_startPos != 0 || image.m_endPos != p_text.size() ||
          image.m_destination.isEmpty()) {
        return false;
      }
    } else {
      RawTextState rawState;
      const auto tags = scanHtmlImgTags(p_text, 0, &rawState);
      if (tags.size() != 1) {
        return false;
      }
      const auto &tag = tags.first();
      if (tag.m_tagStart != 0 || tag.m_tagEnd != p_text.size() || tag.src().isEmpty()) {
        return false;
      }
    }
  }
  sheet->commitUndoCheckpoint();
  sheet->clearSelection();
  QTextCursor cursor(doc->document());
  cursor.setPosition(doc->documentPosition(request.m_row, request.m_column, request.m_anchor));
  cursor.setPosition(doc->documentPosition(request.m_row, request.m_column, request.m_caret),
                     QTextCursor::KeepAnchor);
  sheet->setTextCursor(cursor);
  sheet->commitUndoCheckpoint();
  TablePreviewSheet::SourceEditGuard sourceEdit(sheet);
  cursor = sheet->textCursor();
  if (doc->hasPersistentConcealment() && cursor.hasSelection()) {
    sheet->replaceCellSelection(cursor, p_text);
  } else {
    cursor.insertText(p_text, doc->baselineCellFormat(request.m_row));
  }
  sheet->setTextCursor(cursor);
  sheet->commitUndoCheckpoint();
  return true;
}

void InteractivePreviewHost::setAutoBracketsEnabled(bool p_enabled) {
  for (auto it = m_items.constBegin(); it != m_items.constEnd(); ++it) {
    if (auto *table = qobject_cast<TablePreviewWidget *>(it.value().m_widget.data())) {
      if (table->m_sheet) {
        table->m_sheet->setAutoBracketsEnabled(p_enabled);
      }
    }
  }
}

void InteractivePreviewHost::wireTablePreviewWidget(TablePreviewWidget *p_table) {
  if (!p_table || !p_table->m_sheet) {
    return;
  }
  auto *sheet = p_table->m_sheet;
  sheet->setAutoBracketsEnabled(m_editor->getTextEdit()->isAutoBracketsEnabled());
  QPointer<TablePreviewWidget> tableGuard(p_table);
  connect(sheet, &VTextEdit::canInsertFromMimeDataRequested, this,
          [this](const QMimeData *p_source, bool *p_handled, bool *p_allowed) {
            if (!isResourceMimeData(p_source)) {
              return;
            }
            emit m_editor->getTextEdit()->canInsertFromMimeDataRequested(p_source, p_handled,
                                                                         p_allowed);
          });
  connect(sheet, &VTextEdit::insertFromMimeDataRequested, this,
          [this, tableGuard](const QMimeData *p_source, bool *p_handled) {
            if (!tableGuard || !isResourceMimeData(p_source)) {
              return;
            }
            QPointer<InteractivePreviewHost> hostGuard(this);
            const QPointer<TablePreviewWidget> prev = m_activeMimeTable;
            m_activeMimeTable = tableGuard;
            const auto restore = qScopeGuard([hostGuard, prev]() {
              if (hostGuard) {
                hostGuard->m_activeMimeTable = prev;
              }
            });
            emit m_editor->getTextEdit()->insertFromMimeDataRequested(p_source, p_handled);
          });
  connect(sheet, &TablePreviewSheet::ctrlClickedAt, this,
          [this, tableGuard](int p_position) { handleTableCtrlClick(tableGuard, p_position); });
  connect(sheet, &TablePreviewSheet::contextMenuCreated, this,
          [this, tableGuard](QMenu *p_menu, QAction *p_before, int p_position) {
            handleTableContextMenu(tableGuard, p_menu, p_before, p_position);
          });
}

void InteractivePreviewHost::handleTableCtrlClick(TablePreviewWidget *p_table, int p_position) {
  if (!p_table || !p_table->m_sheet || !p_table->m_document || !p_table->m_document->isIntact()) {
    return;
  }
  auto *doc = p_table->m_document.data();
  const auto cell = doc->table()->cellAt(p_position);
  if (!cell.isValid()) {
    return;
  }
  const QString cellSource = doc->sourceText(cell.firstPosition(), cell.lastPosition());
  if (cellSource.isEmpty()) {
    return;
  }
  const int offset = doc->sourceOffset(cell.row(), cell.column(), p_position);
  const auto parsed = md::walkAndConvert(cellSource.toUtf8(), 1, 0, 0, false, false,
                                         m_editor->getHighlighter()->documentParseOptions());
  for (const auto &link : parsed.links) {
    if (offset >= link.m_region.m_startPos && offset < link.m_region.m_endPos &&
        !link.m_destination.isEmpty()) {
      emit m_editor->tableLinkActivated(link.m_destination);
      return;
    }
  }
  for (const auto &img : parsed.imageElements) {
    if (offset >= img.m_startPos && offset < img.m_endPos && !img.m_destination.isEmpty()) {
      emit m_editor->tableLinkActivated(img.m_destination);
      return;
    }
  }
  // Fallback for reference-style links ([text][ref]) whose definitions live in
  // the outer document: parse cellSource together with reference-definition
  // lines so inline code or escaped brackets are never mis-activated.
  if (cellSource.contains(QLatin1Char('['))) {
    const QString docText = m_editor->document()->toPlainText();
    if (!docText.isEmpty()) {
      // Splice cellSource at the table's own anchor so line-1 front matter stays
      // intact and trailing unclosed code fences cannot swallow cellSource.
      int replaceStart = docText.size();
      int replaceEnd = docText.size();
      const auto itemIt = m_items.constFind(identityOf(p_table));
      if (itemIt != m_items.constEnd() && !itemIt.value().m_anchor.isNull()) {
        replaceStart = qBound(0, itemIt.value().m_anchor.selectionStart(), docText.size());
        replaceEnd = qBound(replaceStart, itemIt.value().m_anchor.selectionEnd(), docText.size());
      }
      const QString combined = docText.left(replaceStart) + QStringLiteral("\n\n") + cellSource +
                               QStringLiteral("\n\n") + docText.mid(replaceEnd);
      const int cellBase = replaceStart + 2;
      const int cellEnd = cellBase + cellSource.size();
      const int numBlocks = combined.count(QLatin1Char('\n')) + 1;
      const auto withRefs = md::walkAndConvert(combined.toUtf8(), numBlocks, 0, 0, false, false,
                                               m_editor->getHighlighter()->documentParseOptions());
      for (const auto &link : withRefs.links) {
        if (link.m_region.m_startPos >= cellBase && link.m_region.m_endPos <= cellEnd &&
            cellBase + offset >= link.m_region.m_startPos &&
            cellBase + offset < link.m_region.m_endPos && !link.m_destination.isEmpty()) {
          emit m_editor->tableLinkActivated(link.m_destination);
          return;
        }
      }
      for (const auto &img : withRefs.imageElements) {
        if (img.m_startPos >= cellBase && img.m_endPos <= cellEnd &&
            cellBase + offset >= img.m_startPos && cellBase + offset < img.m_endPos &&
            !img.m_destination.isEmpty()) {
          emit m_editor->tableLinkActivated(img.m_destination);
          return;
        }
      }
    }
  }
}

void InteractivePreviewHost::cancelTableImageEdit(quint64 p_token) {
  if (p_token == 0 || p_token != m_tableImageEditRequest.m_id) {
    return;
  }
  disconnect(m_tableImageEditRequest.m_changeConnection);
  m_tableImageEditRequest = TableImageEditRequest();
}

void InteractivePreviewHost::handleTableContextMenu(TablePreviewWidget *p_table, QMenu *p_menu,
                                                    QAction *p_before, int p_position) {
  if (!p_table || !p_menu || !p_table->m_sheet || !p_table->m_document ||
      !p_table->m_document->isIntact()) {
    return;
  }
  auto *doc = p_table->m_document.data();
  auto *sheet = p_table->m_sheet;
  const auto cell = doc->table()->cellAt(p_position);
  if (!cell.isValid()) {
    return;
  }
  const QString cellSource = doc->sourceText(cell.firstPosition(), cell.lastPosition());
  if (cellSource.isEmpty()) {
    return;
  }
  const int offset = doc->sourceOffset(cell.row(), cell.column(), p_position);
  const auto findAtOffset = [&](const QVector<md::ImageLinkInfo> &p_links,
                                md::ImageLinkInfo &p_matched) -> bool {
    for (const auto &link : p_links) {
      const auto &reg = link.m_region;
      if (reg.m_startPos < 0 || reg.m_endPos > cellSource.size()) {
        continue;
      }
      if (reg.contains(offset) || (reg.contains(offset - 1) && offset == cellSource.size())) {
        p_matched = link;
        return true;
      }
    }
    return false;
  };

  md::ImageLinkInfo matched;
  bool found = false;
  const bool markdownBacked = doc->isMarkdownBacked();
  if (markdownBacked) {
    const auto parsed = md::walkAndConvert(cellSource.toUtf8(), 1, 0, 0, false, false,
                                           m_editor->getHighlighter()->documentParseOptions());
    found = findAtOffset(md::buildImageLinks(parsed.imageElements), matched);
    if (!found && cellSource.contains(QLatin1Char('['))) {
      const QString docText = m_editor->document()->toPlainText();
      if (!docText.isEmpty()) {
        // Splice cellSource at the table's own anchor so line-1 front matter stays
        // intact and trailing unclosed code fences cannot swallow cellSource.
        int replaceStart = docText.size();
        int replaceEnd = docText.size();
        const auto itemIt = m_items.constFind(identityOf(p_table));
        if (itemIt != m_items.constEnd() && !itemIt.value().m_anchor.isNull()) {
          replaceStart = qBound(0, itemIt.value().m_anchor.selectionStart(), docText.size());
          replaceEnd = qBound(replaceStart, itemIt.value().m_anchor.selectionEnd(), docText.size());
        }
        const QString combined = docText.left(replaceStart) + QStringLiteral("\n\n") + cellSource +
                                 QStringLiteral("\n\n") + docText.mid(replaceEnd);
        const int cellBase = replaceStart + 2;
        const int cellEnd = cellBase + cellSource.size();
        const int numBlocks = combined.count(QLatin1Char('\n')) + 1;
        const auto withRefs =
            md::walkAndConvert(combined.toUtf8(), numBlocks, 0, 0, false, false,
                               m_editor->getHighlighter()->documentParseOptions());
        QVector<md::ImageLinkInfo> shiftedLinks;
        for (auto link : md::buildImageLinks(withRefs.imageElements)) {
          if (link.m_region.m_startPos >= cellBase && link.m_region.m_endPos <= cellEnd) {
            link.m_region.m_startPos -= cellBase;
            link.m_region.m_endPos -= cellBase;
            shiftedLinks.append(link);
          }
        }
        found = findAtOffset(shiftedLinks, matched);
      }
    }
  } else {
    RawTextState rawState;
    const auto tags = scanHtmlImgTags(cellSource, 0, &rawState);
    QVector<md::ImageLinkInfo> htmlLinks;
    htmlLinks.reserve(tags.size());
    for (const auto &tag : tags) {
      const QString src = tag.src();
      if (src.isEmpty()) {
        continue;
      }
      md::ImageLinkInfo info(md::ElementRegion(tag.m_tagStart, tag.m_tagEnd), src, tag.width(),
                             tag.height());
      info.m_syntax = md::ImageLinkInfo::Syntax::Html;
      info.m_alt = tag.alt();
      info.m_title = tag.title();
      htmlLinks.append(info);
    }
    found = findAtOffset(htmlLinks, matched);
  }

  if (!found || matched.m_destination.isEmpty()) {
    return;
  }

  TableImageContext context;
  context.m_link = matched;
  context.m_cellSource = cellSource;
  context.m_allowMarkdownSyntax = markdownBacked;
  context.m_readOnly = m_editor->isReadOnly() || sheet->isReadOnly();
  context.m_previewIdentity = identityOf(p_table);
  doc->findInlinePreview(cell.row(), cell.column(), matched.m_region.m_startPos,
                         matched.m_region.m_endPos, PreviewData::ImageLink, &context.m_previewImage,
                         &context.m_previewImageSize, &context.m_previewBackgroundColor);

  if (!context.m_readOnly && context.m_previewIdentity != 0 && m_nextTableImageEditToken != 0) {
    cancelTableImageEdit(m_tableImageEditRequest.m_id);
    TableImageEditRequest request;
    request.m_id = m_nextTableImageEditToken++;
    request.m_identity = context.m_previewIdentity;
    request.m_widget = p_table;
    request.m_structureGeneration = doc->structureGeneration();
    request.m_row = cell.row();
    request.m_column = cell.column();
    request.m_start = matched.m_region.m_startPos;
    request.m_end = matched.m_region.m_endPos;
    request.m_cellText = sheet->cellTextAt(cell.row() * doc->columnCount() + cell.column());
    m_tableImageEditRequest = request;
    m_tableImageEditRequest.m_changeConnection =
        connect(doc->document(), &QTextDocument::contentsChanged, this, [this]() {
          const auto &pending = m_tableImageEditRequest;
          auto pendingWidget = pending.m_widget.data();
          auto pendingDoc = pendingWidget ? pendingWidget->m_document.data() : nullptr;
          if (pendingDoc && pendingDoc->isApplyingInlinePreviews()) {
            return;
          }
          if (!pendingDoc || !pendingDoc->isIntact() ||
              pendingDoc->structureGeneration() != pending.m_structureGeneration ||
              !pendingDoc->isOrigin(pending.m_row, pending.m_column) ||
              pendingWidget->m_sheet->cellTextAt(pending.m_row * pendingDoc->columnCount() +
                                                 pending.m_column) != pending.m_cellText) {
            cancelTableImageEdit(pending.m_id);
          }
        });
    context.m_editToken = request.m_id;
  }

  emit m_editor->tableImageContextMenuRequested(p_menu, p_before, context);
}

bool InteractivePreviewHost::replaceTableCellImage(quint64 p_editToken,
                                                   const QString &p_replacement) {
  if (p_editToken == 0 || p_editToken != m_tableImageEditRequest.m_id) {
    return false;
  }
  const auto request = m_tableImageEditRequest;
  cancelTableImageEdit(p_editToken);
  if (isBlocked() || m_editor->isReadOnly() || p_replacement.isEmpty()) {
    return false;
  }
  for (const QChar ch : p_replacement) {
    if (ch == QLatin1Char('\n') || ch == QLatin1Char('\r') || ch == QChar::LineSeparator ||
        ch == QChar::ParagraphSeparator) {
      return false;
    }
  }
  auto widget = request.m_widget.data();
  if (!widget || tableWidgetOf(request.m_identity) != widget || !widget->m_authoritative ||
      widget->m_suppressed || !widget->m_sheet || widget->m_sheet->isReadOnly()) {
    return false;
  }
  auto doc = widget->m_document.data();
  auto sheet = widget->m_sheet;
  if (!doc || !doc->isIntact() || doc->structureGeneration() != request.m_structureGeneration ||
      !doc->isOrigin(request.m_row, request.m_column) ||
      sheet->cellTextAt(request.m_row * doc->columnCount() + request.m_column) !=
          request.m_cellText) {
    return false;
  }
  sheet->commitUndoCheckpoint();
  sheet->clearSelection();
  QTextCursor cursor(doc->document());
  cursor.setPosition(doc->documentPosition(request.m_row, request.m_column, request.m_start));
  cursor.setPosition(doc->documentPosition(request.m_row, request.m_column, request.m_end),
                     QTextCursor::KeepAnchor);
  sheet->setTextCursor(cursor);
  sheet->commitUndoCheckpoint();
  TablePreviewSheet::SourceEditGuard sourceEdit(sheet);
  cursor = sheet->textCursor();
  if (doc->hasPersistentConcealment() && cursor.hasSelection()) {
    sheet->replaceCellSelection(cursor, p_replacement);
  } else {
    cursor.insertText(p_replacement, doc->baselineCellFormat(request.m_row));
  }
  sheet->setTextCursor(cursor);
  sheet->commitUndoCheckpoint();
  return true;
}

quint64 InteractivePreviewHost::beginTableImageReplacement(quint64 p_editToken) {
  if (p_editToken == 0 || p_editToken != m_tableImageEditRequest.m_id) {
    return 0;
  }
  const auto editRequest = m_tableImageEditRequest;
  cancelTableImageEdit(p_editToken);
  if (isBlocked() || m_editor->isReadOnly() || m_nextImageInsertionRequest == 0) {
    return 0;
  }
  auto widget = editRequest.m_widget.data();
  if (!widget || tableWidgetOf(editRequest.m_identity) != widget || !widget->m_authoritative ||
      widget->m_suppressed || !widget->m_sheet || widget->m_sheet->isReadOnly()) {
    return 0;
  }
  auto doc = widget->m_document.data();
  auto sheet = widget->m_sheet;
  if (!doc || !doc->isIntact() || doc->structureGeneration() != editRequest.m_structureGeneration ||
      !doc->isOrigin(editRequest.m_row, editRequest.m_column) ||
      sheet->cellTextAt(editRequest.m_row * doc->columnCount() + editRequest.m_column) !=
          editRequest.m_cellText) {
    return 0;
  }
  cancelImageInsertion(m_imageInsertionRequest.m_id);
  ImageInsertionRequest request;
  request.m_id = m_nextImageInsertionRequest++;
  request.m_identity = editRequest.m_identity;
  request.m_widget = widget;
  request.m_structureGeneration = editRequest.m_structureGeneration;
  request.m_row = editRequest.m_row;
  request.m_column = editRequest.m_column;
  request.m_anchor = editRequest.m_start;
  request.m_caret = editRequest.m_end;
  request.m_cellText = editRequest.m_cellText;
  m_imageInsertionRequest = request;
  m_imageInsertionRequest.m_changeConnection =
      connect(doc->document(), &QTextDocument::contentsChanged, this, [this]() {
        const auto &pending = m_imageInsertionRequest;
        auto pendingWidget = pending.m_widget.data();
        auto pendingDoc = pendingWidget ? pendingWidget->m_document.data() : nullptr;
        if (pendingDoc && pendingDoc->isApplyingInlinePreviews()) {
          return;
        }
        if (!pendingDoc || !pendingDoc->isIntact() ||
            pendingDoc->structureGeneration() != pending.m_structureGeneration ||
            !pendingDoc->isOrigin(pending.m_row, pending.m_column) ||
            pendingWidget->m_sheet->cellTextAt(pending.m_row * pendingDoc->columnCount() +
                                               pending.m_column) != pending.m_cellText) {
          cancelImageInsertion(pending.m_id);
        }
      });
  return request.m_id;
}

bool InteractivePreviewHost::isHtmlOnlyTableImageRequest(quint64 p_requestId) const {
  if (p_requestId == 0 || p_requestId != m_imageInsertionRequest.m_id) {
    return false;
  }
  auto widget = m_imageInsertionRequest.m_widget.data();
  auto doc = widget ? widget->m_document.data() : nullptr;
  return doc && doc->isIntact() && !doc->isMarkdownBacked();
}

void InteractivePreviewHost::clearPreviewSelections() {
  // Snapshot first: clearSelection() is application-defined and may destroy
  // widgets or mutate m_items, so no iterator may outlive the callback.
  QVector<QPointer<PreviewWidget>> widgets;
  widgets.reserve(m_items.size());
  for (auto it = m_items.constBegin(); it != m_items.constEnd(); ++it) {
    if (it.value().m_widget) {
      widgets.append(it.value().m_widget);
    }
  }

  if (widgets.isEmpty()) {
    return;
  }

  // A public extension point, like supportedTypes() and setPreview(): the
  // callback may request a source replacement, unregister a factory, delete
  // itself or spin a nested event loop.
  BlockGuard guard(this, BlockGuard::Reason::FactoryCallback);
  for (const auto &widget : widgets) {
    if (widget) {
      widget->clearSelection();
    }
  }
}

void InteractivePreviewHost::applySelectedTextHighlight() {
  auto *mgr = m_editor ? m_editor->extraSelectionMgr() : nullptr;
  if (!mgr) {
    return;
  }

  QVector<QPointer<PreviewWidget>> widgets;
  widgets.reserve(m_items.size());
  for (auto it = m_items.constBegin(); it != m_items.constEnd(); ++it) {
    if (it.value().m_widget) {
      widgets.append(it.value().m_widget);
    }
  }
  if (widgets.isEmpty()) {
    return;
  }

  const quint64 generation = ++m_highlightBroadcastGeneration;
  const QString text = mgr->activeSelectedText();
  const QTextCharFormat format = mgr->selectedTextFormat();
  BlockGuard guard(this, BlockGuard::Reason::FactoryCallback);
  for (const auto &widget : widgets) {
    if (generation != m_highlightBroadcastGeneration) {
      // A nested broadcast already pushed a newer term/format to every widget.
      return;
    }
    if (widget) {
      if (auto *handler = qobject_cast<PreviewSelectionHighlightHandler *>(widget.data())) {
        handler->setHighlightedSelectedText(text, format);
      }
    }
  }
}

void InteractivePreviewHost::applySelectedTextHighlightToWidget(PreviewWidget *p_widget) {
  auto *mgr = m_editor ? m_editor->extraSelectionMgr() : nullptr;
  if (!p_widget || !mgr) {
    return;
  }

  QPointer<PreviewWidget> guarded(p_widget);
  QString appliedText;
  QTextCharFormat appliedFormat;
  bool applied = false;
  for (int attempt = 0; attempt < 4 && guarded; ++attempt) {
    const QString text = mgr->activeSelectedText();
    const QTextCharFormat format = mgr->selectedTextFormat();
    if (!applied && text.isEmpty()) {
      return;
    }
    if (applied && text == appliedText && format == appliedFormat) {
      return;
    }
    applied = true;
    appliedText = text;
    appliedFormat = format;
    BlockGuard guard(this, BlockGuard::Reason::FactoryCallback);
    if (guarded) {
      if (auto *handler = qobject_cast<PreviewSelectionHighlightHandler *>(guarded.data())) {
        handler->setHighlightedSelectedText(text, format);
      }
    }
  }
}

void InteractivePreviewHost::handlePreviewSelectionHighlightChanged(quint64 p_id) {
  if (p_id == 0 || p_id != m_focusDomainId) {
    return;
  }
  syncExternalSelectedTextFromItem(p_id);
}

void InteractivePreviewHost::syncExternalSelectedTextFromItem(quint64 p_id) {
  auto *mgr = m_editor ? m_editor->extraSelectionMgr() : nullptr;
  if (!mgr) {
    return;
  }

  const auto it = m_items.constFind(p_id);
  if (it == m_items.constEnd() || !it.value().m_widget) {
    clearExternalSelectedTextHighlight();
    return;
  }

  QPointer<PreviewWidget> widget = it.value().m_widget;
  if (!qobject_cast<PreviewSelectionHighlightHandler *>(widget.data())) {
    clearExternalSelectedTextHighlight();
    return;
  }

  QString selectedText;
  {
    BlockGuard guard(this, BlockGuard::Reason::FactoryCallback);
    if (widget) {
      if (auto *handler = qobject_cast<PreviewSelectionHighlightHandler *>(widget.data())) {
        selectedText = handler->selectedTextForHighlight();
      }
    }
  }

  if (p_id != m_focusDomainId || !m_items.contains(p_id) || !widget) {
    return;
  }

  m_externalHighlightOwnerId = p_id;
  mgr->setExternalSelectedText(selectedText);
}

void InteractivePreviewHost::clearExternalSelectedTextHighlight() {
  m_externalHighlightOwnerId = 0;
  if (auto *mgr = m_editor ? m_editor->extraSelectionMgr() : nullptr) {
    mgr->clearExternalSelectedText();
  }
}

void InteractivePreviewHost::handleApplicationFocusChanged(QWidget *p_old, QWidget *p_now) {
  Q_UNUSED(p_old);

  // The focus DOMAIN first, which is larger than the widget: it also covers a
  // published Vi command bar, which lives in the editor's status slot rather
  // than inside the preview.
  applyFocusDomain(p_now);
  // Publishing an override can synchronously hide an active prompt and move
  // focus again. The nested notification now owns the cursor and selection.
  if (p_now != QApplication::focusWidget()) {
    return;
  }

  const quint64 id = identityForFocusWidget(p_now);
  if (id == 0) {
    // The editor, another window, or nothing at all. handleFocusEscape() lands
    // here too, and must not have its caret moved back afterwards.
    m_focusedItemId = 0;
    if (m_textEdit && p_now && (p_now == m_textEdit || m_textEdit->isAncestorOf(p_now))) {
      clearPreviewSelections();
      clearExternalSelectedTextHighlight();
    }
    return;
  }

  if (id == m_focusedItemId) {
    // Focus only moved inside the same preview widget.
    return;
  }

  m_focusedItemId = id;
  syncExternalSelectedTextFromItem(id);

  // Owed, never posted directly: a bare queued invocation would bypass the
  // blocked-aware scheduler and could run inside a nested event loop a factory
  // or geometry callback opened.
  m_cursorLineSyncPending = true;
  m_cursorLineSyncId = id;
  scheduleOwedWork();
}

void InteractivePreviewHost::syncCursorLineToItem(quint64 p_id) {
  if (!m_textEdit || !m_doc || p_id == 0) {
    return;
  }

  // Identities are monotonic and never reused, so the lookup is exact even
  // though the item set may have changed since the focus arrived.
  if (p_id != m_focusedItemId) {
    return;
  }

  const auto it = m_items.constFind(p_id);
  if (it == m_items.constEnd()) {
    return;
  }

  QWidget *widget = it.value().m_widget.data();
  if (!widget) {
    return;
  }

  QWidget *focus = QApplication::focusWidget();
  if (!focus || (focus != widget && !widget->isAncestorOf(focus))) {
    return;
  }

  // Resolved from the live anchor, and validated exactly like
  // previewedRanges(): the deferral means the document may have changed
  // between the focus and this drain.
  const QTextCursor &anchor = it.value().m_anchor;
  if (anchor.isNull()) {
    return;
  }

  const int start = anchor.selectionStart();
  const int end = anchor.selectionEnd();
  const int limit = m_doc->characterCount() - 1;
  if (start < 0 || end <= start || end > limit) {
    return;
  }

  const QTextBlock firstBlock = m_doc->findBlock(start);
  const QTextBlock lastBlock = m_doc->findBlock(end - 1);
  if (!firstBlock.isValid() || !lastBlock.isValid() ||
      lastBlock.blockNumber() < firstBlock.blockNumber()) {
    return;
  }

  if (!firstBlock.isVisible()) {
    // VTextEdit::handleCursorPositionChange() would relocate the caret out of a
    // folded block, which is worse than leaving it alone.
    return;
  }

  const int currentBlock = m_textEdit->textCursor().blockNumber();
  if (currentBlock >= firstBlock.blockNumber() && currentBlock <= lastBlock.blockNumber()) {
    // Already inside the source range - a deliberate caret must not be moved.
    return;
  }

  QPointer<QScrollBar> vbar = m_textEdit->verticalScrollBar();
  QPointer<QScrollBar> hbar = m_textEdit->horizontalScrollBar();
  const int vvalue = vbar ? vbar->value() : 0;
  const int hvalue = hbar ? hbar->value() : 0;
  const QPair<int, int> vrange =
      vbar ? qMakePair(vbar->minimum(), vbar->maximum()) : qMakePair(0, 0);
  const QPair<int, int> hrange =
      hbar ? qMakePair(hbar->minimum(), hbar->maximum()) : qMakePair(0, 0);
  const bool vBlocked = vbar ? vbar->blockSignals(true) : false;
  const bool hBlocked = hbar ? hbar->blockSignals(true) : false;

  {
    // Both bars' valueChanged run applyScrollOffset(), which hides previews
    // outside the transient viewport; hiding the focused sheet would drop its
    // focus and trigger a write-back. QTextEdit::setTextCursor() ensures the
    // cursor is visible, so the intermediate value is observable.
    QTextCursor cursor = m_textEdit->textCursor();
    cursor.setPosition(firstBlock.position());
    m_textEdit->setTextCursor(cursor);

    // The first of two attempts. A range which moved under the blockers can
    // stop setValue() landing on the saved value at all; the retry below runs
    // once everything the blockers swallowed has been replayed.
    if (vbar) {
      vbar->setValue(vvalue);
      vbar->blockSignals(vBlocked);
    }
    if (hbar) {
      hbar->setValue(hvalue);
      hbar->blockSignals(hBlocked);
    }
  }

  // Everything below is the repair for what the blockers swallowed.
  //
  // setTextCursor() reveals the caret, which relayouts, so a viewport which
  // has just grown shrinks the maximum. That range change is suppressed here,
  // and so is the clamping of the restore above it: setValue() cannot go back
  // to a value the new range no longer holds. Nothing observed either, because
  // a blocked bar emits neither rangeChanged nor valueChanged.
  //
  // The range goes first: ScrollBar answers rangeChanged by extending the
  // maximum, and the settled value has to be reported against the range that
  // extension leaves behind.
  const int vsettled = vbar ? vbar->value() : 0;
  const int hsettled = hbar ? hbar->value() : 0;

  if (vbar && qMakePair(vbar->minimum(), vbar->maximum()) != vrange) {
    resyncScrollBarRange(vbar);
  }
  if (hbar && qMakePair(hbar->minimum(), hbar->maximum()) != hrange) {
    resyncScrollBarRange(hbar);
  }

  // The restore above runs against the range the blockers left behind, which is
  // not the range the bar ends up with: blocking signals also silences ScrollBar's
  // own rangeChanged slot, the one which adds the extra tail space, so a
  // relayout under the blockers collapses the maximum to the unextended one and
  // clamps a saved value sitting in that tail. The range replay above puts the
  // tail back, so retry the restore now that the bar can hold it again -
  // otherwise the viewport keeps the clamped position and the click visibly
  // scrolls the page.
  //
  // The retry is reported normally: the value returns to where the user left
  // it, so applyScrollOffset() places the previews exactly as they were and the
  // focused sheet cannot fall outside the viewport.
  if (vbar && vbar->value() != vvalue && vvalue >= vbar->minimum() && vvalue <= vbar->maximum()) {
    vbar->setValue(vvalue);
  }
  if (hbar && hbar->value() != hvalue && hvalue >= hbar->minimum() && hvalue <= hbar->maximum()) {
    hbar->setValue(hvalue);
  }

  // QAbstractScrollArea learns a new offset only from valueChanged, and
  // applyScrollOffset() - which places every preview widget - hangs off the
  // same signal. Left unreported, the scroll area's cached offset, the widgets
  // and the text QTextEdit paints translated by the bar's current value sit on
  // different offsets, and the previews are drawn over the source until an
  // unrelated scroll happens to resync them.
  //
  // Skipped when the range replay or the retry above moved the value itself:
  // neither change was blocked, so it has already been reported.
  if (vbar && vbar->value() == vsettled && vsettled != vvalue) {
    qCDebug(previewHostLog) << "cursor line sync settled the vertical scroll at" << vsettled
                            << "instead of" << vvalue << "- the range moved under the restore";
    resyncScrollBar(vbar);
  }
  if (hbar && hbar->value() == hsettled && hsettled != hvalue) {
    qCDebug(previewHostLog) << "cursor line sync settled the horizontal scroll at" << hsettled
                            << "instead of" << hvalue << "- the range moved under the restore";
    resyncScrollBar(hbar);
  }

  qCDebug(previewHostLog) << "item" << p_id << "took the focus, moved the cursor line to block"
                          << firstBlock.blockNumber();
}

void InteractivePreviewHost::resyncScrollBar(QScrollBar *p_bar) {
  if (!p_bar) {
    return;
  }

  // Report the value the bar actually settled on to the connections which
  // missed it while its signals were blocked: QAbstractScrollArea caches its
  // own offset in that slot, and applyScrollOffset() places every preview
  // widget from it.
  //
  // The signal is invoked rather than driven by stepping the value off and
  // back on. Two real transitions would publish an intermediate position, and
  // a preview sitting on the viewport edge can fall outside it there and be
  // hidden - which drops the focus out of a sheet and makes it write its
  // pending edit back, the very thing the blockers exist to prevent. It also
  // reports the correct state when the range collapsed to a single value, in
  // which case no transition is representable at all.
  QMetaObject::invokeMethod(p_bar, "valueChanged", Qt::DirectConnection,
                            Q_ARG(int, p_bar->value()));
}

void InteractivePreviewHost::resyncScrollBarRange(QScrollBar *p_bar) {
  if (!p_bar) {
    return;
  }

  // Same reasoning as resyncScrollBar(), for the range. VTextEdit's ScrollBar
  // answers rangeChanged by extending the maximum so the bottom of the content
  // can still be scrolled up; a range set while the bar was blocked never gets
  // that extension, and nothing revisits it until the range changes again.
  QMetaObject::invokeMethod(p_bar, "rangeChanged", Qt::DirectConnection,
                            Q_ARG(int, p_bar->minimum()), Q_ARG(int, p_bar->maximum()));
}

void InteractivePreviewHost::handleFocusEscape(TablePreviewWidget *p_widget,
                                               FocusEscapeDirection p_direction) {
  if (!m_textEdit) {
    return;
  }

  const quint64 id = identityOf(p_widget);
  const auto it = id ? m_items.constFind(id) : m_items.constEnd();
  bool movedCaret = false;
  if (it != m_items.constEnd() && p_direction != FocusEscapeDirection::Keep) {
    // Resolved from the live anchor, never from the snapshot's own start/end:
    // those describe the parse generation the sheet was bound in, which any
    // unrelated edit before the table has already moved.
    const int start = it.value().m_anchor.selectionStart();
    const int end = it.value().m_anchor.selectionEnd();
    if (start >= 0 && end > start && m_doc && m_layout) {
      // Up returns to the visible source immediately above the sheet. Down
      // skips the complete source, including hidden blocks, or uses that same
      // visible anchor when the source reaches the end of the document.
      auto targetBlock = m_layout->previewAnchorBlock(start, end);
      bool followingSource = false;
      if (p_direction == FocusEscapeDirection::Down) {
        auto followingBlock = m_doc->findBlock(end - 1).next();
        while (followingBlock.isValid() && !followingBlock.isVisible()) {
          followingBlock = followingBlock.next();
        }
        if (followingBlock.isValid()) {
          targetBlock = followingBlock;
          followingSource = true;
        }
      }

      if (targetBlock.isValid() && targetBlock.isVisible()) {
        QTextCursor cursor = m_textEdit->textCursor();
        cursor.setPosition(targetBlock.position() +
                           (followingSource ? 0 : targetBlock.length() - 1));
        m_textEdit->setTextCursor(cursor);
        movedCaret = true;

        qCDebug(previewHostLog) << "item" << id << "handed the caret back to the editor at"
                                << cursor.position();
      }
    }
  }

  m_textEdit->setFocus();

  if (movedCaret) {
    // The caret was moved above while the sheet still owned the focus, so
    // visibility requests and checkCenterCursor() declined then. Now that the
    // editor has focus back, reveal the destination caret and honour centering.
    // Escape (FocusEscapeDirection::Keep) moves no caret, so it must not scroll.
    m_textEdit->ensureCursorVisible();
    m_textEdit->checkCenterCursor();
  }
}

void InteractivePreviewHost::handleSheetUndo(TablePreviewWidget *p_widget) {
  Q_UNUSED(p_widget);
  if (m_textEdit) {
    m_textEdit->undo();
  }
}

void InteractivePreviewHost::handleSheetRedo(TablePreviewWidget *p_widget) {
  Q_UNUSED(p_widget);
  if (m_textEdit) {
    m_textEdit->redo();
  }
}

void InteractivePreviewHost::handleDeleteTable(TablePreviewWidget *p_widget) {
  if (!m_textEdit || !m_doc || m_textEdit->isReadOnly() || isBlocked()) {
    return;
  }

  const quint64 id = identityOf(p_widget);
  const auto it = id ? m_items.constFind(id) : m_items.constEnd();
  if (it == m_items.constEnd() || !it.value().m_preview) {
    return;
  }

  const int start = it.value().m_anchor.selectionStart();
  const int end = it.value().m_anchor.selectionEnd();
  if (start < 0 || end <= start || end > m_doc->characterCount() - 1) {
    return;
  }

  if (previewSourceText(m_doc, start, end) != it.value().m_preview->sourceMarkdown()) {
    return;
  }

  int deleteStart = start;
  int deleteEnd = end;
  const QTextBlock startBlock = m_doc->findBlock(start);
  const QTextBlock endBlock = m_doc->findBlock(end - 1);
  if (startBlock.isValid() && endBlock.isValid()) {
    const int startBlockPos = startBlock.position();
    const int endBlockEnd = endBlock.position() + endBlock.length() - 1;
    const bool leadingWsOnly = previewSourceText(m_doc, startBlockPos, start).trimmed().isEmpty();
    const bool trailingWsOnly = previewSourceText(m_doc, end, endBlockEnd).trimmed().isEmpty();
    if (leadingWsOnly && trailingWsOnly) {
      deleteStart = startBlockPos;
      deleteEnd = endBlockEnd;
      if (endBlock.next().isValid()) {
        deleteEnd = endBlockEnd + 1;
      } else if (startBlock.previous().isValid()) {
        deleteStart = startBlockPos - 1;
      }
    }
  }

  // Revoke before removeItem() so its mandatory flush does not commit a
  // pending cell edit onto the undo stack right before the table is deleted.
  if (p_widget) {
    p_widget->revokeAuthority();
  }
  removeItem(id);

  QTextCursor cursor(m_doc);
  cursor.setPosition(deleteStart);
  cursor.setPosition(deleteEnd, QTextCursor::KeepAnchor);
  cursor.removeSelectedText();

  m_textEdit->setTextCursor(cursor);
  m_textEdit->setFocus();
  m_textEdit->checkCenterCursor();

  schedulePublish();
}

// ---------------------------------------------------------------------------
// Geometry
// ---------------------------------------------------------------------------

void InteractivePreviewHost::schedulePublish() {
  // QTextDocument::contentsChanged reaches this synchronously from inside a
  // document edit, i.e. from inside the layout pass that edit drives, so it
  // goes through the owed-work machine like everything else.
  m_publishPending = true;
  scheduleOwedWork();
}

QSizeF InteractivePreviewHost::preferredSize(PreviewWidget *p_widget, PreviewPlacement p_placement,
                                             int p_startPos, int p_endPos) const {
  const qreal maxWidth = m_layout->availableContentWidth();

  // Measure at the width the widget will actually be assigned, otherwise a
  // wrapping widget reserves a height it cannot honor.
  qreal width = -1;
  if (p_placement == PreviewPlacement::InlineAboveLine) {
    const qreal spanWidth = m_layout->inlinePlacementWidth(p_startPos, p_endPos);
    if (spanWidth > 0) {
      width = spanWidth;
    }
  }

  const QSize hint = p_widget->sizeHint();
  if (width < 0) {
    width = hint.width();
    // Only a preview on its own band may ask to span a share of the text
    // column, so a short table does not render as a small box at the margin.
    // The placement is what decides that, not the missing width above: an
    // inline span whose width could not be resolved lands here too, and
    // widening it would measure a height for a width the inline layout is
    // never going to assign.
    if (p_placement == PreviewPlacement::BlockAfterSource) {
      const qreal fraction = qBound<qreal>(0, p_widget->preferredWidthFraction(), 1);
      if (fraction > 0 && maxWidth > 0) {
        width = qMax(width, maxWidth * fraction);
      }
    }
  }

  if (maxWidth > 0) {
    width = qMin(width, maxWidth);
  }
  width = qMax<qreal>(0, width);

  qreal height = hint.height();
  if (p_widget->sizePolicy().hasHeightForWidth() && width > 0) {
    height = p_widget->heightForWidth(qRound(width));
  }

  return QSizeF(width, qMax<qreal>(0, height));
}

qreal InteractivePreviewHost::widthBasisFor(const ActiveItem &p_item,
                                            qreal p_availableWidth) const {
  if (!p_item.m_preview || p_item.m_preview->placement() != PreviewPlacement::InlineAboveLine) {
    return p_availableWidth;
  }

  // An inline preview is bound to the text span it replaces, so its room is
  // that span - clamped to the content width, which is the hard limit.
  const int start = p_item.m_anchor.selectionStart();
  const int end = p_item.m_anchor.selectionEnd();
  const qreal spanWidth = m_layout->inlinePlacementWidth(start, end);
  if (spanWidth <= 0) {
    return p_availableWidth;
  }

  return p_availableWidth > 0 ? qMin(spanWidth, p_availableWidth) : spanWidth;
}

PreviewWidgetFactory *InteractivePreviewHost::estimatingFactoryFor(PreviewElementType p_type) {
  // Same guarded snapshot walk as isTypeClaimable(): supportedTypes() is
  // application code and may unregister a factory - itself or a sibling - from
  // inside the call, which mutates m_factories.
  const auto factories = orderedFactories();
  for (const auto &entry : factories) {
    QPointer<PreviewWidgetFactory> factory = entry.m_factory;
    if (factory.isNull() || !isFactoryActive(factory.data())) {
      continue;
    }

    QVector<PreviewElementType> supported;
    {
      BlockGuard guard(this, BlockGuard::Reason::FactoryCallback);
      supported = factory->supportedTypes();
    }

    if (factory.isNull() || !isFactoryActive(factory.data())) {
      continue;
    }

    if (supported.contains(p_type)) {
      return factory.data();
    }
  }

  return nullptr;
}

QSizeF InteractivePreviewHost::estimatedSize(const ActiveItem &p_item, qreal p_widthBasis) {
  if (!p_item.m_preview) {
    return QSizeF();
  }

  // The factory remembered on the item wins: it is the one that claimed this
  // element, and asking the chain again on every publication would put a
  // guarded callback walk on the hot path.
  QPointer<PreviewWidgetFactory> factory = p_item.m_factory;
  if (factory.isNull() || !isFactoryActive(factory.data())) {
    factory = estimatingFactoryFor(p_item.m_preview->type());
  }

  if (factory.isNull()) {
    return QSizeF();
  }

  auto estimator = qobject_cast<PreviewSizeEstimator *>(factory.data());
  if (!estimator) {
    // The factory predates the estimator interface, or declines to implement
    // it. That is the supported way to keep today's eager behaviour.
    return QSizeF();
  }

  QSizeF size;
  {
    // estimatedSize() is application code like any other factory callback.
    BlockGuard guard(this, BlockGuard::Reason::FactoryCallback);
    size = estimator->estimatedSize(p_item.m_preview, p_widthBasis, editorFont());
  }

  if (factory.isNull() || !isFactoryActive(factory.data())) {
    // The callback tore its own factory down. The estimate it produced
    // describes a renderer which no longer exists.
    return QSizeF();
  }

  if (!size.isValid() || size.height() <= 0) {
    return QSizeF();
  }

  return size;
}

InteractivePreviewHost::RealizeOutcome InteractivePreviewHost::realizeItem(quint64 p_id) {
  auto it = m_items.find(p_id);
  if (it == m_items.end()) {
    // Gone. A scroll pass collects candidate ids and they can go stale between
    // collection and use, so this is not an error - but the item set did
    // change, and the caller has to observe that.
    return RealizeOutcome::Removed;
  }

  if (it.value().m_widget) {
    // Already realized by an earlier candidate's callbacks.
    return RealizeOutcome::Realized;
  }

  auto *vp = viewport();
  if (!vp) {
    return RealizeOutcome::StillBound;
  }

  const auto preview = it.value().m_preview;
  auto context = it.value().m_context;
  if (!preview || context.isNull()) {
    return RealizeOutcome::StillBound;
  }

  const QSizeF estimate = it.value().m_measuredSize;

  // Everything below can re-enter the host: createWidgetFor() delivers four
  // separate application callbacks, any of which may unregister a factory,
  // destroy the widget under construction, or tear this very item down.
  PreviewWidgetFactory *usedFactory = nullptr;
  PreviewWidget *widget = createWidgetFor(preview, context.data(), &usedFactory);

  // Re-resolve by id: identities are allocated monotonically and never reused,
  // so this is exact even if the item was destroyed and another created.
  it = m_items.find(p_id);
  if (it == m_items.end()) {
    // A callback removed the item. The context is owned by the removal path,
    // but the widget it just built is not reachable from anywhere.
    delete widget;
    qCDebug(previewHostLog) << "item" << p_id << "was torn down while it was being realized";
    return RealizeOutcome::Removed;
  }

  if (!widget) {
    // The whole factory chain declined. This is the SAME event as a decline at
    // bind time, and it has to have the same outcome: the element goes back to
    // the painted fallback.
    //
    // Keeping it bound would be worse than useless - it would hold a claim,
    // which suppresses the painted rendering, and a reserved band no widget
    // will ever fill, and every scroll into it would retry the decline. So the
    // item is removed, exactly as createItem() would have left it had the
    // estimator not offered a size.
    qCDebug(previewHostLog) << "no factory claimed" << previewTypeName(preview->type())
                            << "on realization - dropping item" << p_id
                            << "back to the painted path";
    removeItem(p_id);
    return RealizeOutcome::Removed;
  }

  if (context.isNull()) {
    // A callback destroyed the context the widget was built against.
    delete widget;
    return RealizeOutcome::StillBound;
  }

  // setParent(), setFont(), hide() and installEventFilter() all deliver
  // synchronous events to application code, which may destroy the widget, its
  // factory, or this item. Guarded and re-validated exactly like every other
  // callback into a renderer, and the item is deliberately NOT resolved into a
  // reference until afterwards: a nested event loop opened by one of these can
  // deliver a parse generation which rehashes m_items.
  QPointer<PreviewWidget> guarded(widget);
  QPointer<PreviewWidgetFactory> guardedFactory(usedFactory);
  {
    BlockGuard guard(this, BlockGuard::Reason::FactoryCallback);
    widget->setParent(vp);
    // Measure and paint with the same font. See applyEditorFont().
    widget->setFont(editorFont());
    widget->hide();
    widget->installEventFilter(this);
  }
  if (!guarded.isNull()) {
    applySelectedTextHighlightToWidget(guarded.data());
  }

  if (guarded.isNull()) {
    qCDebug(previewHostLog) << "the widget built for item" << p_id
                            << "destroyed itself while being parented or initialized";
    return RealizeOutcome::StillBound;
  }

  it = m_items.find(p_id);
  if (it == m_items.end()) {
    delete guarded.data();
    qCDebug(previewHostLog) << "item" << p_id << "was torn down while it was being parented";
    return RealizeOutcome::Removed;
  }

  auto &item = it.value();
  item.m_widget = guarded.data();
  item.m_factory = guardedFactory.data();
  if (auto *table = qobject_cast<TablePreviewWidget *>(guarded.data())) {
    wireTablePreviewWidget(table);
  }
  item.m_measureDirty = true;
  item.m_sizeIsEstimate = false;

  ++m_widgetsRealized;
  scheduleTableCellPreviewRefresh();

  qCDebug(previewHostLog) << "realized item" << p_id << previewTypeName(preview->type()) << "widget"
                          << guarded->metaObject()->className() << "estimate was" << estimate;
  return RealizeOutcome::Realized;
}

void InteractivePreviewHost::applyReadOnly() {
  if (!m_tableFactory) {
    return;
  }

  const bool readOnly = !m_textEdit || m_textEdit->isReadOnly();
  // This runs on every publish and every geometry sync, so only report the
  // transitions.
  if (readOnly != m_lastLoggedReadOnly) {
    m_lastLoggedReadOnly = readOnly;
    qCDebug(previewHostLog) << "editor is now" << (readOnly ? "read-only" : "writable");
  }

  m_tableFactory->setReadOnly(readOnly);
}

void InteractivePreviewHost::setTableSourceAlignEnabled(bool p_enabled) {
  if (m_tableSourceAlign == p_enabled) {
    return;
  }

  m_tableSourceAlign = p_enabled;
  qCDebug(previewHostLog) << "table write-back is now"
                          << (p_enabled ? "column-aligned" : "compact");

  if (m_tableFactory) {
    m_tableFactory->setSourceAlignEnabled(p_enabled);
  }
}

void InteractivePreviewHost::setConcealRules(const MarkdownConcealRules &p_rules,
                                             const QTextCharFormat &p_compactFormat) {
  if (m_tableFactory && m_tableFactory->setConcealRules(p_rules, p_compactFormat)) {
    for (auto &item : m_items) {
      if (qobject_cast<TablePreviewWidget *>(item.m_widget.data())) {
        item.m_measureDirty = true;
      }
    }
    schedulePublish();
  }
}

void InteractivePreviewHost::setTableHeaderFormat(const QTextCharFormat &p_format) {
  if (m_tableFactory && m_tableFactory->setHeaderFormat(p_format)) {
    for (auto &item : m_items) {
      if (qobject_cast<TablePreviewWidget *>(item.m_widget.data())) {
        item.m_measureDirty = true;
      }
    }
    schedulePublish();
  }
}

// ---------------------------------------------------------------------------
// Input modes inside the built-in table sheets
// ---------------------------------------------------------------------------

void InteractivePreviewHost::applyInputMode() {
  if (!m_tableFactory) {
    return;
  }

  // Decision D8: no new signal on VTextEditor. modeChanged() carries no
  // argument and fires on every Vi submode transition as well, so the value is
  // queried and the noise filtered here.
  auto mode = m_editor ? m_editor->getInputMode() : QSharedPointer<AbstractInputMode>();
  const InputMode value = mode ? mode->mode() : InputMode::NormalMode;
  if (m_inputModePushed && value == m_lastInputMode) {
    return;
  }

  m_lastInputMode = value;
  m_inputModePushed = true;
  qCDebug(previewHostLog) << "pushing input mode" << static_cast<int>(value) << "to the sheets";

  m_tableFactory->setInputMode(value);
}

TablePreviewWidget *InteractivePreviewHost::tableWidgetOf(quint64 p_id) const {
  if (p_id == 0) {
    return nullptr;
  }

  const auto it = m_items.constFind(p_id);
  if (it == m_items.constEnd()) {
    return nullptr;
  }

  return qobject_cast<TablePreviewWidget *>(it.value().m_widget.data());
}

quint64 InteractivePreviewHost::focusDomainFor(QWidget *p_focus) const {
  const quint64 id = identityForFocusWidget(p_focus);
  if (id != 0) {
    return id;
  }

  // The published status widget - a Vi command bar, in practice - is mounted
  // in the EDITOR's status slot, so it is not a descendant of the preview
  // widget and the lookup above cannot see it. It is nonetheless part of the
  // sheet's focus domain: naive "focus left the sheet" logic would restore the
  // editor's mode and its own status widget out from under the bar the user is
  // typing a ':' command into.
  if (m_inputModeStatusOwnerId != 0 && p_focus && m_publishedStatusHostWidget) {
    QWidget *host = m_publishedStatusHostWidget.data();
    // A history completion popup is a top-level view whose focus proxy is
    // the prompt. It must not unmount the prompt out from under the user.
    QWidget *proxy = p_focus->window()->focusProxy();
    if (host == p_focus || host->isAncestorOf(p_focus) || (proxy && host->isAncestorOf(proxy))) {
      return m_inputModeStatusOwnerId;
    }
  }

  return 0;
}

void InteractivePreviewHost::publishInputModeStatusWidget(quint64 p_id) {
  auto *widget = tableWidgetOf(p_id);
  QSharedPointer<InputModeStatusWidget> statusWidget;
  if (widget) {
    statusWidget = widget->inputModeStatusWidget();
  }

  if (statusWidget == m_publishedStatusWidget) {
    // Same widget; only the ownership record can have moved.
    m_inputModeStatusOwnerId = statusWidget ? p_id : 0;
    return;
  }

  disconnect(m_publishedStatusFocusConnection);
  m_publishedStatusWidget = statusWidget;
  m_inputModeStatusOwnerId = statusWidget ? p_id : 0;
  m_publishedStatusHostWidget =
      statusWidget ? statusWidget->widget().data() : static_cast<QWidget *>(nullptr);

  if (statusWidget) {
    // The editor's own "the status widget lost the focus -> focus me" wiring
    // is suppressed while an override is installed, precisely so this one can
    // send the focus back into the cell instead.
    m_publishedStatusFocusConnection =
        connect(statusWidget.data(), &InputModeStatusWidget::focusOut, this, [this, p_id]() {
          if (auto *owner = tableWidgetOf(p_id)) {
            owner->focusSheet();
          } else if (m_textEdit) {
            m_textEdit->setFocus();
          }
        });
  }

  if (m_editor) {
    // Publishing is also what UNPARENTS the outgoing widget, which the
    // outgoing mode's destructor asserts on - hence this being reachable from
    // the sheet's own inputModeStatusWidgetChanged, emitted while that mode is
    // still alive.
    m_editor->overrideInputModeStatusWidget(statusWidget);
  }
}

void InteractivePreviewHost::applyFocusDomain(QWidget *p_now) {
  const quint64 domain = focusDomainFor(p_now);
  if (domain == m_focusDomainId) {
    return;
  }

  const quint64 previous = m_focusDomainId;
  m_focusDomainId = domain;

  // The status slot follows the domain. Qt delivers FocusOut before FocusIn,
  // so a sheet A -> sheet B move has already run A's own focus-loss - its
  // preedit is committed and its undo step closed - by the time this runs.
  publishInputModeStatusWidget(domain);

  auto editorMode = m_editor ? m_editor->getInputMode() : QSharedPointer<AbstractInputMode>();
  if (!editorMode) {
    return;
  }

  if (previous == 0 && domain != 0) {
    // VTextEditor::focusOutEvent() does NOT fire for an editor -> sheet move:
    // the sheet lives inside the editor's own viewport. This is the only thing
    // which tells the editor's mode it is no longer the one being typed into.
    editorMode->focusOut();
    return;
  }

  if (previous != 0 && domain == 0 && m_textEdit && p_now &&
      (p_now == m_textEdit || m_textEdit->isAncestorOf(p_now))) {
    // Only when the focus really landed back on the editor. Moving to another
    // window leaves both modes alone.
    editorMode->focusIn();
  }
}

QFont InteractivePreviewHost::editorFont() const {
  QFont font = m_textEdit ? m_textEdit->font() : QApplication::font();

  auto theme = m_editor ? m_editor->theme() : nullptr;
  if (!theme) {
    return font;
  }

  // The generic text style, which MarkdownEditorConfig::overrideTextStyle()
  // has already replaced with the Markdown variant where the theme defines
  // one. This is the same style the editor itself is rendered with.
  const auto &fmt = theme->editorStyle(Theme::EditorStyle::Text);

  // Mirror VTextEditor::updateFromConfig(): the theme has already selected one
  // family, and that same value is what the editor's style sheet declares.
  // Deriving it a second way here is how the measured font and the painted
  // font drift apart.
  if (!fmt.m_fontFamily.isEmpty()) {
    font.setFamily(fmt.m_fontFamily);
  }

  // Follow the editor's zoom instead of the theme's base size.
  const int pointSize = m_editor->editorFontPointSize();
  if (pointSize > 0) {
    font.setPointSize(pointSize);
  } else if (fmt.m_fontPointSize > 0) {
    font.setPointSize(fmt.m_fontPointSize);
  }

  return font;
}

void InteractivePreviewHost::applyEditorFont() {
  if (!m_textEdit) {
    return;
  }

  const QFont font = editorFont();
  for (auto it = m_items.begin(); it != m_items.end(); ++it) {
    auto &item = it.value();

    // An UNREALIZED item has no widget to push the font onto, but its band is
    // an ESTIMATE computed from that font, so it is just as stale as a real
    // measurement would be. Skipping it here - which is what a plain
    // "no widget, nothing to do" would do - leaves a reservation sized for the
    // old font distorting the document height, the scrollbar range and the
    // viewport-demand decisions made from them, until something else happens
    // to realize it.
    if (item.m_widget.isNull()) {
      if (item.m_sizeIsEstimate) {
        item.m_measureDirty = true;
      }
      continue;
    }

    if (item.m_widget->font() == font) {
      continue;
    }

    qCDebug(previewHostLog) << "pushing the editor font" << font.families() << font.pointSize()
                            << "onto item" << item.m_id;
    item.m_widget->setFont(font);
    // Everything about the measurement is font derived.
    item.m_measureDirty = true;
  }
}

void InteractivePreviewHost::publishCounters() {
  setProperty(c_previewsBoundProperty, m_previewsBound);
  setProperty(c_widgetsRealizedProperty, m_widgetsRealized);
  setProperty(c_widgetsDestroyedProperty, m_widgetsDestroyed);
  setProperty(c_publishesProperty, m_publishes);
  setProperty(c_geometrySetCallsProperty, m_geometrySetCalls);
  setProperty(c_identityFallbackHitsProperty, m_identityFallbackHits);
  setProperty(c_rebuildAllsProperty, m_rebuildAlls);
  setProperty(c_measurementsProperty, m_measurements);
  setProperty(c_tableCellsBuiltProperty, static_cast<qulonglong>(tablePreviewCellsBuilt()));
  setProperty(c_snippetParsesProperty, static_cast<qulonglong>(md::inlineSnippetParseCount()));
  m_publishedGeometrySetCalls = m_geometrySetCalls;
}

void InteractivePreviewHost::resetCounters() {
  m_previewsBound = 0;
  m_widgetsRealized = 0;
  m_widgetsDestroyed = 0;
  m_publishes = 0;
  m_geometrySetCalls = 0;
  m_identityFallbackHits = 0;
  m_rebuildAlls = 0;
  m_measurements = 0;
  resetTablePreviewCellsBuilt();
  md::resetInlineSnippetParseCount();
  // Forces the next publication through: the skip guard compares against this.
  m_publishedGeometrySetCalls = -1;
  publishCounters();
}

bool InteractivePreviewHost::event(QEvent *p_event) {
  // The reset half of the counter protocol. publishCounters() writes the
  // counter properties from here too, so only the reset name is acted on -
  // anything else would recurse.
  if (p_event->type() == QEvent::DynamicPropertyChange) {
    auto *ev = static_cast<QDynamicPropertyChangeEvent *>(p_event);
    // Compared against a shared constant rather than a QByteArray built per
    // event: publishCounters() writes nine properties, each of which lands
    // here, and constructing a name on every one of them would put a strlen
    // and a heap allocation on the counter path.
    static const QByteArray c_resetName(c_countersResetProperty);
    if (ev->propertyName() == c_resetName) {
      // Clear the request before resetting, so writing the SAME value again is
      // still a property change and still delivers an event. Without this the
      // second reset in a row is silently a no-op - Qt only notifies on a
      // change - and every measurement window after the first would be
      // contaminated by the one before it.
      //
      // The clearing write is itself a DynamicPropertyChange on this name and
      // re-enters here; the invalid guard below is what terminates that.
      if (!property(c_countersResetProperty).isValid()) {
        return QObject::event(p_event);
      }

      setProperty(c_countersResetProperty, QVariant());
      resetCounters();
    }
  }

  return QObject::event(p_event);
}

void InteractivePreviewHost::publish() {
  // Whatever asked for a publication has been served by this run.
  m_publishPending = false;
  ++m_publishes;

  if (m_tableFactory) {
    bool tableStyleChanged =
        m_tableFactory->setSyntaxStyles(m_editor->getHighlighter()->getSyntaxStyles(),
                                        m_editor->getHighlighter()->documentParseOptions());
    if (m_editor && m_editor->theme()) {
      tableStyleChanged |= m_tableFactory->setHeaderFormat(
          m_editor->theme()->editorStyle(Theme::TableHeader).toTextCharFormat());
    }
    if (tableStyleChanged) {
      for (auto &item : m_items) {
        if (qobject_cast<TablePreviewWidget *>(item.m_widget.data())) {
          item.m_measureDirty = true;
        }
      }
    }
  }
  applyReadOnly();

  QVector<TextDocumentLayout::WidgetPreviewSpec> specs;
  QVector<TextDocumentLayout::PreviewClaim> claims;
  specs.reserve(m_items.size());
  claims.reserve(m_items.size());

  const qreal availableWidth = m_layout->availableContentWidth();

  for (auto it = m_items.begin(); it != m_items.end(); ++it) {
    auto &item = it.value();
    // Deliberately NOT gated on m_widget any more. A bound item without a
    // widget still owns a band - that reservation is what holds the document
    // layout stable until the widget is built, and without it an unrealized
    // element would be invisible to the layout, unclaimed, and rendered twice.
    if (!item.m_preview) {
      continue;
    }

    const int start = item.m_anchor.selectionStart();
    const int end = item.m_anchor.selectionEnd();
    if (start < 0 || end <= start) {
      continue;
    }

    TextDocumentLayout::WidgetPreviewSpec spec;
    spec.m_id = item.m_id;
    spec.m_startPos = start;
    spec.m_endPos = end;
    spec.m_placement = item.m_preview->placement();
    spec.m_typeOrder = typeOrder(item.m_preview->type());

    // Re-measuring is expensive, so only do it when the widget asked for a new
    // layout or the width it will be given changed.
    const qreal widthBasis = widthBasisFor(item, availableWidth);

    if (item.m_measureDirty || !qFuzzyCompare(item.m_measuredWidthBasis + 1, widthBasis + 1)) {
      ++m_measurements;
      if (item.m_widget) {
        item.m_measuredSize = preferredSize(item.m_widget.data(), spec.m_placement, start, end);
        item.m_sizeIsEstimate = false;
      } else {
        const QSizeF estimate = estimatedSize(item, widthBasis);
        if (estimate.isValid()) {
          item.m_measuredSize = estimate;
          item.m_sizeIsEstimate = true;
        } else {
          // The estimator changed its mind - a factory was swapped out, or the
          // snapshot grew past what it is willing to predict. Keep the last
          // band rather than publishing a zero-height one, and let the scroll
          // pass realize the item, which replaces the estimate with a real
          // measurement.
          qCDebug(previewLayoutLog)
              << "item" << item.m_id << "has no estimate any more; keeping the last band";
        }
      }

      // Store the input constraint, which is what the guard is keyed on. The
      // width preferredSize() derives is the widget's own, so caching that
      // instead would never compare equal and the measurement would re-run on
      // every publish.
      item.m_measuredWidthBasis = widthBasis;
      item.m_measureDirty = false;

      qCDebug(previewLayoutLog) << "measured item" << item.m_id
                                << previewTypeName(item.m_preview->type()) << "->"
                                << item.m_measuredSize << "at width basis" << widthBasis
                                << (item.m_sizeIsEstimate ? "(estimate)" : "");
    }

    spec.m_width = item.m_measuredSize.width();
    spec.m_height = item.m_measuredSize.height();
    specs.append(spec);

    TextDocumentLayout::PreviewClaim claim;
    claim.m_startPos = start;
    claim.m_endPos = end;
    claim.m_type = item.m_preview->type();
    claims.append(claim);
  }

  std::sort(claims.begin(), claims.end());
  std::sort(specs.begin(), specs.end(),
            [](const TextDocumentLayout::WidgetPreviewSpec &p_a,
               const TextDocumentLayout::WidgetPreviewSpec &p_b) { return p_a.m_id < p_b.m_id; });

  // Establish claims before the reservation relayout so no element is ever
  // rendered twice.
  qCDebug(previewLayoutLog) << "publishing" << specs.size() << "reservation(s) and" << claims.size()
                            << "claim(s), available width" << availableWidth;
  for (const auto &spec : specs) {
    qCDebug(previewLayoutLog) << "  spec" << spec.m_id << "[" << spec.m_startPos << ","
                              << spec.m_endPos << ") placement"
                              << previewPlacementName(spec.m_placement) << "size" << spec.m_width
                              << "x" << spec.m_height;
  }

  m_geometrySynced = false;
  m_layout->setPreviewClaims(claims);
  m_layout->setWidgetPreviews(specs);

  // Both relayouts emit widgetPreviewGeometryChanged when anything moved,
  // which is connected directly and has therefore already run the sync. Only
  // the unchanged case still needs one, and that is the case where a full
  // second pass would be pure waste.
  if (!m_geometrySynced) {
    syncWidgetGeometry();
  }

  // The previews the layout now holds are the ones the fold decision is made
  // from, so this is the point where a re-evaluation is owed.
  scheduleFoldRefresh();

  publishCounters();
}

void InteractivePreviewHost::syncWidgetGeometry() {
  if (isBlocked()) {
    // Deliberately without setting m_geometrySynced: publish()'s synchronous
    // fallback has to still run once the pass it is nested in has unwound,
    // otherwise no geometry would be applied for this publication at all.
    m_geometrySyncPending = true;
    qCDebug(previewLayoutLog) << "geometry sync deferred, layout busy" << m_layout->isBusy()
                              << "block depth" << m_blockDepth;
    scheduleOwedWork();
    return;
  }

  m_geometrySyncPending = false;
  // A full sync ends in a scroll apply of its own.
  m_scrollApplyPending = false;
  syncWidgetGeometryImpl();
}

void InteractivePreviewHost::syncWidgetGeometryImpl() {
  auto *vp = viewport();
  if (!vp) {
    return;
  }

  // setGeometryContext() below is delivered synchronously to application code,
  // which may request a source replacement from it while no layout pass is
  // running. That request has to be postponed too, and this is the only edge
  // which marks it.
  BlockGuard guard(this, BlockGuard::Reason::GeometryApply);

  m_geometrySynced = true;

  const qreal availableWidth = m_layout->availableContentWidth();
  applyReadOnly();

  qCDebug(previewLayoutLog) << "syncing" << m_items.size() << "item(s), available width"
                            << availableWidth << "enabled" << m_enabled;

  for (auto it = m_items.begin(); it != m_items.end(); ++it) {
    auto &item = it.value();

    // The rect is stored for EVERY bound item, before any branch on widget
    // presence. It is what the scroll pass decides realization from, so an
    // unrealized item without one would never be discovered and would stay
    // invisible forever.
    const QRectF docRect = m_layout->widgetPreviewRect(item.m_id);
    item.m_documentRect = m_enabled ? docRect : QRectF();

    // Everything below this point talks to a widget or to the context a widget
    // reads, so it is skipped while the item is unrealized.
    if (!item.m_widget) {
      continue;
    }

    if (item.m_context) {
      if (item.m_documentRect.isNull()) {
        item.m_context->setGeometryContext(QRectF(), QRectF(), vp->size(), QRectF());
      } else {
        const int start = item.m_anchor.selectionStart();
        const int end = item.m_anchor.selectionEnd();
        const QRectF available(docRect.left(), docRect.top(),
                               availableWidth > 0 ? availableWidth : docRect.width(),
                               docRect.height());

        // See ActiveItem::m_sourceTextRect: this union over every visual line
        // of the source is the expensive part of the pass, and it can only
        // have moved if the reserved band or the tracked range moved.
        if (start != item.m_sourceRectStart || end != item.m_sourceRectEnd ||
            docRect != item.m_sourceRectBand) {
          item.m_sourceTextRect = m_layout->sourceTextRect(start, end);
          item.m_sourceRectStart = start;
          item.m_sourceRectEnd = end;
          item.m_sourceRectBand = docRect;
        }

        item.m_context->setGeometryContext(item.m_sourceTextRect, available, vp->size(), docRect);

        // The band is reserved outside the source text, so any real overlap
        // means the published rect and the block offsets disagree - which is
        // exactly what "the preview is painted on top of the markdown" looks
        // like. Reported unconditionally because it is never expected.
        const QRectF overlap = item.m_sourceTextRect.intersected(docRect);
        if (overlap.width() > 1 && overlap.height() > 1) {
          qCWarning(previewLayoutLog)
              << "preview" << item.m_id << previewTypeName(item.m_preview->type())
              << "overlaps its own source text by" << overlap << ": widget at" << docRect
              << "source at" << item.m_sourceTextRect;
        }
      }
    }

    qCDebug(previewLayoutLog) << "  synced item" << item.m_id << "doc rect" << item.m_documentRect
                              << "source rect" << item.m_sourceTextRect;
  }

  // The rectangles are settled now, so this is the one point where the
  // band-ordered placement index is rebuilt. Doing it here rather than per
  // scroll tick is what turns the placement pass from O(N) into
  // O(log N + visible + just-exited).
  rebuildGeometryOrder();

  applyScrollOffsetImpl();
}

void InteractivePreviewHost::applyScrollOffset() {
  if (isBlocked()) {
    m_scrollApplyPending = true;
    qCDebug(previewLayoutLog) << "scroll apply deferred, layout busy" << m_layout->isBusy()
                              << "block depth" << m_blockDepth;
    scheduleOwedWork();
    return;
  }

  m_scrollApplyPending = false;
  applyScrollOffsetImpl();
}

bool InteractivePreviewHost::realizeVisibleItems() {
  auto *vp = viewport();
  if (!vp || !m_enabled) {
    return false;
  }

  if (isBlocked()) {
    qCDebug(previewLayoutLog) << "realization deferred, host blocked";
    // Realization runs four application callbacks and must never happen while
    // a layout pass or the geometry guard is on the stack - which it always is
    // when this is reached as the tail of syncWidgetGeometryImpl(). Owe a
    // scroll apply instead and let the placement below run with the bands the
    // sync just computed; the drain re-runs this pass on a clean stack, and
    // that is where the widgets are actually built.
    m_scrollApplyPending = true;
    scheduleOwedWork();
    return false;
  }

  auto *vbar = m_textEdit ? m_textEdit->verticalScrollBar() : nullptr;
  const qreal vScroll = vbar ? vbar->value() : 0;
  const qreal viewportHeight = vp->height();

  // A hidden or zero-height viewport shows nothing, so it demands nothing.
  //
  // Realizing everything here would be the easy answer, and it is the wrong
  // one: an editor in a background tab is hidden, and building every sheet in
  // it is exactly the cost this whole change exists to remove. The items stay
  // bound - they keep their reserved bands, they still fold their source, and
  // previewedRanges() still reports them - and the viewport's Show event
  // (eventFilter()) is what schedules the pass that realizes them.
  if (!vp->isVisible() || viewportHeight <= 0) {
    return false;
  }

  // One viewport height of slack above and below, so an item is built before
  // it is scrolled into view rather than as it appears.
  const qreal bandTop = vScroll - viewportHeight;
  const qreal bandBottom = vScroll + 2 * viewportHeight;

  // Collect first, realize afterwards: realizeItem() runs application
  // callbacks which can insert into and erase from m_items, and iterating
  // across that is undefined.
  //
  // Binary searched over the unrealized index rather than walked over the item
  // hash. In a large document the unrealized items ARE the large population -
  // that is the point of the design - so a full scan here would reintroduce
  // the O(N)-per-scroll-tick cost the indices exist to remove.
  QVector<quint64> candidates;
  const auto first =
      std::lower_bound(m_realizationOrder.constBegin(), m_realizationOrder.constEnd(), bandTop,
                       [](const GeometryEntry &p_entry, qreal p_value) {
                         return p_entry.m_maxBottomSoFar < p_value;
                       });

  for (auto it = first; it != m_realizationOrder.constEnd(); ++it) {
    if (it->m_top > bandBottom) {
      // Tops are sorted, so nothing further down can intersect either.
      break;
    }

    // The index is rebuilt per geometry sync, so an entry can name an item
    // which has since been realized or removed. Both are skipped.
    const auto item = m_items.constFind(it->m_id);
    if (item == m_items.constEnd() || item.value().m_widget ||
        item.value().m_documentRect.isNull()) {
      continue;
    }

    candidates.append(it->m_id);
  }

  if (candidates.isEmpty()) {
    return false;
  }

  qCDebug(previewLayoutLog) << "realization pass:" << candidates.size()
                            << "candidate(s), viewport height" << viewportHeight << "scroll"
                            << vScroll;

  qreal delta = 0;
  bool changedAny = false;
  for (quint64 id : candidates) {
    // Re-resolved every iteration: a previous realization's callbacks may have
    // torn this item down.
    auto it = m_items.constFind(id);
    if (it == m_items.constEnd() || it.value().m_widget) {
      continue;
    }

    const QSizeF estimate = it.value().m_measuredSize;
    const QRectF band = it.value().m_documentRect;

    const RealizeOutcome outcome = realizeItem(id);
    if (outcome == RealizeOutcome::StillBound) {
      // The attempt failed and left the item exactly as it was: a callback
      // destroyed its context, or the widget destroyed itself while being
      // parented. NOTHING changed, so nothing may be owed for it.
      //
      // Counting this as a change is an infinite loop, not a wasted frame: the
      // publication it would owe drains into another scroll pass, which
      // re-collects this same in-band candidate and fails identically, forever.
      // The item keeps its estimated band and is retried when something else
      // legitimately re-runs the pass.
      qCDebug(previewLayoutLog) << "item" << id << "could not be realized; leaving it bound";
      continue;
    }

    if (outcome == RealizeOutcome::Removed) {
      // Declined by every factory, or torn down by a callback. The item set
      // changed, so the publication below has to observe it - but there is no
      // widget to measure and no band displacement to compensate for.
      changedAny = true;
      continue;
    }

    changedAny = true;

    // Measure the real widget against the same width basis the estimate used,
    // so the correction below is the real difference and not the difference
    // plus a relayout the publication has not performed yet.
    //
    // preferredSize() calls sizeHint(), preferredWidthFraction() and
    // heightForWidth() - all application code - so it is guarded, and NOTHING
    // is resolved into a reference across it.
    QSizeF real;
    QPointer<PreviewWidget> widget;
    PreviewPlacement placement = PreviewPlacement::BlockAfterSource;
    int start = 0;
    int end = 0;
    {
      const auto live = m_items.constFind(id);
      if (live == m_items.constEnd() || !live.value().m_widget || !live.value().m_preview) {
        continue;
      }

      widget = live.value().m_widget;
      placement = live.value().m_preview->placement();
      start = live.value().m_anchor.selectionStart();
      end = live.value().m_anchor.selectionEnd();
    }

    {
      BlockGuard guard(this, BlockGuard::Reason::FactoryCallback);
      ++m_measurements;
      real = preferredSize(widget.data(), placement, start, end);
    }

    // Re-resolved after the measurement, for the same reason as above.
    auto live = m_items.find(id);
    if (live == m_items.end() || widget.isNull() || live.value().m_widget != widget.data()) {
      continue;
    }

    live.value().m_measuredSize = real;
    // The SAME rule publish() uses, through the same helper: this stores a
    // basis and then clears m_measureDirty, so a basis that did not describe
    // this measurement would suppress the correction that would have fixed it.
    live.value().m_measuredWidthBasis =
        widthBasisFor(live.value(), m_layout->availableContentWidth());
    live.value().m_measureDirty = false;
    live.value().m_sizeIsEstimate = false;

    // Only an item ENTIRELY above the viewport top displaces what the user is
    // looking at. One straddling the top grows downwards from a fixed top
    // edge, and one below the top moves nothing above it. An item with no band
    // yet is not on screen at all, so it displaces nothing either.
    if (!band.isNull() && band.bottom() <= vScroll) {
      delta += real.height() - estimate.height();
    }
  }

  if (!changedAny) {
    return false;
  }

  // The new heights only reach the document through a publication and the
  // relayout it triggers, which moves every later block offset and the
  // scrollbar range. Correcting the bar here would clamp against the OLD
  // range and would re-enter valueChanged while the geometry guard is held.
  m_publishPending = true;
  if (!qFuzzyIsNull(delta)) {
    m_realizationCompensationDelta += delta;
    // The value the correction was computed against. If the viewport has moved
    // by the time it is applied - a callback scrolled, or the user did - the
    // delta describes a displacement of a position nobody is looking at any
    // more, and applying it would move the view for no reason.
    if (!m_realizationCompensationPending) {
      m_realizationCompensationOrigin = qRound(vScroll);
    }
    m_realizationCompensationPending = true;
  }

  scheduleOwedWork();

  qCDebug(previewLayoutLog) << "realization pass settled;" << candidates.size()
                            << "candidate(s), scrollbar owes" << delta << "px";
  return true;
}

void InteractivePreviewHost::applyRealizationScrollCompensation() {
  m_realizationCompensationPending = false;

  const qreal delta = m_realizationCompensationDelta;
  const int origin = m_realizationCompensationOrigin;
  m_realizationCompensationDelta = 0;

  auto *vbar = m_textEdit ? m_textEdit->verticalScrollBar() : nullptr;
  if (!vbar || qFuzzyIsNull(delta)) {
    return;
  }

  // The correction describes how far the content ABOVE a particular viewport
  // position moved. If the viewport is no longer at that position - a factory
  // callback scrolled, or the user did while the publication was in flight -
  // the delta is about a place nobody is looking at any more, and applying it
  // would yank the view away from wherever they went. A newer scroll always
  // wins over an older correction; the realization it belonged to has already
  // been published, so nothing is left inconsistent by dropping it.
  if (vbar->value() != origin) {
    qCDebug(previewLayoutLog) << "dropping a" << delta
                              << "px realization correction: the viewport moved from" << origin
                              << "to" << vbar->value() << "while it was owed";
    return;
  }

  // Clamped against the range the relayout has SINCE produced, which is the
  // whole reason this runs from the drain and not from the scroll pass. An
  // unclamped setValue() would be silently clamped by QScrollBar anyway, but
  // the clamp has to be visible here: it is what makes "the document got
  // shorter than the correction" a no-op instead of a jump to the end.
  const int target = qBound(vbar->minimum(), qRound(origin + delta), vbar->maximum());
  if (target == vbar->value()) {
    return;
  }

  qCDebug(previewLayoutLog) << "compensating the scrollbar by" << delta << "px:" << vbar->value()
                            << "->" << target;
  vbar->setValue(target);
}

// Sort by band top with the identity as a stable tie-breaker, then turn the
// bottoms into a running maximum.
//
// The running maximum is what makes a binary search sound: bottoms are NOT
// monotonic in top order - two previews sharing one inline band, or a tall
// band followed by a short one, both break it - so searching the bottoms
// directly would skip entries that do intersect.
void InteractivePreviewHost::finalizeGeometryIndex(QVector<GeometryEntry> &p_entries) {
  std::sort(p_entries.begin(), p_entries.end(),
            [](const GeometryEntry &p_a, const GeometryEntry &p_b) {
              if (!qFuzzyCompare(p_a.m_top + 1, p_b.m_top + 1)) {
                return p_a.m_top < p_b.m_top;
              }
              return p_a.m_id < p_b.m_id;
            });

  qreal running = -std::numeric_limits<qreal>::max();
  for (auto &entry : p_entries) {
    running = qMax(running, entry.m_maxBottomSoFar);
    entry.m_maxBottomSoFar = running;
  }
}

void InteractivePreviewHost::rebuildGeometryOrder() {
  m_geometryOrder.clear();
  m_realizationOrder.clear();
  m_geometryOrder.reserve(m_items.size());
  m_realizationOrder.reserve(m_items.size());

  for (auto it = m_items.constBegin(); it != m_items.constEnd(); ++it) {
    const auto &item = it.value();
    // A null band means "nowhere" - folded, disabled, or not laid out. Neither
    // pass has anything to do with such an item: it is never placed, and a
    // collapsed band is never a reason to build a widget.
    if (item.m_documentRect.isNull()) {
      continue;
    }

    GeometryEntry entry;
    entry.m_top = item.m_documentRect.top();
    entry.m_maxBottomSoFar = item.m_documentRect.bottom();
    entry.m_id = item.m_id;

    // Two disjoint indices, one per pass. See m_realizationOrder.
    if (item.m_widget) {
      m_geometryOrder.append(entry);
    } else {
      m_realizationOrder.append(entry);
    }
  }

  finalizeGeometryIndex(m_geometryOrder);
  finalizeGeometryIndex(m_realizationOrder);

  m_geometryOrderDirty = false;
}

void InteractivePreviewHost::forgetGeometryOrderEntry(quint64 p_id) {
  // A bulk teardown has already invalidated both indices wholesale, so there is
  // nothing to scan. This is what keeps removeAllItems() linear: without it,
  // removing N items would scan and shift an N-element vector N times.
  if (m_geometryOrderDirty) {
    return;
  }

  m_placedIds.remove(p_id);

  for (int i = 0; i < m_geometryOrder.size(); ++i) {
    if (m_geometryOrder.at(i).m_id == p_id) {
      m_geometryOrder.remove(i);
      return;
    }
  }

  for (int i = 0; i < m_realizationOrder.size(); ++i) {
    if (m_realizationOrder.at(i).m_id == p_id) {
      m_realizationOrder.remove(i);
      return;
    }
  }
}

void InteractivePreviewHost::applyScrollOffsetImpl() {
  auto *vp = viewport();
  if (!vp) {
    return;
  }

  // Phase one of the two-phase realization protocol: build the widgets the
  // viewport now needs. Done BEFORE the guard is taken, because realizeItem()
  // runs application callbacks which must be free to touch the document, and
  // because a realization invalidates the very rectangles the placement below
  // would use - the new heights only reach them through the publication it
  // owes. Bailing out here is not a lost frame: the owed-work drain re-runs
  // this pass against the settled geometry.
  if (realizeVisibleItems()) {
    return;
  }

  // hide(), show() and setGeometry() are delivered synchronously to the
  // widgets, and hiding a focused sheet makes it write its pending edit back
  // from inside this call. That is also why the "just exited" hides below stay
  // inside this one guard rather than being deferred.
  BlockGuard guard(this, BlockGuard::Reason::GeometryApply);

  // Everything below is scroll dependent only; the document rectangles were
  // computed by the last syncWidgetGeometry().
  const int hScroll = m_textEdit && m_textEdit->horizontalScrollBar()
                          ? m_textEdit->horizontalScrollBar()->value()
                          : 0;
  const int vScroll =
      m_textEdit && m_textEdit->verticalScrollBar() ? m_textEdit->verticalScrollBar()->value() : 0;
  const QRect viewportRect(QPoint(0, 0), vp->size());

  // The document interval worth positioning: the viewport plus one viewport
  // height of margin either side, so a widget is already at its coordinates
  // when it is scrolled into view rather than jumping there.
  const qreal margin = qMax<qreal>(vp->height(), 1);
  const qreal intervalTop = vScroll - margin;
  const qreal intervalBottom = vScroll + vp->height() + margin;

  // First entry whose prefix-maximum bottom reaches the interval. Everything
  // before it ends above the interval and cannot intersect it.
  const auto first = std::lower_bound(m_geometryOrder.constBegin(), m_geometryOrder.constEnd(),
                                      intervalTop, [](const GeometryEntry &p_entry, qreal p_value) {
                                        return p_entry.m_maxBottomSoFar < p_value;
                                      });

  QSet<quint64> placed;
  for (auto it = first; it != m_geometryOrder.constEnd(); ++it) {
    if (it->m_top > intervalBottom) {
      // Tops are sorted, so nothing further down can intersect either.
      break;
    }

    auto item = m_items.find(it->m_id);
    if (item == m_items.end() || !item.value().m_widget || item.value().m_documentRect.isNull()) {
      continue;
    }

    auto &live = item.value();
    const QRect targetRect = live.m_documentRect.translated(-hScroll, -vScroll).toAlignedRect();
    live.m_widget->setGeometry(targetRect);
    ++m_geometrySetCalls;

    if (targetRect.intersects(viewportRect)) {
      live.m_widget->show();
      placed.insert(it->m_id);
    } else {
      live.m_widget->hide();
    }
  }

  // Whatever was visible last time and is not now has to be hidden explicitly,
  // or it stays painted at the coordinates it was last given. This is the
  // "just exited" half of the cost, and it is proportional to what moved, not
  // to the number of items in the document.
  for (quint64 id : m_placedIds) {
    if (placed.contains(id)) {
      continue;
    }

    auto item = m_items.constFind(id);
    if (item != m_items.constEnd() && item.value().m_widget) {
      item.value().m_widget->hide();
    }
  }

  m_placedIds = placed;

  // Only when this pass actually placed something. This is the per-scroll-tick
  // path, and nine QVariant allocations plus nine synchronous property-change
  // dispatches on a tick that moved nothing would be diagnostics paying
  // themselves out of the budget the placement index exists to save. Skipping
  // it entirely is not an option: pure scrolling owes no work, so no drain runs
  // and nothing else would ever publish them.
  if (m_geometrySetCalls != m_publishedGeometrySetCalls) {
    publishCounters();
  }
}

bool InteractivePreviewHost::eventFilter(QObject *p_obj, QEvent *p_event) {
  // The viewport becoming visible is the demand edge for a hidden editor.
  //
  // While the viewport is hidden realizeVisibleItems() builds nothing - a
  // background tab must not pay for widgets nobody can see - so without this
  // an editor shown for the first time, or a tab brought to the front, would
  // display reserved bands with no sheets in them until the user happened to
  // scroll.
  if (p_event->type() == QEvent::Show && m_textEdit && p_obj == m_textEdit->viewport()) {
    m_scrollApplyPending = true;
    scheduleOwedWork();
    return QObject::eventFilter(p_obj, p_event);
  }

  if (p_obj == m_textEdit) {
    // QTextEdit::setReadOnly() emits no signal and touches no document, so
    // nothing else would ever re-run the read-only push. Without this a sheet
    // keeps its edit triggers for the whole read-only session and silently
    // swallows edits the host then rejects.
    if (p_event->type() == QEvent::ReadOnlyChange) {
      applyReadOnly();
      applyEditorFont();
      return QObject::eventFilter(p_obj, p_event);
    }

    // A theme change repaints the previews with a new font, so they have to be
    // re-measured against it.
    if (p_event->type() == QEvent::FontChange) {
      applyEditorFont();
      schedulePublish();
      return QObject::eventFilter(p_obj, p_event);
    }
  }

  if (p_event->type() == QEvent::LayoutRequest) {
    // LayoutRequest is posted, not sent, so it cannot be filtered by a flag
    // held across setGeometry(). Instead just invalidate the measurement: if
    // the preferred size did not actually change, setWidgetPreviews() sees an
    // unchanged spec set and the pass stops there.
    auto widget = qobject_cast<PreviewWidget *>(p_obj);
    if (widget) {
      for (auto it = m_items.begin(); it != m_items.end(); ++it) {
        if (it.value().m_widget.data() == widget) {
          it.value().m_measureDirty = true;
          schedulePublish();
          break;
        }
      }
    }
  }

  return QObject::eventFilter(p_obj, p_event);
}

// ---------------------------------------------------------------------------
// Replacement
// ---------------------------------------------------------------------------

void InteractivePreviewHost::finishReplacement(PreviewWidgetContext *p_context,
                                               PreviewReplacementResult &p_result,
                                               PreviewReplacementResult::Status p_status,
                                               const QString &p_diagnostic) {
  p_result.setStatus(p_status);
  p_result.setDiagnostic(p_diagnostic);

  // One line per request outcome, so a rejected rewrite is never silent.
  if (p_status == PreviewReplacementResult::Accepted) {
    qCDebug(previewReplaceLog) << "  ->" << statusName(p_status);
  } else if (p_status == PreviewReplacementResult::Deferred) {
    // An expected outcome, not a rejection: nothing was touched and the
    // request is retried.
    qCDebug(previewReplaceLog) << "  ->" << statusName(p_status) << ":" << p_diagnostic;
  } else {
    qCWarning(previewReplaceLog) << "replacement rejected for identity" << p_result.identity()
                                 << "-" << statusName(p_status) << ":" << p_diagnostic;
  }

  if (p_context) {
    p_context->notifyReplacementFinished(p_result);
  }
}

// Whether the reconstructed table matches the container prefixes of the
// snapshot it replaces, row for row. TablePreview::rowPrefixes() holds the
// header prefix followed by one prefix per body row; the delimiter row's
// prefix is stored separately.
//
// MARKDOWN -> MARKDOWN only: it requires at least two rows and reads row 1 as
// the delimiter row, which is a pipe-table shape no HTML table has. The four
// syntax transitions are dispatched by tableTransitionAccepted() below.
static bool markdownTablePrefixesMatch(const QSharedPointer<const TablePreview> &p_original,
                                       const md::TableElement &p_candidate) {
  const auto &rowPrefixes = p_original->rowPrefixes();
  if (rowPrefixes.isEmpty() || p_candidate.m_rows.size() < 2) {
    return false;
  }

  if (p_candidate.m_rows[0].m_prefix != rowPrefixes.first() ||
      p_candidate.m_rows[1].m_prefix != p_original->delimiterPrefix()) {
    return false;
  }

  for (int i = 2; i < p_candidate.m_rows.size(); ++i) {
    // Candidate row i is body row i - 1 of the snapshot. Rows beyond the
    // snapshot must continue the last known body prefix.
    const int originalIdx = i - 1;
    const QString expected =
        originalIdx < rowPrefixes.size()
            ? rowPrefixes[originalIdx]
            : (rowPrefixes.size() > 1 ? rowPrefixes.last() : p_original->delimiterPrefix());
    if (p_candidate.m_rows[i].m_prefix != expected) {
      return false;
    }
  }

  return true;
}

// Whether every container prefix of a snapshot is empty, i.e. the table sits at
// the top level.
static bool allPrefixesEmpty(const QSharedPointer<const TablePreview> &p_original) {
  if (!p_original->delimiterPrefix().isEmpty()) {
    return false;
  }
  for (const auto &prefix : p_original->rowPrefixes()) {
    if (!prefix.isEmpty()) {
      return false;
    }
  }
  return true;
}

// The (original syntax -> candidate syntax) transition matrix.
//
// A write-back may change a table's SYNTAX without changing its element type,
// so the prefix check cannot be a single pipe-table-shaped function any more.
// Each case is deliberately explicit:
//
// - Markdown -> Markdown: the historical delimiter/prefix logic, verbatim.
//
// - HTML -> HTML: decision D-a says an HTML table previews only at the top
//   level with no container prefix, so both sides must carry none and there is
//   nothing else to compare. This case must accept a ONE-ROW table, which the
//   Markdown check rejects outright.
//
// - Markdown -> HTML: the first-merge conversion (D-h). Accepted iff every row
//   prefix AND the delimiter prefix of the original are empty -- exactly what
//   D-l guarantees is reachable, since merge is disabled on a prefixed
//   Markdown table. Without this case the conversion that phases 2 and 3
//   depend on could never be accepted.
//
// - HTML -> Markdown: rejected, defensively. Under sticky-HTML D-e there is no
//   in-editor route back to pipe syntax, so a candidate that parsed as one is
//   evidence that the serializer emitted something unintended.
static bool tableTransitionAccepted(const QSharedPointer<const TablePreview> &p_original,
                                    const md::TableElement &p_candidate) {
  const bool originalHtml = p_original->syntax() == PreviewTableSyntax::Html;
  const bool candidateHtml = p_candidate.m_syntax == md::TableElement::Syntax::Html;

  if (!originalHtml && !candidateHtml) {
    return markdownTablePrefixesMatch(p_original, p_candidate);
  }

  if (originalHtml && candidateHtml) {
    if (!allPrefixesEmpty(p_original)) {
      return false;
    }
    for (const auto &row : p_candidate.m_rows) {
      if (!row.m_prefix.isEmpty()) {
        return false;
      }
    }
    return true;
  }

  if (!originalHtml && candidateHtml) {
    if (!allPrefixesEmpty(p_original)) {
      return false;
    }
    for (const auto &row : p_candidate.m_rows) {
      if (!row.m_prefix.isEmpty()) {
        return false;
      }
    }
    return true;
  }

  // HTML -> Markdown.
  return false;
}

// Build the snapshot which describes @p_text once it sits at [@p_startPos,
// @p_startPos + @p_text.size()), from the element the validation walk already
// resolved.
//
// The revision is carried over unchanged: rebasing does not start a new parse
// generation, it only retargets the current one onto the text the document now
// holds. The placement is carried over too, because it is a property of the
// surrounding line, which a replacement of the element's own range cannot
// change, and the validation probe does not carry that surrounding text.
static QSharedPointer<const Preview> rebaseImage(const QSharedPointer<const Preview> &p_original,
                                                 int p_startPos, const QString &p_text,
                                                 const md::ImageElement &p_element) {
  return PreviewBuilder::createImage(p_original->revision(), p_startPos, p_startPos + p_text.size(),
                                     p_text, p_original->placement(), p_element.m_destination,
                                     p_element.m_alternateText, p_element.m_title);
}

static QSharedPointer<const Preview> rebaseCode(const QSharedPointer<const Preview> &p_original,
                                                int p_startPos, const QString &p_text,
                                                const md::CodeElement &p_element) {
  return PreviewBuilder::createCode(p_original->revision(), p_startPos, p_startPos + p_text.size(),
                                    p_text, p_element.m_language, p_element.m_code);
}

static QSharedPointer<const Preview> rebaseMath(const QSharedPointer<const Preview> &p_original,
                                                int p_startPos, const QString &p_text,
                                                const md::MathElement &p_element) {
  return PreviewBuilder::createMath(
      p_original->revision(), p_startPos, p_startPos + p_text.size(), p_text,
      p_element.m_block ? PreviewPlacement::BlockAfterSource : PreviewPlacement::InlineAboveLine,
      p_element.m_expression, p_element.m_display);
}

static QSharedPointer<const Preview> rebaseTable(const QSharedPointer<const Preview> &p_original,
                                                 int p_startPos, const QString &p_text,
                                                 const md::TableElement &p_element) {
  // Cell syntax highlighting belongs to the live document, not this snapshot.
  return createTablePreview(p_original->revision(), p_startPos, p_startPos + p_text.size(), p_text,
                            p_element);
}

// Per-type dispatch onto the snapshot builders above. Returns a null pointer
// when @p_matchedIndex does not resolve, which the caller treats as "accepted
// but not rebased" exactly as before.
static QSharedPointer<const Preview>
rebaseFromElement(const QSharedPointer<const Preview> &p_original, int p_startPos,
                  const QString &p_text, const md::ASTWalkResult &p_walk, int p_matchedIndex) {
  if (p_matchedIndex < 0) {
    return QSharedPointer<const Preview>();
  }

  switch (p_original->type()) {
  case PreviewElementType::Image:
    if (p_matchedIndex < p_walk.imageElements.size()) {
      return rebaseImage(p_original, p_startPos, p_text, p_walk.imageElements[p_matchedIndex]);
    }
    break;

  case PreviewElementType::Code:
    if (p_matchedIndex < p_walk.codeElements.size()) {
      return rebaseCode(p_original, p_startPos, p_text, p_walk.codeElements[p_matchedIndex]);
    }
    break;

  case PreviewElementType::Math:
    if (p_matchedIndex < p_walk.mathElements.size()) {
      return rebaseMath(p_original, p_startPos, p_text, p_walk.mathElements[p_matchedIndex]);
    }
    break;

  case PreviewElementType::Table:
    if (p_matchedIndex < p_walk.tableElements.size()) {
      return rebaseTable(p_original, p_startPos, p_text, p_walk.tableElements[p_matchedIndex]);
    }
    break;

  default:
    break;
  }

  return QSharedPointer<const Preview>();
}

// Whether @p_text contains a '|' which is not backslash escaped. Mirrors the
// parity rule TablePreviewSerializer::escapeCell() applies.
static bool hasUnescapedPipe(const QString &p_text) {
  int backslashes = 0;
  for (int i = 0; i < p_text.size(); ++i) {
    const QChar ch = p_text.at(i);
    if (ch == QLatin1Char('|') && (backslashes % 2) == 0) {
      return true;
    }

    backslashes = ch == QLatin1Char('\\') ? backslashes + 1 : 0;
  }

  return false;
}

// The text cmark is asked to validate: the whole line the replacement would
// produce, i.e. the block container prefix which precedes the source, the
// replacement, and the text which follows the source on its line. Validating
// in context is what makes a candidate acceptable only under the original
// wrapper chain, and carrying the suffix is what stops a candidate from
// swallowing the text after it.
//
// Returns false, with the status filled in, when the replacement cannot be
// inserted at [@p_startPos, @p_endPos) at all.
static bool buildValidationProbe(const QTextDocument *p_doc, int p_startPos, int p_endPos,
                                 const QString &p_text, QString *p_probe, int *p_prefixLength,
                                 PreviewReplacementResult::Status *p_status,
                                 QString *p_diagnostic) {
  // QTextCursor::insertText() starts a new block on any of these, and cmark's
  // line table only splits on '\n', so anything else would be validated
  // against a different line structure than the one actually inserted.
  int firstBreak = -1;
  for (int i = 0; i < p_text.size(); ++i) {
    const ushort code = p_text.at(i).unicode();
    if (code == '\r' || code == 0x2028 || code == 0x2029) {
      *p_status = PreviewReplacementResult::ParseFailure;
      *p_diagnostic = QStringLiteral("replacement contains an unsupported line separator");
      return false;
    }
    if (code == '\n' && firstBreak < 0) {
      firstBreak = i;
    }
  }

  const QTextBlock startBlock = p_doc->findBlock(p_startPos);
  const QString linePrefix = previewSourceText(p_doc, startBlock.position(), p_startPos);

  const QTextBlock endBlock = p_doc->findBlock(qMax(p_startPos, p_endPos - 1));
  const int endOfBlock = endBlock.position() + endBlock.length() - 1;
  const QString lineSuffix = previewSourceText(p_doc, p_endPos, qMax(p_endPos, endOfBlock));
  if (firstBreak >= 0 && !lineSuffix.trimmed().isEmpty()) {
    *p_status = PreviewReplacementResult::ElementCountMismatch;
    *p_diagnostic =
        QStringLiteral("a multi-line replacement would split the text following the source");
    return false;
  }

  // A '|' is structural inside a table row, but a single line is not a table
  // to cmark - that needs the delimiter row - so the probe below cannot see
  // it. An unescaped pipe in the text retained around the source is the
  // evidence that the source sits in a row, and introducing another one would
  // split the cell and silently change the table's shape.
  if ((hasUnescapedPipe(linePrefix) || hasUnescapedPipe(lineSuffix)) && hasUnescapedPipe(p_text)) {
    *p_status = PreviewReplacementResult::ElementCountMismatch;
    *p_diagnostic =
        QStringLiteral("replacement adds an unescaped '|' to a line which already uses it "
                       "structurally");
    return false;
  }

  *p_probe = linePrefix + p_text + lineSuffix;
  *p_prefixLength = linePrefix.size();
  return true;
}

// Index, inside the vector of its own type, of the single element of @p_type
// which starts exactly where the replacement does and covers it entirely.
// Elements belonging to the retained line prefix are therefore ignored, and
// unrelated content appended by the replacement disqualifies it.
//
// @p_bodyEnd is the offset in @p_probe at which the replacement ends. A
// candidate may not reach past it - that would mean it swallowed the text
// which follows the source on its line - and everything between the candidate
// and it must be whitespace.
//
// Returns -1, with the status filled in, when there is not exactly one.
static int findSoleMatchingElement(const md::ASTWalkResult &p_walk, const QString &p_probe,
                                   int p_prefixLength, int p_bodyEnd, PreviewElementType p_type,
                                   PreviewReplacementResult::Status *p_status,
                                   QString *p_diagnostic) {
  int matching = 0;
  int otherTypes = 0;
  int matchedIndex = -1;

  auto scan = [&](PreviewElementType p_candidate, const auto &p_elements) {
    for (int i = 0; i < p_elements.size(); ++i) {
      const auto &element = p_elements[i];
      if (element.m_startPos != p_prefixLength || element.m_endPos <= element.m_startPos ||
          element.m_endPos > p_bodyEnd ||
          !p_probe.mid(element.m_endPos, p_bodyEnd - element.m_endPos).trimmed().isEmpty()) {
        continue;
      }

      if (p_candidate == p_type) {
        ++matching;
        matchedIndex = i;
      } else {
        ++otherTypes;
      }
    }
  };

  scan(PreviewElementType::Image, p_walk.imageElements);
  scan(PreviewElementType::Code, p_walk.codeElements);
  scan(PreviewElementType::Math, p_walk.mathElements);
  scan(PreviewElementType::Table, p_walk.tableElements);

  if (matching != 1) {
    if (matching == 0 && otherTypes > 0) {
      *p_status = PreviewReplacementResult::TypeMismatch;
      *p_diagnostic = QStringLiteral("replacement resolved to a different element type");
      return -1;
    }

    *p_status = PreviewReplacementResult::ElementCountMismatch;
    *p_diagnostic = QStringLiteral(
        "replacement must contain exactly one element of the same type, under the original "
        "container chain, and nothing else");
    return -1;
  }

  return matchedIndex;
}

bool InteractivePreviewHost::validateReplacement(const QSharedPointer<const Preview> &p_preview,
                                                 int p_startPos, int p_endPos,
                                                 const QString &p_text,
                                                 PreviewReplacementResult::Status *p_status,
                                                 QString *p_diagnostic,
                                                 QSharedPointer<const Preview> *p_rebased) const {
  if (p_rebased) {
    p_rebased->clear();
  }

  if (p_text.trimmed().isEmpty()) {
    *p_status = PreviewReplacementResult::ParseFailure;
    *p_diagnostic = QStringLiteral("empty replacement");
    return false;
  }

  const PreviewElementType type = p_preview->type();

  QString probe;
  int prefixLength = 0;
  if (!buildValidationProbe(m_doc, p_startPos, p_endPos, p_text, &probe, &prefixLength, p_status,
                            p_diagnostic)) {
    return false;
  }

  const QByteArray utf8 = probe.toUtf8();
  const int lines = probe.count(QLatin1Char('\n')) + 1;
  const auto walk = md::walkAndConvert(utf8, lines, 0, 0, false, false,
                                       m_editor->getHighlighter()->documentParseOptions());

  const int matchedIndex = findSoleMatchingElement(
      walk, probe, prefixLength, prefixLength + p_text.size(), type, p_status, p_diagnostic);
  if (matchedIndex < 0) {
    return false;
  }

  if (type == PreviewElementType::Table) {
    // The candidate is the one the scan matched, i.e. anchored at the
    // replacement boundary and followed by nothing but whitespace. Its
    // container prefixes must be verified before anything is rebased onto it.
    const md::TableElement *candidate =
        matchedIndex < walk.tableElements.size() ? &walk.tableElements[matchedIndex] : nullptr;

    if (!candidate ||
        !tableTransitionAccepted(p_preview.staticCast<const TablePreview>(), *candidate)) {
      *p_status = PreviewReplacementResult::ElementCountMismatch;
      *p_diagnostic = QStringLiteral("replacement changes the table's block container prefixes");
      return false;
    }
  }

  if (p_rebased) {
    *p_rebased = rebaseFromElement(p_preview, p_startPos, p_text, walk, matchedIndex);
  }

  return true;
}

void InteractivePreviewHost::handleSourceReplacementRequested(
    quint64 p_identity, quint64 p_revision, const QString &p_expectedSource,
    const QString &p_replacementMarkdown) {
  PreviewReplacementResult result;
  result.setIdentity(p_identity);
  result.setRequestedRevision(p_revision);
  result.setCurrentRevision(m_revision);

  auto *context = qobject_cast<PreviewWidgetContext *>(sender());

  qCDebug(previewReplaceLog) << "replacement requested by identity" << p_identity << "revision"
                             << p_revision << "current" << m_revision << "- expected source"
                             << p_expectedSource.left(60) << "-> replacement"
                             << p_replacementMarkdown.left(60);

  // Before m_items.find() and before every validation gate below, so a
  // postponed request touches no host state at all. Qt does not support
  // mutating a QTextDocument from inside a layout pass, and the geometry a
  // widget callback is being handed is computed by one.
  if (isBlocked()) {
    if (!m_deferredReplacements.contains(p_identity)) {
      // Never clobber an attempt count which is already being spent.
      m_deferredReplacements.insert(p_identity, 0);
    }

    m_replacementRetryPending = true;
    scheduleOwedWork();
    finishReplacement(context, result, PreviewReplacementResult::Deferred,
                      QStringLiteral("the layout is mid-pass - the request was not applied"));
    return;
  }

  // The request is being answered now, so the host owes it no retry anymore,
  // whatever the outcome below turns out to be.
  m_deferredReplacements.remove(p_identity);

  // Everything from here to the completion is one transaction: the document
  // edit itself, and the completion which is what clears the requesting
  // sheet's "in flight" flag. A reconcile or a removal delivered inside it -
  // through a nested event loop a document callback opened, say - would reach
  // a mandatory flush which can only decline while that flag is set, so it is
  // postponed instead.
  BlockGuard transaction(this, BlockGuard::Reason::SourceReplacement);

  auto it = m_items.find(p_identity);
  if (it == m_items.end()) {
    finishReplacement(context, result, PreviewReplacementResult::UnknownIdentity,
                      QStringLiteral("no active preview owns this identity"));
    return;
  }

  auto &item = it.value();
  if (!context) {
    context = item.m_context.data();
  }

  result.setCurrentRevision(item.m_preview ? item.m_preview->revision() : m_revision);

  // Stale only when the widget targets a superseded snapshot; an unrelated
  // document revision elsewhere is not a conflict by itself.
  if (!item.m_preview || item.m_preview->revision() != p_revision) {
    finishReplacement(context, result, PreviewReplacementResult::StaleSnapshot,
                      QStringLiteral("the snapshot has been superseded"));
    return;
  }

  if (!m_textEdit || m_textEdit->isReadOnly()) {
    finishReplacement(context, result, PreviewReplacementResult::ReadOnly,
                      QStringLiteral("the editor is read-only"));
    return;
  }

  const int start = item.m_anchor.selectionStart();
  const int end = item.m_anchor.selectionEnd();
  if (start < 0 || end <= start || end > m_doc->characterCount() - 1) {
    finishReplacement(context, result, PreviewReplacementResult::InvalidRange,
                      QStringLiteral("the anchored range is no longer resolvable"));
    return;
  }

  const QString live = previewSourceText(m_doc, start, end);
  if (live != p_expectedSource || live != item.m_preview->sourceMarkdown()) {
    qCDebug(previewReplaceLog) << "  source mismatch - live" << live.left(60) << "expected"
                               << p_expectedSource.left(60) << "bound"
                               << item.m_preview->sourceMarkdown().left(60);
    finishReplacement(context, result, PreviewReplacementResult::SourceMismatch,
                      QStringLiteral("the live source no longer matches the snapshot"));
    return;
  }

  PreviewReplacementResult::Status status = PreviewReplacementResult::ParseFailure;
  QString diagnostic;
  QSharedPointer<const Preview> rebased;
  if (!validateReplacement(item.m_preview, start, end, p_replacementMarkdown, &status, &diagnostic,
                           &rebased)) {
    finishReplacement(context, result, status, diagnostic);
    return;
  }

  if (p_replacementMarkdown == live) {
    finishReplacement(context, result, PreviewReplacementResult::Accepted, QString());
    return;
  }

  // Sample the live fold state of the element about to be destroyed.
  //
  // item.m_foldState must not be trusted here: only the queued refresh writes
  // it, so a manual fold or unfold made since the last delivery is not in it
  // yet. The live state is written back onto the item so the restore branch of
  // the auto-fold pass agrees with it afterwards.
  //
  // The *element's* extent is what both sides need, not the anchor's: trailing
  // whitespace inside a replacement is accepted but is not part of the parsed
  // element, so the folding region ends at the last non-blank line.
  const int firstBlock = m_doc->findBlock(start).blockNumber();
  const int liveSpan = trimmedEndOffset(live);
  int oldLastBlock = firstBlock;
  bool folded = false;
  bool known = false;
  if (liveSpan > 0) {
    const int lastBlock = m_doc->findBlock(start + liveSpan - 1).blockNumber();
    oldLastBlock = lastBlock;
    known =
        m_editor->tryPreviewSourceFolded(item.m_preview->type(), firstBlock, lastBlock, &folded);
  }

  if (known) {
    item.m_foldState = folded ? PreviewFoldState::Folded : PreviewFoldState::Unfolded;
  }
  // known == false means there is no live range for this source at all - most
  // importantly while text folding is disabled, where every range was cleared.
  // The item's remembered state has to survive that untouched.

  QTextCursor cursor(m_doc);

  // Replacing one whole range destroys its QTextBlocks. Qt may lay out the new,
  // visible blocks before contentsChange consumers can restore their fold.
  // That expanded geometry is the source flash.
  //
  // When the line count is unchanged, rewrite each line in reverse order and
  // leave the paragraph separators intact. The existing blocks and folding
  // range then survive the edit, so no transient unfolded state exists.
  //
  // Structural replacements still use the scoped foldingRangesChanged
  // connection and conservative post-edit fallback. Creating the replacement
  // range emits that signal recursively, so attempted makes the callback
  // one-shot.
  //
  // The stack-owned connection cannot outlive the frame whose locals the
  // callback captures by reference. TextFolding outlives this call, so an
  // escaped connection would be a crash rather than a leak.
  const int span = trimmedEndOffset(p_replacementMarkdown);
  const PreviewElementType type = item.m_preview->type();
  const bool foldOwed = known && folded && span > 0;
  const bool preserveBlocks =
      foldOwed && live.count(QLatin1Char('\n')) == p_replacementMarkdown.count(QLatin1Char('\n'));
  // Both outlive connectionScope below, and therefore every callback the edit
  // can deliver. Declaring either inside the arming block would leave the
  // lambda holding a reference to a dead stack slot by the time the edit runs.
  bool attempted = false;
  bool restored = false;
  const auto logFoldRewrite = [&](const char *p_event) {
    if (!previewFoldingLog().isDebugEnabled()) {
      return;
    }

    int newLastBlock = firstBlock;
    for (int i = 0; i < span; ++i) {
      if (p_replacementMarkdown.at(i) == QLatin1Char('\n')) {
        ++newLastBlock;
      }
    }
    qCDebug(previewFoldingLog) << p_event << "identity" << p_identity << "document revision"
                               << m_doc->revision() << "old characters" << start
                               << (start + liveSpan) << "new characters" << start << (start + span)
                               << "old blocks" << firstBlock << oldLastBlock << "new blocks"
                               << firstBlock << newLastBlock << "known" << known << "folded"
                               << folded << "blocks preserved" << preserveBlocks << "attempted"
                               << attempted << "restored" << restored;
  };
  logFoldRewrite("fold-rewrite probe");

  // VTextEdit suppresses QWidgetTextControl::visibilityRequest while the sheet
  // owns focus, so we do NOT block scrollbar signals here: blocking rangeChanged
  // would silence ScrollBar's tail-space extension when QTextEdit adjusts the
  // scrollbar range during the edit, clamping a user scrolled into the extra
  // bottom tail space back up. Save the scroll offsets only as a safety restore
  // if the edit runs without viewport-widget focus.
  QPointer<QScrollBar> vbar = m_textEdit->verticalScrollBar();
  QPointer<QScrollBar> hbar = m_textEdit->horizontalScrollBar();
  const int vvalue = vbar ? vbar->value() : 0;
  const int hvalue = hbar ? hbar->value() : 0;
  {
    QObject connectionScope;
    if (foldOwed) {
      connect(
          m_editor->getTextFolding(), &TextFolding::foldingRangesChanged, &connectionScope,
          [this, &attempted, &restored, &logFoldRewrite, type, firstBlock, start, span]() {
            // A nested edit made from another contentsChange consumer would
            // re-enter this; the fold is owed exactly once.
            if (attempted) {
              return;
            }
            attempted = true;

            // firstBlock cannot have moved: the edit starts at `start`, so only
            // the text from there on was rewritten.
            restored = m_editor->restoreFoldAfterPreviewRewrite(
                type, firstBlock, m_doc->findBlock(start + span - 1).blockNumber());
            logFoldRewrite("fold-rewrite signal");
            if (restored) {
              logFoldRewrite("fold-rewrite preserved");
            }
          },
          Qt::DirectConnection);
    }

    cursor.beginEditBlock();
    if (preserveBlocks) {
      int oldEnd = live.size();
      int newEnd = p_replacementMarkdown.size();
      while (true) {
        const int oldBreak = live.lastIndexOf(QLatin1Char('\n'), oldEnd - 1);
        const int newBreak = p_replacementMarkdown.lastIndexOf(QLatin1Char('\n'), newEnd - 1);
        const int oldStart = oldBreak + 1;
        const int newStart = newBreak + 1;
        const QStringView oldLine = QStringView(live).sliced(oldStart, oldEnd - oldStart);
        const QStringView newLine =
            QStringView(p_replacementMarkdown).sliced(newStart, newEnd - newStart);

        if (oldLine != newLine) {
          QTextCursor lineCursor(m_doc);
          lineCursor.setPosition(start + oldStart);
          lineCursor.setPosition(start + oldEnd, QTextCursor::KeepAnchor);
          lineCursor.insertText(newLine.toString());
        }

        if (oldBreak < 0) {
          break;
        }
        oldEnd = oldBreak;
        newEnd = newBreak;
      }
    } else {
      cursor.setPosition(start);
      cursor.setPosition(end, QTextCursor::KeepAnchor);
      cursor.insertText(p_replacementMarkdown);
    }
    cursor.endEditBlock();
  }

  if (foldOwed && !restored && preserveBlocks) {
    bool stillFolded = false;
    restored = m_editor->tryPreviewSourceFolded(type, firstBlock,
                                                m_doc->findBlock(start + span - 1).blockNumber(),
                                                &stillFolded) &&
               stillFolded;
    if (restored) {
      logFoldRewrite("fold-rewrite preserved");
    }
  }

  // Structural rewrites rely on the in-edit signal restoration. A
  // block-preserving rewrite reaches this fallback only if its range did not
  // survive as expected.
  if (foldOwed && !restored) {
    restored = m_editor->restoreFoldAfterPreviewRewrite(
        type, firstBlock, m_doc->findBlock(start + span - 1).blockNumber());
    logFoldRewrite("fold-rewrite fallback");
  }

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
  // insertText() removes the selection first, which collapses this anchor, and
  // then advances it past the inserted text. Retarget it explicitly so the
  // identity survives until the next parse generation.
  item.m_anchor = makeAnchor(start, start + p_replacementMarkdown.size());
  item.m_measureDirty = true;

  // Rebind onto the text which is now in the document. Without this the widget
  // would keep quoting the pre-edit source as its expected source, so any
  // second request issued before the next parse generation lands would be
  // rejected as a SourceMismatch and the edit silently dropped.
  if (rebased) {
    item.m_preview = rebased;
    if (item.m_context) {
      item.m_context->setPreview(rebased);
    }
  }

  qCDebug(previewReplaceLog) << "  applied to [" << start << ","
                             << (start + p_replacementMarkdown.size()) << ")"
                             << (rebased ? "and rebased the bound snapshot"
                                         : "WITHOUT a rebased snapshot");

  // The fold survived with its blocks, was restored from inside the edit by the
  // scoped connection above, or was recovered by the post-edit fallback.

  // The anchors moved: resubmit the reservations without waiting for the next
  // parse generation.
  schedulePublish();

  // A generation stashed before this edit describes the source the edit has
  // just replaced, and replaying it would re-anchor every element from here on
  // at pre-edit positions - the very hazard rebuildAll() carries m_carriedItems
  // to avoid. Dropping it is safe: the edit itself owes a parse, and until that
  // lands the items keep their live anchors and their bound snapshots.
  dropDeferredGeneration();

  finishReplacement(context, result, PreviewReplacementResult::Accepted, QString());
}

#include <vtextedit/vasciidoceditor.h>

#include <vtextedit/vtextedit.h>

#include "asciidocediting.h"
#include "asciidocfoldingprovider.h"
#include "asciidochighlighter.h"
#include "asciidocparser.h"
#include "asciidocpreview.h"
#include "asciidoctablepreviewadapter.h"
#include "markdowneditor/concealcontroller.h"
#include "markdowneditor/documentresourcemgr.h"
#include "markdowneditor/textdocumentlayout.h"
#include "texteditor/textfolding.h"

#include <QMouseEvent>
#include <QPointer>
#include <QTextBlock>
#include <QTimer>

using namespace vte;

namespace {
md::ConcealRanges concealment(const AsciiDocDocument &p_document, bool p_hideSyntax) {
  using Element = MarkdownConcealElement;
  using Kind = adoc::InlineKind;
  const QStringView source(p_document.source());
  md::ConcealRanges ranges;
  const auto destination = [&](Element p_kind, int p_start, int p_end) {
    ranges.m_elements.append({{p_start, p_end}, p_kind});
  };
  const auto syntax = [&](Element p_kind, int p_start, int p_end, int p_bodyStart, int p_bodyEnd) {
    if (p_bodyStart >= p_bodyEnd) {
      return;
    }
    const int first = ranges.m_spans.size();
    ranges.m_spans.emplaceBack(p_start, p_bodyStart);
    if (p_bodyEnd < p_end) {
      ranges.m_spans.emplaceBack(p_bodyEnd, p_end);
    }
    ranges.m_elements.append({{p_start, p_end}, p_kind, first, int(ranges.m_spans.size()) - first});
  };

  if (p_hideSyntax) {
    // Match the native section scanner's horizontal whitespace and optional
    // closing '=' run. Work in source offsets, not the substituted title.
    const auto space = [](QChar p_ch) { return p_ch == u' ' || p_ch == u'\t'; };
    for (const auto &heading : p_document.headings()) {
      int body = heading.m_start;
      while (body < heading.m_end && source[body] == u'=') {
        ++body;
      }
      if (body == heading.m_start || body == heading.m_end || !space(source[body])) {
        continue;
      }
      while (body < heading.m_end && space(source[body])) {
        ++body;
      }
      int end = heading.m_end;
      while (end > body && space(source[end - 1])) {
        --end;
      }
      while (end > body && source[end - 1] == u'=') {
        --end;
      }
      while (end > body && space(source[end - 1])) {
        --end;
      }
      syntax(Element::HeadingMarkers, heading.m_start, heading.m_end, body, end);
    }
  }
  for (const auto &block : p_document.blocks()) {
    if (block.m_kind != adoc::BlockKind::Image) {
      continue;
    }
    // The resolved target may include imagesdir or expanded attributes. Only
    // the authored target between the block macro and its attributes is eligible.
    const auto macro = source.sliced(block.m_start, block.m_end - block.m_start);
    constexpr QStringView prefix = u"image::";
    if (macro.startsWith(prefix)) {
      const int open = macro.indexOf(u'[');
      if (open > prefix.size()) {
        destination(Element::ImageUrl, block.m_start + prefix.size(), block.m_start + open);
      }
    }
  }
  for (const auto &span : p_document.inlines()) {
    adoc::appendInlineConcealment(source, span, p_hideSyntax, false, ranges);
  }
  return ranges;
}
} // namespace

namespace vte {
class AsciiDocEditorPrivate {
public:
  AsciiDocEditorPrivate(VAsciiDocEditor *p_editor,
                        const QSharedPointer<AsciiDocEditorConfig> &p_config)
      : m_editor(p_editor), m_config(p_config), m_parser(p_editor->document()),
        m_folding(p_editor->getTextFolding(), p_editor->document()) {}

  void setup(ExtraSelectionMgr *p_extraSelectionMgr) {
    auto *edit = m_editor->getTextEdit();
    auto *doc = edit->document();
    const int width = edit->cursorWidth();
    m_layout = new TextDocumentLayout(doc, &m_resources);
    m_layout->setPreviewEnabled(true);
    m_layout->setCursorWidth(width);
    doc->setDocumentLayout(m_layout);
    edit->QTextEdit::setCursorWidth(width);
    edit->installEventFilter(m_layout);
    QObject::connect(edit, &VTextEdit::cursorWidthChanged, &m_parser,
                     [this, edit]() { m_layout->setCursorWidth(edit->cursorWidth()); });
    QObject::connect(edit, &QTextEdit::cursorPositionChanged, &m_parser, [this, edit]() {
      m_layout->setConcealCursorPosition(edit->textCursor().position());
    });
    QObject::connect(m_layout, &TextDocumentLayout::concealmentChanged, edit,
                     &VTextEdit::updateCursorWidth);
    m_layout->setConcealCursorPosition(edit->textCursor().position());
    m_conceal.reset(new ConcealController(m_editor, m_layout));
    edit->setCursorProjectionEnabled(m_config->m_concealPreset ==
                                     MarkdownConcealPreset::Aggressive);
    QObject::connect(m_layout, &TextDocumentLayout::concealCursorSettled, edit, [edit]() {
      if (!edit->isViewportWidgetFocused()) {
        edit->ensureCursorVisible();
        edit->checkCenterCursor();
      }
    });
    m_preview.reset(new AsciiDocPreview(m_editor, m_layout, p_extraSelectionMgr));
    // A synchronous projected replacement can start and finish before its
    // coalesced notification. Wake observers that saw it in a contents callback.
    QObject::connect(m_conceal.data(), &ConcealController::sourceEditStateChanged, m_preview.data(),
                     [this]() { m_preview->publishPendingEdits(true); });
    m_highlighter = new AsciiDocHighlighter(doc, m_editor->getConfig());
    // m_parser connected to contentsChange before QSyntaxHighlighter. Rebase
    // synchronously so even the first incremental highlight uses live offsets.
    QObject::connect(&m_parser, &AsciiDocParser::invalidated, &m_parser,
                     [this](int p_position, int p_removed, int p_added, bool p_reset) {
                       m_full.clear();
                       m_current.clear();
                       m_highlighter->sourceChanged(p_position, p_removed, p_added, p_reset);
                       m_preview->sourceChanged(p_position, p_removed, p_added, p_reset);
                     });
    QObject::connect(&m_parser, &AsciiDocParser::parsed, &m_parser,
                     [this](const AsciiDocDocumentPtr &p_document, quint64 p_generation) {
                       accept(p_document, p_generation);
                     });
    QObject::connect(
        edit, &VTextEdit::mouseReleased, &m_parser, [this, edit](QMouseEvent *p_event) {
          if (p_event->button() == Qt::LeftButton &&
              p_event->modifiers().testFlag(Qt::ControlModifier) && !edit->hasSelection()) {
            const int cursorPos = edit->cursorForPosition(p_event->pos()).position();
            const auto hit = m_editor->previewAt(cursorPos, p_event->pos());
            const bool onImagePreview =
                hit.m_onWidget && hit.m_widget &&
                hit.m_widget->objectName() == QLatin1String("asciidocImagePreview");
            m_editor->activateReferenceAt(onImagePreview ? hit.m_start : cursorPos);
          }
        });
  }

  void refreshPreviews() {
    const auto snapshot = m_current;
    const auto config = m_config;
    QPointer<VAsciiDocEditor> guard(m_editor);
    QSet<int> lines;
    if (!snapshot && m_previewEnabled && config->m_inplacePreviewSources) {
      // Keep presentation separate from authority while awaiting the latest parse.
      m_preview->applySettings(*config);
      if (guard) {
        m_preview->reposition();
      }
      return;
    }
    if (m_previewEnabled && snapshot && config->m_inplacePreviewSources) {
      lines = m_preview->update(snapshot, *config);
    } else {
      m_preview->clear();
    }
    if (guard && m_current == snapshot && m_config == config) {
      if (!config->m_autoFoldPreviewedBlocks || !m_previewEnabled) {
        lines.clear();
      }
      m_folding.autoFold(lines, m_editor->getTextEdit()->textCursor().blockNumber());
      if (guard && m_current == snapshot) {
        m_preview->reposition();
      }
    }
  }

  void refresh() {
    const auto snapshot = m_current;
    if (!snapshot) {
      return;
    }
    QPointer<VAsciiDocEditor> guard(m_editor);
    m_highlighter->setSnapshot(snapshot);
    if (!guard || m_current != snapshot) {
      return;
    }
    m_folding.update(snapshot, {}, m_editor->getTextEdit()->textCursor().blockNumber());
    if (!guard || m_current != snapshot) {
      return;
    }
    if (const auto preset = m_config->m_concealPreset) {
      MarkdownConcealRules rules;
      rules.setPreset(*preset);
      ConcealController::applyRanges(m_editor, m_layout, rules,
                                     concealment(*snapshot, rules.hasSyntaxRules()));
    } else {
      m_layout->setConcealment({});
    }
    if (guard && m_current == snapshot) {
      refreshPreviews();
    }
  }

  void accept(const AsciiDocDocumentPtr &p_document, quint64 p_generation) {
    QPointer<VAsciiDocEditor> guard(m_editor);
    if (m_retain) {
      m_full = p_document;
    }
    // A render request for already published source must not rebuild the fold
    // tree, steal focus from a table, or publish a duplicate outline.
    if (!m_current) {
      if (p_document) {
        m_current = p_document->metadataOnly();
        refresh();
      } else {
        m_highlighter->setSnapshot({});
        m_layout->setConcealment({});
        if (!guard || m_parser.generation() != p_generation) {
          return;
        }
        m_preview->clear();
        if (!guard) {
          return;
        }
        m_folding.clear();
      }
      if (!guard || m_parser.generation() != p_generation) {
        return;
      }
      if (p_document) {
        emit m_editor->headingsUpdated(p_document->headings());
      } else {
        emit m_editor->headingsUpdated({});
      }
    }
    if (guard && m_parser.generation() == p_generation && (m_retain || m_requested)) {
      m_requested = false;
      emit m_editor->documentReady(p_document, p_generation);
    }
  }

  VAsciiDocEditor *const m_editor;
  QSharedPointer<AsciiDocEditorConfig> m_config;
  DocumentResourceMgr m_resources;
  AsciiDocParser m_parser;
  AsciiDocFoldingProvider m_folding;
  AsciiDocHighlighter *m_highlighter = nullptr;
  TextDocumentLayout *m_layout = nullptr;
  QScopedPointer<ConcealController> m_conceal;
  QScopedPointer<AsciiDocPreview> m_preview;
  AsciiDocDocumentPtr m_current;
  AsciiDocDocumentPtr m_full;
  bool m_retain = false;
  bool m_requested = false;
  bool m_previewEnabled = true;
  quint64 m_configRequest = 0;
  quint64 m_previewRequest = 0;
};
} // namespace vte

VAsciiDocEditor::VAsciiDocEditor(const QSharedPointer<AsciiDocEditorConfig> &p_config,
                                 const QSharedPointer<TextEditorParameters> &p_paras,
                                 QWidget *p_parent)
    : VTextEditor(
          TextEditorConfig::withTextStyle(p_config->m_textEditorConfig, &Theme::asciiDocTextStyle),
          p_paras, p_parent),
      d(new AsciiDocEditorPrivate(this, p_config)) {
  d->setup(extraSelectionMgr());
  m_highlighter = d->m_highlighter;
  updateSpellCheck();
  adoc::installEditing(this);
}

VAsciiDocEditor::~VAsciiDocEditor() = default;

void VAsciiDocEditor::setSyntax(const QString &) {
  // The parser and highlighter always describe the same language.
}

QString VAsciiDocEditor::getSyntax() const { return QStringLiteral("AsciiDoc"); }

bool VAsciiDocEditor::hasPendingEdits() const {
  return d->m_conceal->sourceEditState() != VMarkdownEditor::SourceEditState::Settled ||
         d->m_preview->hasPendingEdits();
}

VAsciiDocEditor::FlushOutcome VAsciiDocEditor::flushPendingEdits() {
  QPointer<VAsciiDocEditor> guard(this);
  const auto outcome = d->m_preview->flushPendingEdits();
  if (guard && outcome == FlushOutcome::Settled &&
      d->m_conceal->sourceEditState() != VMarkdownEditor::SourceEditState::Settled) {
    return FlushOutcome::Deferred;
  }
  return outcome;
}

void VAsciiDocEditor::refreshPendingPreviews() {
  if (d->m_current && d->m_previewEnabled && d->m_config->m_inplacePreviewSources) {
    d->refreshPreviews();
  }
}

VAsciiDocEditor::PreviewHit VAsciiDocEditor::previewAt(int p_position,
                                                       const QPoint &p_viewportPos) const {
  if (!d->m_current || !d->m_previewEnabled || !d->m_config->m_inplacePreviewSources) {
    return {};
  }
  return d->m_preview->previewAt(p_position, p_viewportPos);
}

void VAsciiDocEditor::setConfig(const QSharedPointer<AsciiDocEditorConfig> &p_config) {
  QPointer<VAsciiDocEditor> guard(this);
  const auto request = ++d->m_configRequest;
  const auto outcome = flushPendingEdits();
  if (outcome != FlushOutcome::Settled) {
    if (guard && outcome == FlushOutcome::Deferred) {
      QTimer::singleShot(0, this, [this, request, p_config]() {
        if (request == d->m_configRequest && !hasPendingEdits()) {
          setConfig(p_config);
        }
      });
    }
    return;
  }
  if (!guard || request != d->m_configRequest) {
    return;
  }
  d->m_config = p_config;
  d->m_preview->invalidateRenderers();
  m_textEdit->setCursorProjectionEnabled(p_config->m_concealPreset ==
                                         MarkdownConcealPreset::Aggressive);
  if (!d->m_current) {
    d->m_layout->setConcealment({});
    if (!guard || request != d->m_configRequest) {
      return;
    }
  }
  const int delta = zoomDelta();
  VTextEditor::zoom(0);
  const auto &previous = theme()->asciiDocTextStyle();
  if (!previous.m_fontFamily.isEmpty() || previous.m_textColor || previous.m_backgroundColor ||
      previous.m_selectedTextColor || previous.m_selectedBackgroundColor) {
    // Unspecified properties must inherit the widget defaults, not our previous override.
    setStyleSheet(QString());
    m_textEdit->viewport()->setStyleSheet(QString());
  }
  VTextEditor::setConfig(
      TextEditorConfig::withTextStyle(p_config->m_textEditorConfig, &Theme::asciiDocTextStyle));
  if (!guard || request != d->m_configRequest) {
    return;
  }
  VTextEditor::zoom(delta);
  d->m_highlighter->refreshTheme(getConfig(), editorFontPointSize() - baseEditorFontPointSize());
  if (guard && request == d->m_configRequest) {
    if (d->m_current) {
      d->refresh();
    } else {
      d->refreshPreviews();
    }
  }
}

void VAsciiDocEditor::setInplacePreviewEnabled(bool p_enabled) {
  const auto request = ++d->m_previewRequest;
  if (d->m_previewEnabled != p_enabled) {
    QPointer<VAsciiDocEditor> guard(this);
    const auto outcome = p_enabled ? FlushOutcome::Settled : flushPendingEdits();
    if (outcome != FlushOutcome::Settled) {
      if (guard && outcome == FlushOutcome::Deferred) {
        QTimer::singleShot(0, this, [this, request]() {
          if (request == d->m_previewRequest && !hasPendingEdits()) {
            setInplacePreviewEnabled(false);
          }
        });
      }
      return;
    }
    if (!guard || request != d->m_previewRequest) {
      return;
    }
    d->m_previewEnabled = p_enabled;
    d->refreshPreviews();
  }
}

void VAsciiDocEditor::zoom(int p_delta) {
  QPointer<VAsciiDocEditor> guard(this);
  const int previous = editorFontPointSize();
  VTextEditor::zoom(p_delta);
  if (guard && previous != editorFontPointSize()) {
    d->m_highlighter->updateFormats(*theme(), editorFontPointSize() - baseEditorFontPointSize());
  }
  if (guard) {
    d->m_preview->invalidateRenderers();
    d->refreshPreviews();
  }
}

quint64 VAsciiDocEditor::sourceGeneration() const { return d->m_parser.generation(); }

AsciiDocDocumentPtr VAsciiDocEditor::currentDocument() const {
  return d->m_full ? d->m_full : d->m_current;
}

void VAsciiDocEditor::setDocumentRetentionEnabled(bool p_enabled) {
  if (d->m_retain == p_enabled) {
    return;
  }
  d->m_retain = p_enabled;
  if (p_enabled) {
    d->m_parser.request();
  } else {
    d->m_full.clear();
  }
}

void VAsciiDocEditor::requestDocument() {
  if (d->m_requested) {
    return;
  }
  d->m_requested = true;
  if (!d->m_full) {
    d->m_parser.request();
    return;
  }
  QTimer::singleShot(0, &d->m_parser, [this]() {
    if (d->m_requested) {
      if (const auto snapshot = d->m_full) {
        d->m_requested = false;
        emit documentReady(snapshot, d->m_parser.generation());
      } else {
        d->m_parser.request();
      }
    }
  });
}

bool VAsciiDocEditor::handleTypeAction(AsciiDocAction p_action, const QVariant &p_data) {
  if (const auto handled = d->m_preview->handleTableAction(p_action, p_data)) {
    return *handled;
  }
  return adoc::handleAction(this, p_action, p_data);
}

quint64 VAsciiDocEditor::beginTableAction(QString *p_selectedText) {
  return d->m_preview ? d->m_preview->beginTableAction(p_selectedText) : 0;
}

bool VAsciiDocEditor::completeTableAction(quint64 p_targetId, AsciiDocAction p_action,
                                          const QVariant &p_data) {
  return d->m_preview && d->m_preview->completeTableAction(p_targetId, p_action, p_data);
}

bool VAsciiDocEditor::completeTableActions(
    quint64 p_targetId, const QList<QPair<AsciiDocAction, QVariant>> &p_actions) {
  return d->m_preview && d->m_preview->completeTableActions(p_targetId, p_actions);
}

void VAsciiDocEditor::cancelTableAction(quint64 p_targetId) {
  if (d->m_preview) {
    d->m_preview->cancelTableAction(p_targetId);
  }
}

bool VAsciiDocEditor::hasActiveTableMimeTarget() const {
  return d->m_preview && d->m_preview->hasActiveTableMimeTarget();
}

QString VAsciiDocEditor::focusedPreviewSelectedText() const {
  return d->m_preview ? d->m_preview->focusedTableSelectedText() : QString();
}

bool VAsciiDocEditor::activateInlineSpan(const adoc::InlineSpan &p_span) {
  if (p_span.m_target.isEmpty()) {
    return false;
  }
  using Kind = adoc::InlineKind;
  auto target = p_span.m_target;
  if (p_span.m_kind == Kind::Attribute) {
    target = '{' + target + '}';
  } else if (p_span.m_kind == Kind::Image) {
    emit imageActivated(target);
    return true;
  } else if (p_span.m_kind == Kind::Xref || p_span.m_kind == Kind::Link) {
    if (target.startsWith('#')) {
      target.remove(0, 1);
    } else if (p_span.m_kind != Kind::Xref || target.contains('#')) {
      emit linkActivated(target);
      return true;
    }
  } else {
    return false;
  }
  const auto snapshot = currentDocument();
  if (!snapshot) {
    return false;
  }
  const int position = snapshot->targetPosition(target);
  if (position < 0) {
    return false;
  }
  QTextCursor cursor(document());
  cursor.setPosition(position);
  const int line = cursor.blockNumber();
  QPointer<VAsciiDocEditor> guard(this);
  getTextFolding()->unfoldRangesIntersecting(line, line);
  if (!guard || !currentDocument()) {
    return false;
  }
  m_textEdit->setTextCursor(cursor);
  m_textEdit->ensureCursorVisible();
  return true;
}

bool VAsciiDocEditor::activateReferenceAt(int p_position) {
  const auto snapshot = currentDocument();
  if (!snapshot) {
    return false;
  }
  for (const auto &span : snapshot->inlines()) {
    if (p_position < span.m_start) {
      break;
    }
    if (p_position >= span.m_end || span.m_target.isEmpty()) {
      continue;
    }
    return activateInlineSpan(span);
  }
  for (const auto &block : snapshot->blocks()) {
    if (block.m_kind == adoc::BlockKind::Image && !block.m_target.isEmpty() &&
        p_position >= block.m_start && p_position < block.m_end) {
      emit imageActivated(block.m_target);
      return true;
    }
  }
  return false;
}

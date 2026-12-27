#ifndef VTEXTEDIT_VASCIIDOCEDITOR_H
#define VTEXTEDIT_VASCIIDOCEDITOR_H

#include "asciidoceditorconfig.h"
#include "vtexteditor.h"

#include <QVariant>

namespace vte {
enum class AsciiDocAction {
  DocumentTitle,
  Section,
  ClearHeading,
  Bold,
  Italic,
  Mark,
  Code,
  UnorderedList,
  OrderedList,
  Checklist,
  Quote,
  SourceBlock,
  Link,
  Image,
  Table,
  Stem,
  StemBlock
};

class VTEXTEDIT_EXPORT VAsciiDocEditor : public VTextEditor {
  Q_OBJECT
public:
  // Construction and setConfig() require non-null editor and nested text configs.
  VAsciiDocEditor(const QSharedPointer<AsciiDocEditorConfig> &p_config,
                  const QSharedPointer<TextEditorParameters> &p_paras, QWidget *p_parent = nullptr);
  ~VAsciiDocEditor() Q_DECL_OVERRIDE;

  void setSyntax(const QString &p_syntax) Q_DECL_OVERRIDE;
  QString getSyntax() const Q_DECL_OVERRIDE;
  void setConfig(const QSharedPointer<AsciiDocEditorConfig> &p_config);
  void setInplacePreviewEnabled(bool p_enabled);
  // Retry declined previews, including missing resources inside live sheets.
  void refreshPendingPreviews();
  void zoom(int p_delta) Q_DECL_OVERRIDE;

  struct PreviewHit {
    QWidget *m_widget = nullptr; // Borrowed; can be replaced by a preview refresh.
    int m_start = -1;
    bool m_onWidget = false;
    int m_anchorPos = -1;
  };
  // Visible preview geometry takes precedence over the nearest source cursor. Omit the
  // viewport point for keyboard actions. Source hits include offscreen previews and match
  // the last block when unfolded or the first block when folded.
  PreviewHit previewAt(int p_position, const QPoint &p_viewportPos = QPoint(-1, -1)) const;

  // Sheet edits, input-method preedit and pending marker cleanup may still change
  // getText(). Only snapshot or retire after Settled, unless explicitly discarding.
  // Deferred: retry after composition or an in-progress operation. Rejected:
  // the source cannot safely accept this edit. Both preserve unresolved input.
  enum class FlushOutcome { Settled, Deferred, Rejected };
  bool hasPendingEdits() const;
  FlushOutcome flushPendingEdits();

  // Changes synchronously on source edits, not when a parse applies new formatting.
  quint64 sourceGeneration() const;

  // Null until a full parse matches the live source. Retention controls only the
  // native tree, not the lifetime of published metadata or caller-owned snapshots.
  AsciiDocDocumentPtr currentDocument() const;
  void setDocumentRetentionEnabled(bool p_enabled);
  void requestDocument();

  // Section: int 1..5. Checklist: bool. Link/Image: QStringList{text, target}.
  // SourceBlock: optional language. Table: optional QSize(columns, rows).
  bool handleTypeAction(AsciiDocAction p_action, const QVariant &p_data = {});
  bool activateReferenceAt(int p_position);
  bool activateInlineSpan(const adoc::InlineSpan &p_span);
  quint64 beginTableAction(QString *p_selectedText = nullptr);
  bool completeTableAction(quint64 p_targetId, AsciiDocAction p_action, const QVariant &p_data);
  bool completeTableActions(quint64 p_targetId,
                            const QList<QPair<AsciiDocAction, QVariant>> &p_actions);
  void cancelTableAction(quint64 p_targetId);
  bool hasActiveTableMimeTarget() const;
  QString focusedPreviewSelectedText() const;

signals:
  void pendingEditsChanged(bool p_pending);
  void headingsUpdated(const QVector<adoc::HeadingInfo> &p_headings);
  void documentReady(const AsciiDocDocumentPtr &p_document, quint64 p_generation);
  void linkActivated(const QString &p_target);
  void imageActivated(const QString &p_target);

private:
  const QScopedPointer<AsciiDocEditorPrivate> d;
};
} // namespace vte

#endif

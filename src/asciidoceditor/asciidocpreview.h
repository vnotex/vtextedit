#ifndef ASCIIDOCPREVIEW_H
#define ASCIIDOCPREVIEW_H

#include <QObject>
#include <QPointer>
#include <QSet>

#include <optional>

#include <QTextCharFormat>

#include <vtextedit/markdowneditorconfig.h>
#include <vtextedit/preview.h>
#include <vtextedit/vasciidoceditor.h>

class QTextCursor;
class QWidget;

namespace vte {
enum class FocusEscapeDirection;
class AsciiDocTablePreviewAdapter;
class ExtraSelectionMgr;
class InputModeStatusWidget;
class TablePreviewWidget;
class TextDocumentLayout;

class AsciiDocPreview : public QObject {
public:
  AsciiDocPreview(VAsciiDocEditor *p_editor, TextDocumentLayout *p_layout,
                  ExtraSelectionMgr *p_extraSelectionMgr);
  ~AsciiDocPreview() override;

  void clear();
  void sourceChanged(int p_position, int p_removed, int p_added, bool p_reset);
  void invalidateRenderers();
  bool hasPendingEdits() const;
  void publishPendingEdits(bool p_wake = false);
  VAsciiDocEditor::FlushOutcome flushPendingEdits();
  void applySettings(const AsciiDocEditorConfig &p_config);
  std::optional<bool> handleTableAction(AsciiDocAction p_action, const QVariant &p_data);
  quint64 beginTableAction(QString *p_selectedText = nullptr);
  bool completeTableAction(quint64 p_targetId, AsciiDocAction p_action, const QVariant &p_data);
  bool completeTableActions(quint64 p_targetId,
                            const QList<QPair<AsciiDocAction, QVariant>> &p_actions);
  void cancelTableAction(quint64 p_targetId);
  bool hasActiveTableMimeTarget() const { return !m_activeMimeTable.isNull(); }
  QString focusedTableSelectedText() const;
  QSet<int> update(const AsciiDocDocumentPtr &p_document, const AsciiDocEditorConfig &p_config);
  void reposition();
  VAsciiDocEditor::PreviewHit previewAt(int p_position, const QPoint &p_viewportPos) const;

protected:
  bool eventFilter(QObject *p_object, QEvent *p_event) override;

private:
  // Always the original source extent. A folded reservation can be much shorter.
  struct Item {
    QPointer<QWidget> m_widget;
    int m_start;
    int m_end;
    bool m_inline;
    quint64 m_identity = 0;
    quint64 m_renderer = 0;
    adoc::BlockKind m_kind = adoc::BlockKind::Paragraph;
    int m_headerRows = 0;
    QVector<QVector<adoc::TableCell>> m_rows;
    QString m_language;
    QString m_target;
    bool m_asciiMath = false;

    // Only built-in tables. A cols declaration can precede the layout range.
    int m_replaceStart = -1;
    // Exact renderer input; for built-in tables includes the replacement prefix.
    QString m_expected;
    bool matches(const adoc::Block &p_block, QStringView p_source) const;
    TablePreviewWidget *table() const;
  };

  void retire(const QVector<Item> &p_items);
  TablePreviewWidget *createTable(const QSharedPointer<AsciiDocTablePreviewAdapter> &p_adapter);
  const Item *tableItem(TablePreviewWidget *p_table) const;
  PreviewReplacementResult::Status validate(TablePreviewWidget *p_table,
                                            QTextCursor &p_cursor) const;
  PreviewReplacementResult::Status replaceSource(TablePreviewWidget *p_table,
                                                 const QString &p_text);
  void deleteTable(TablePreviewWidget *p_table);
  void escape(TablePreviewWidget *p_table, FocusEscapeDirection p_direction);
  void focusChanged(QWidget *p_focus);
  void handleTableCtrlClick(TablePreviewWidget *p_table, int p_position);
  void publishStatus();
  void applyTableSettings();
  void applySelectedTextHighlight();
  void clearExternalSelectedTextHighlight();
  void syncConcealSettings(const AsciiDocEditorConfig &p_config);
  void scheduleReposition();
  void placeWidgets();
  QTextBlock anchorBlock(const Item &p_item) const;

  VAsciiDocEditor *m_editor;
  QPointer<TextDocumentLayout> m_layout;
  QPointer<ExtraSelectionMgr> m_extraSelectionMgr;
  QVector<Item> m_items;
  quint64 m_generation = 0;
  quint64 m_nextIdentity = 0;
  quint64 m_renderer = 1;
  bool m_resetPending = false;
  QPointer<TablePreviewWidget> m_focusedTable;
  QPointer<TablePreviewWidget> m_externalHighlightOwner;
  QPointer<TablePreviewWidget> m_activeMimeTable;
  struct TableActionTarget {
    quint64 m_id = 0;
    QPointer<TablePreviewWidget> m_widget;
    quint64 m_structureGeneration = 0;
    int m_row = -1;
    int m_column = -1;
    int m_anchor = 0;
    int m_caret = 0;
    QString m_cellText;
    QMetaObject::Connection m_changeConnection;
  };
  TableActionTarget m_tableActionTarget;
  quint64 m_nextTableActionTarget = 1;
  QSharedPointer<InputModeStatusWidget> m_status;
  QMetaObject::Connection m_statusFocusOut;
  MarkdownConcealRules m_concealRules;
  QTextCharFormat m_concealedFormat;
  QTextCharFormat m_tableHeaderFormat;
  bool m_tableEditingEnabled = false;
  bool m_stale = false;
  bool m_waitingForParse = false;
  bool m_resourcesPaused = false;
  bool m_sourcePreedit = false;
  bool m_pendingEdits = false;
  bool m_flushing = false;
  bool m_writing = false;
  bool m_ownInvalidation = false;
  bool m_repositionPending = false;
};
} // namespace vte

#endif // ASCIIDOCPREVIEW_H

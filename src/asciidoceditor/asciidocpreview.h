#ifndef ASCIIDOCPREVIEW_H
#define ASCIIDOCPREVIEW_H

#include <QObject>
#include <QPointer>
#include <QSet>

#include <optional>

#include <vtextedit/asciidocdocument.h>
#include <vtextedit/preview.h>

class QTextCursor;
class QWidget;

namespace vte {
enum class AsciiDocAction;
enum class FocusEscapeDirection;
class AsciiDocEditorConfig;
class AsciiDocTablePreviewAdapter;
class InputModeStatusWidget;
class TablePreviewWidget;
class TextDocumentLayout;
class VAsciiDocEditor;

class AsciiDocPreview : public QObject {
public:
  AsciiDocPreview(VAsciiDocEditor *p_editor, TextDocumentLayout *p_layout);
  ~AsciiDocPreview() override;

  void clear();
  bool invalidate();
  void clearStale();
  bool flushTables();
  void applySettings(const AsciiDocEditorConfig &p_config);
  std::optional<bool> handleTableAction(AsciiDocAction p_action, const QVariant &p_data);
  QSet<int> update(const AsciiDocDocumentPtr &p_document, const AsciiDocEditorConfig &p_config);
  void reposition();

protected:
  bool eventFilter(QObject *p_object, QEvent *p_event) override;

private:
  // Always the original source extent. A folded reservation can be much shorter.
  struct Item {
    QPointer<QWidget> m_widget;
    int m_start;
    int m_end;
    bool m_inline;

    // Only built-in tables. A cols declaration can precede the layout range.
    int m_replaceStart = -1;
    QString m_expected;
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
  void publishStatus();
  void applyTableSettings();
  void scheduleReposition();
  void placeWidgets();

  VAsciiDocEditor *m_editor;
  QPointer<TextDocumentLayout> m_layout;
  QVector<Item> m_items;
  quint64 m_generation = 0;
  QPointer<TablePreviewWidget> m_focusedTable;
  QSharedPointer<InputModeStatusWidget> m_status;
  QMetaObject::Connection m_statusFocusOut;
  bool m_tableEditingEnabled = false;
  bool m_stale = false;
  bool m_waitingForParse = false;
  bool m_resourcesPaused = false;
  bool m_writing = false;
  bool m_ownInvalidation = false;
  bool m_repositionPending = false;
};
} // namespace vte

#endif // ASCIIDOCPREVIEW_H

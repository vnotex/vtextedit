#ifndef VTE_CONCEALCONTROLLER_H
#define VTE_CONCEALCONTROLLER_H

#include "textdocumentlayout.h"

#include <vtextedit/vmarkdowneditor.h>

namespace vte {
class MarkdownConcealRules;

// Owns editing policy; the layout remains a source-indexed, read-only projection.
class ConcealController final : public QObject {
  Q_OBJECT
public:
  ConcealController(VTextEditor *p_editor, TextDocumentLayout *p_layout);

  VMarkdownEditor::SourceEditState sourceEditState() const;
  static void applyRanges(VTextEditor *p_editor, TextDocumentLayout *p_layout,
                          const MarkdownConcealRules &p_rules, const md::ConcealRanges &p_ranges);

signals:
  void sourceEditStateChanged();

protected:
  bool eventFilter(QObject *p_object, QEvent *p_event) Q_DECL_OVERRIDE;

private:
  void notifySourceEditStateChanged();
  bool replace(QTextCursor &p_cursor, const QString &p_text);
  void sourceChanged(int p_position, int p_removed, int p_added,
                     const QVector<TextDocumentLayout::ConcealCleanup> &p_empty);
  void observeDocument();
  void contentsChanged();
  void queueCleanup();
  void cleanup();

  VTextEdit *m_edit;
  QTextDocument *m_doc;
  TextDocumentLayout *m_layout;
  QVector<TextDocumentLayout::ConcealCleanup> m_pending;
  int m_revision = -1;
  int m_undoSteps = 0;
  int m_redoSteps = 0;
  int m_joinRevision = -1;
  int m_joinUndoSteps = 0;
  // Qt can report zero availableRedoSteps() while its last command is redoable.
  bool m_redoAvailable = false;
  bool m_sourceChanged = false;
  bool m_newUndoCommand = false;
  bool m_joinFromChange = false;
  bool m_applying = false;
  bool m_applyingJoined = false;
  bool m_queued = false;
  bool m_stateChangeQueued = false;
};
} // namespace vte

#endif

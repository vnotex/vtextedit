#ifndef VTEXTEDIT_ASCIIDOCEDITING_H
#define VTEXTEDIT_ASCIIDOCEDITING_H

#include <vtextedit/vasciidoceditor.h>

namespace vte::adoc {
struct ListPrefix {
  int m_indent = 0;
  int m_markerEnd = 0;
  int m_end = 0;
  int m_depth = 0;
  bool m_ordered = false;
  bool m_task = false;
  bool m_checked = false;
};

// Unlike a completed list item, the prefix being typed can have an empty body.
ListPrefix listPrefix(QStringView p_line);

bool handleAction(VAsciiDocEditor *p_editor, AsciiDocAction p_action, const QVariant &p_data);
bool validCellAction(AsciiDocAction p_action, const QVariant &p_data);
void applyCellAction(VTextEdit *p_edit, AsciiDocAction p_action, const QVariant &p_data);
void installEditing(VAsciiDocEditor *p_editor);
} // namespace vte::adoc

#endif

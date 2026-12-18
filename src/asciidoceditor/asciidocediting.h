#ifndef VTEXTEDIT_ASCIIDOCEDITING_H
#define VTEXTEDIT_ASCIIDOCEDITING_H

#include <vtextedit/vasciidoceditor.h>

namespace vte::adoc {
bool handleAction(VAsciiDocEditor *p_editor, AsciiDocAction p_action, const QVariant &p_data);
bool validCellAction(AsciiDocAction p_action, const QVariant &p_data);
void applyCellAction(VTextEdit *p_edit, AsciiDocAction p_action, const QVariant &p_data);
void installEditing(VAsciiDocEditor *p_editor);
} // namespace vte::adoc

#endif

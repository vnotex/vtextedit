#ifndef TEXTEDITEXTRASELECTION_H
#define TEXTEDITEXTRASELECTION_H

#include "extraselectionmgr.h"

namespace vte {
class VTextEdit;

class TextEditExtraSelection : public ExtraSelectionInterface {
public:
  explicit TextEditExtraSelection(VTextEdit *p_textEdit);

  QTextCursor textCursor() const Q_DECL_OVERRIDE;

  QString selectedText() const Q_DECL_OVERRIDE;

  void setExtraSelections(const QList<QTextEdit::ExtraSelection> &p_selections) Q_DECL_OVERRIDE;

  QList<QTextCursor> findAllText(const QString &p_text, bool p_isRegularExpression,
                                 bool p_caseSensitive) Q_DECL_OVERRIDE;

private:
  VTextEdit *m_textEdit = nullptr;

  // The full-width selections of the last applied extra selections, used to
  // supplement the invalidation of the changed ones.
  QList<QTextEdit::ExtraSelection> m_lastFullWidthSelections;
};
} // namespace vte

#endif // TEXTEDITEXTRASELECTION_H

#ifndef KSYNTAXCODEBLOCKHIGHLIGHTER_H
#define KSYNTAXCODEBLOCKHIGHLIGHTER_H

#include <QSharedPointer>
#include <vtextedit/codeblockhighlighter.h>
#include <vtextedit/syntaxhighlighting.h>

namespace vte {
class KSyntaxCodeBlockHighlighter : public CodeBlockHighlighter {
  Q_OBJECT
public:
  KSyntaxCodeBlockHighlighter(const QString &p_theme, QObject *p_parent);

  // Resolves a fresh immutable snapshot, including replacement of a theme file.
  bool setTheme(const QString &p_theme);
  const QSharedPointer<SyntaxHighlighting> &context() const { return m_context; }

private:
  void highlightInternal(int p_idx) Q_DECL_OVERRIDE;

  SyntaxHighlighting::ThemeSnapshot m_theme;
  QSharedPointer<SyntaxHighlighting> m_context;
};
} // namespace vte

#endif // KSYNTAXCODEBLOCKHIGHLIGHTER_H

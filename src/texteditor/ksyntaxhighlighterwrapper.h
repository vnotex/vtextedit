#ifndef KSYNTAXHIGHLIGHTERWRAPPER_H
#define KSYNTAXHIGHLIGHTERWRAPPER_H

#include <Definition>
#include <QStringList>
#include <QTextCharFormat>
#include <Theme>

namespace KSyntaxHighlighting {
class Format;
class Repository;
} // namespace KSyntaxHighlighting

namespace vte {
// Private adapters for UI consumers of the shared SyntaxHighlighting policy.
// Repository access is strictly thread-local; batch highlighting owns its context.
class KSyntaxHighlighterWrapper {
public:
  static void Initialize(const QStringList &p_customDefinitionPaths);
  static KSyntaxHighlighting::Repository *repository();
  static KSyntaxHighlighting::Definition definitionForSyntax(const QString &p_syntax);
  static KSyntaxHighlighting::Theme themeForSelector(const QString &p_selector);
  static QTextCharFormat toTextCharFormat(const KSyntaxHighlighting::Theme &p_theme,
                                          const KSyntaxHighlighting::Format &p_format);
};
} // namespace vte

#endif // KSYNTAXHIGHLIGHTERWRAPPER_H

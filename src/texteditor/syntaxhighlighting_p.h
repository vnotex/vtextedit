#ifndef SYNTAXHIGHLIGHTING_P_H
#define SYNTAXHIGHLIGHTING_P_H

#include <vtextedit/syntaxhighlighting.h>

#include <Definition>
#include <QStringList>
#include <Theme>

namespace KSyntaxHighlighting {
class Format;
class Repository;
} // namespace KSyntaxHighlighting

namespace vte {
namespace syntax {
// Process configuration contains paths only, never a repository or note data.
// First registration/catalog access freezes it for every subsequent context.
void registerCustomSearchPaths(const QStringList &p_paths);
std::unique_ptr<KSyntaxHighlighting::Repository> createRepository();
KSyntaxHighlighting::Repository &threadRepository();
KSyntaxHighlighting::Definition definitionForSyntax(KSyntaxHighlighting::Repository &p_repository,
                                                    const QString &p_syntax);
KSyntaxHighlighting::Theme resolveTheme(KSyntaxHighlighting::Repository &p_repository,
                                        const QString &p_selector, bool p_dark = false);
QTextCharFormat textCharFormat(const KSyntaxHighlighting::Theme &p_theme,
                               const KSyntaxHighlighting::Format &p_format);
} // namespace syntax

// Internal source-editor adapter: strip only the fence's indentation while
// borrowing physical lines, and return offsets into the original physical source.
struct SyntaxHighlightingAccess {
  static SyntaxHighlighting::Result highlight(SyntaxHighlighting &p_context, QStringView p_source,
                                              const QString &p_language, int p_indentation);

  // Owner-thread, read-only observer for the actual context, not installed API.
  static VTEXTEDIT_EXPORT const KSyntaxHighlighting::Repository &
  repository(const SyntaxHighlighting &p_context);
};
} // namespace vte

#endif // SYNTAXHIGHLIGHTING_P_H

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
// Process configuration shares frozen paths and immutable catalog metadata only,
// never a live repository, parser state or note data. First access freezes paths.
void registerCustomSearchPaths(const QStringList &p_paths);
// Exported for source-linked internal consumers/tests; this header is not installed.
VTEXTEDIT_EXPORT std::unique_ptr<KSyntaxHighlighting::Repository> createRepository();
// UI-only transient borrow. A later threadRepository() call after refreshCatalog()
// replaces this thread's repository and invalidates its Repository/Definition
// borrows. Never retain them across further catalog calls. Refresh itself does not
// destroy this repository; independently owned editor/worker contexts are unaffected.
VTEXTEDIT_EXPORT KSyntaxHighlighting::Repository &threadRepository();
KSyntaxHighlighting::Definition definitionForSyntax(KSyntaxHighlighting::Repository &p_repository,
                                                    const QString &p_syntax);
VTEXTEDIT_EXPORT KSyntaxHighlighting::Theme
resolveTheme(KSyntaxHighlighting::Repository &p_repository, const QString &p_selector,
             bool p_dark = false);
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

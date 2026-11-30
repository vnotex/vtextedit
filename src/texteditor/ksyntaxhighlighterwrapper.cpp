#include "ksyntaxhighlighterwrapper.h"

#include "syntaxhighlighting_p.h"

using namespace vte;

void KSyntaxHighlighterWrapper::Initialize(const QStringList &p_customDefinitionPaths) {
  syntax::registerCustomSearchPaths(p_customDefinitionPaths);
}

KSyntaxHighlighting::Repository *KSyntaxHighlighterWrapper::repository() {
  return &syntax::threadRepository();
}

KSyntaxHighlighting::Definition
KSyntaxHighlighterWrapper::definitionForSyntax(const QString &p_syntax) {
  return syntax::definitionForSyntax(*repository(), p_syntax);
}

KSyntaxHighlighting::Theme KSyntaxHighlighterWrapper::themeForSelector(const QString &p_selector) {
  return syntax::resolveTheme(*repository(), p_selector);
}

QTextCharFormat
KSyntaxHighlighterWrapper::toTextCharFormat(const KSyntaxHighlighting::Theme &p_theme,
                                            const KSyntaxHighlighting::Format &p_format) {
  return syntax::textCharFormat(p_theme, p_format);
}

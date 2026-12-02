#include "ksyntaxcodeblockhighlighter.h"

#include <QDebug>
#include <texteditor/syntaxhighlighting_p.h>
#include <utils/editorinittrace.h>

using namespace vte;

KSyntaxCodeBlockHighlighter::KSyntaxCodeBlockHighlighter(const QString &p_theme, QObject *p_parent)
    : CodeBlockHighlighter(p_parent) {
  setTheme(p_theme);
}

bool KSyntaxCodeBlockHighlighter::setTheme(const QString &p_theme) {
  InitializationTrace perf("code_highlighter.set_theme");
  const auto snapshot = SyntaxHighlighting::resolveTheme(p_theme);
  perf.checkpoint("theme_resolved");
  if (m_context && m_theme.className == snapshot.className) {
    perf.checkpoint("theme_unchanged");
    return false;
  }
  m_theme = snapshot;
  m_context = QSharedPointer<SyntaxHighlighting>::create(snapshot);
  perf.checkpoint("highlight_context_created");
  invalidateHighlightCache();
  return true;
}

void KSyntaxCodeBlockHighlighter::highlightInternal(int p_idx) {
  const auto &block = m_codeBlocks[p_idx];
  HighlightResult result(m_timeStamp, p_idx);
  const QStringView source(block.m_text);
  const auto firstNewline = source.indexOf(QLatin1Char('\n'));
  const auto lastNewline = source.lastIndexOf(QLatin1Char('\n'));
  if (firstNewline < 0 || lastNewline <= firstNewline || block.m_lang.isEmpty()) {
    finishHighlightOne(result);
    return;
  }

  int indentation = 0;
  while (indentation < firstNewline && source[indentation].isSpace()) {
    ++indentation;
  }
  const auto body = source.sliced(firstNewline + 1, lastNewline - firstNewline - 1);
  const auto tokens =
      SyntaxHighlightingAccess::highlight(*m_context, body, block.m_lang, indentation);
  if (!tokens.error.isEmpty()) {
    qWarning() << "Native code highlighting failed:" << tokens.error;
    finishHighlightOne(result);
    return;
  }
  if (!tokens.tokens.isEmpty()) {
    result.m_highlights.resize(source.count(QLatin1Char('\n')) + 1);
    qsizetype start = 0;
    int line = 1;
    auto newline = body.indexOf(QLatin1Char('\n'));
    for (const auto &token : tokens.tokens) {
      while (newline >= 0 && newline < token.offset) {
        start = newline + 1;
        ++line;
        newline = body.indexOf(QLatin1Char('\n'), start);
      }
      md::HLUnitStyle unit;
      unit.start = static_cast<int>(token.offset - start);
      unit.length = static_cast<int>(token.length);
      unit.format = tokens.styles[token.styleIndex].format;
      result.m_highlights[line].append(unit);
    }
  }
  finishHighlightOne(result);
}

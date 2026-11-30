#include "mathblockhighlighter.h"

#include <QDebug>

using namespace vte;

MathBlockHighlighter::MathBlockHighlighter(const QSharedPointer<SyntaxHighlighting> &p_context,
                                           const QString &p_syntax, QObject *p_parent)
    : QObject(p_parent), m_context(p_context), m_syntax(p_syntax), m_cache(50, CacheEntry()) {}

int MathBlockHighlighter::startBlockOf(const md::MathBlock &p_block) {
  const int lineCount = p_block.m_text.count(QLatin1Char('\n')) + 1;
  return p_block.m_blockNumber - (lineCount - 1);
}

void MathBlockHighlighter::highlight(TimeStamp p_timeStamp,
                                     const QVector<md::MathBlock> &p_mathBlocks) {
  m_cache.setCapacityHint(p_mathBlocks.size());
  for (int idx = 0; idx < p_mathBlocks.size(); ++idx) {
    const auto &block = p_mathBlocks[idx];
    HighlightResult result(p_timeStamp, idx, startBlockOf(block));
    auto &entry = m_cache.get(block.m_text);
    if (!entry.isNull()) {
      entry.m_timeStamp = p_timeStamp;
      result.m_highlights = entry.m_highlights;
    } else if (!block.m_text.isEmpty()) {
      const QStringView source(block.m_text);
      // Markdown's display delimiters are $$, while Typst enters math with one
      // $. Borrow the inner delimiter view and map every token back physically.
      const bool typst = m_syntax.compare(QStringLiteral("Typst"), Qt::CaseInsensitive) == 0;
      const qsizetype prefix = typst && source.size() >= 4 &&
                                       source.startsWith(QLatin1String("$$")) &&
                                       source.endsWith(QLatin1String("$$"))
                                   ? 1
                                   : 0;
      const auto tokens =
          m_context->highlight(source.sliced(prefix, source.size() - 2 * prefix), m_syntax);
      if (!tokens.error.isEmpty()) {
        qWarning() << "Native math highlighting failed:" << tokens.error;
      } else {
        result.m_highlights.resize(source.count(QLatin1Char('\n')) + 1);
        qsizetype start = 0;
        int line = 0;
        auto newline = source.indexOf(QLatin1Char('\n'));
        for (const auto &token : tokens.tokens) {
          const auto offset = token.offset + prefix;
          while (newline >= 0 && newline < offset) {
            start = newline + 1;
            ++line;
            newline = source.indexOf(QLatin1Char('\n'), start);
          }
          md::HLUnitStyle unit;
          unit.start = static_cast<int>(offset - start);
          unit.length = static_cast<int>(token.length);
          unit.format = tokens.styles[token.styleIndex].format;
          result.m_highlights[line].append(unit);
        }
        m_cache.set(block.m_text, CacheEntry(p_timeStamp, result.m_highlights));
      }
    }
    emit mathHighlightCompleted(result);
  }
}

void MathBlockHighlighter::invalidateHighlightCache() { m_cache.clear(); }

bool MathBlockHighlighter::setConfiguration(const QSharedPointer<SyntaxHighlighting> &p_context,
                                            const QString &p_syntax) {
  if (m_context == p_context && m_syntax == p_syntax) {
    return false;
  }
  m_context = p_context;
  m_syntax = p_syntax;
  invalidateHighlightCache();
  return true;
}

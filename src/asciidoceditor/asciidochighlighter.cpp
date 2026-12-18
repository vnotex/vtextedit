#include "asciidochighlighter.h"

#include <FoldingRegion>
#include <QDebug>
#include <QTextBlock>
#include <QTextDocument>
#include <Theme>

#include <algorithm>
#include <utility>

using namespace vte;

AsciiDocHighlighter::AsciiDocHighlighter(QTextDocument *p_document, const QString &p_themeSelector)
    : SyntaxHighlighter(p_document, p_themeSelector, QStringLiteral("AsciiDoc")),
      m_themeSelector(p_themeSelector) {}

bool AsciiDocHighlighter::isSyntaxFoldingEnabled() const { return false; }

void AsciiDocHighlighter::applyFolding(int, int, KSyntaxHighlighting::FoldingRegion) {
  // Only the parser owns folding ranges, including those on delimiter lines.
}

void AsciiDocHighlighter::setTheme(const KSyntaxHighlighting::Theme &p_theme) {
  // VTextEditor refreshes the base SyntaxHighlighter directly, including when
  // the selected theme file changed in place. It calls rehighlight() next.
  KSyntaxHighlighting::AbstractHighlighter::setTheme(p_theme);
  m_context.reset();
  for (auto &block : m_sources) {
    if (!block.m_dirty) {
      tokenize(block);
    } else {
      block.m_tokens.clear();
    }
  }
}

void AsciiDocHighlighter::sourceChanged(int p_position, int p_removed, int p_added, bool p_reset) {
  if (p_reset) {
    m_sources.clear();
    return;
  }
  const int after = p_position + p_removed;
  const int delta = p_added - p_removed;
  for (auto &block : m_sources) {
    if (block.m_end <= p_position) {
      continue;
    }
    if (block.m_start >= after) {
      block.m_start += delta;
      block.m_end += delta;
      continue;
    }
    // Keep unaffected tokens on either side of an edit, but never style new
    // text with a token it replaced. The next parse retokenizes this listing
    // as a unit because the edit may have changed its multiline state.
    block.m_dirty = true;
    const int start = qMin(block.m_start, p_position);
    auto &tokens = block.m_tokens;
    auto out = tokens.begin();
    for (auto token = tokens.begin(); token != tokens.end(); ++token) {
      const int pos = block.m_start + int(token->offset);
      if (pos < after && pos + token->length > p_position) {
        continue;
      }
      token->offset = pos + (pos >= after ? delta : 0) - start;
      if (out != token) {
        *out = *token;
      }
      ++out;
    }
    tokens.erase(out, tokens.end());
    block.m_start = start;
    block.m_end = qMax(p_position, block.m_end - p_removed) + p_added;
  }
}

void AsciiDocHighlighter::setSnapshot(const AsciiDocDocumentPtr &p_document,
                                      const QString &p_themeSelector) {
  auto previous = std::exchange(m_sources, {});

  const bool updateTheme = p_themeSelector != m_themeSelector &&
                           p_themeSelector != theme().name() &&
                           p_themeSelector != theme().filePath();
  m_themeSelector = p_themeSelector;
  const auto source = p_document ? QStringView(p_document->source()) : QStringView();
  QVector<QPair<int, int>> changed;
  int old = 0;
  auto retire = [&]() {
    const auto &block = previous.at(old++);
    changed.append({block.m_start, block.m_end});
  };
  if (p_document) {
    m_sources.reserve(previous.size());
    for (const auto &block : p_document->blocks()) {
      if (block.m_kind != adoc::BlockKind::Source || block.m_language.isEmpty() ||
          block.m_bodyStart >= block.m_bodyEnd) {
        continue;
      }
      const int start = block.m_bodyStart;
      const int end = block.m_bodyEnd;
      const auto body = source.sliced(start, end - start);
      while (old < previous.size() && previous.at(old).m_start < start) {
        retire();
      }
      if (old < previous.size() && previous.at(old).m_start == start) {
        auto &cached = previous[old];
        if (!cached.m_dirty && cached.m_end == end && cached.m_language == block.m_language &&
            body == cached.m_body) {
          m_sources.append(std::move(cached));
          ++old;
          continue;
        }
        retire();
      }
      auto &added = m_sources.emplaceBack();
      added.m_start = start;
      added.m_end = end;
      added.m_language = block.m_language;
      added.m_body = body.toString();
      if (!updateTheme) {
        tokenize(added);
      }
      changed.append({start, end});
    }
  }
  while (old < previous.size()) {
    retire();
  }
  if (updateTheme) {
    setSyntaxTheme(p_themeSelector);
    rehighlight();
    return;
  }
  // Source order makes the old/new ranges a merge walk. Cover an overlapping
  // block only once, including when the language or delimiters changed.
  int through = -1;
  for (const auto &range : std::as_const(changed)) {
    if (range.second <= through) {
      continue;
    }
    auto block = document()->findBlock(qMax(through, range.first));
    while (block.isValid() && block.position() < range.second) {
      rehighlightBlock(block);
      through = block.position() + block.length();
      block = block.next();
    }
  }
}

void AsciiDocHighlighter::tokenize(SourceBlock &p_block) {
  if (!m_context) {
    m_context =
        std::make_unique<SyntaxHighlighting>(SyntaxHighlighting::resolveTheme(theme().filePath()));
  }
  auto result = m_context->highlight(p_block.m_body, p_block.m_language);
  if (!result.error.isEmpty()) {
    qWarning() << "Native AsciiDoc source highlighting failed:" << result.error;
  }
  p_block.m_tokens = std::move(result.tokens);
  p_block.m_styles = std::move(result.styles);
}

void AsciiDocHighlighter::highlightBlock(const QString &p_text) {
  SyntaxHighlighter::highlightBlock(p_text);
  if (m_sources.isEmpty() || p_text.isEmpty()) {
    return;
  }

  const int start = currentBlock().position();
  const auto block = std::lower_bound(
      m_sources.cbegin(), m_sources.cend(), start,
      [](const SourceBlock &p_block, int p_start) { return p_block.m_end <= p_start; });
  if (block == m_sources.cend() || block->m_start > start) {
    return;
  }

  const int offset = start - block->m_start;
  const auto &tokens = block->m_tokens;
  auto token = std::lower_bound(tokens.cbegin(), tokens.cend(), offset,
                                [](const SyntaxHighlighting::Token &p_token, int p_offset) {
                                  return p_token.offset < p_offset;
                                });
  // Native tokens are UTF-16 offsets within a single physical line. Unknown
  // languages return none, preserving the grammar's verbatim formatting.
  for (; token != tokens.cend() && token->offset < offset + p_text.size(); ++token) {
    setFormat(static_cast<int>(token->offset - offset), static_cast<int>(token->length),
              block->m_styles[token->styleIndex].format);
  }
}

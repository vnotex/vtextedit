#include "asciidochighlighter.h"

#include <FoldingRegion>
#include <QDebug>
#include <QTextBlock>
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
  highlightSources();
}

void AsciiDocHighlighter::setSnapshot(const AsciiDocDocumentPtr &p_document,
                                      const QString &p_themeSelector) {
  if (!p_document) {
    // This runs inside contentsChange. Leave immediate, incremental highlighting
    // to the AsciiDoc grammar and retire old layout formats on the next parse.
    m_sources.clear();
    m_source.clear();
    return;
  }

  const bool updateTheme = p_themeSelector != m_themeSelector &&
                           p_themeSelector != theme().name() &&
                           p_themeSelector != theme().filePath();
  m_themeSelector = p_themeSelector;
  if (!updateTheme && !m_source.isNull() && m_source == p_document->source()) {
    return;
  }

  m_source = p_document->source();
  m_sources.clear();
  for (const auto &block : p_document->blocks()) {
    if (block.m_kind == adoc::BlockKind::Source && !block.m_language.isEmpty() &&
        block.m_bodyStart < block.m_bodyEnd) {
      m_sources.append({block.m_bodyStart, block.m_bodyEnd, block.m_language, {}, {}});
    }
  }
  std::sort(m_sources.begin(), m_sources.end(), [](const SourceBlock &p_a, const SourceBlock &p_b) {
    return p_a.m_start < p_b.m_start;
  });

  if (updateTheme) {
    setSyntaxTheme(p_themeSelector); // Calls setTheme(), which also updates source tokens.
  } else {
    highlightSources();
  }
  const bool refresh = updateTheme || m_hasSourceFormats || !m_sources.isEmpty();
  m_hasSourceFormats = !m_sources.isEmpty();
  if (refresh) {
    rehighlight();
  }
}

void AsciiDocHighlighter::highlightSources() {
  if (m_sources.isEmpty()) {
    return;
  }
  if (!m_context) {
    m_context =
        std::make_unique<SyntaxHighlighting>(SyntaxHighlighting::resolveTheme(theme().filePath()));
  }
  const QStringView source(m_source);
  for (auto &block : m_sources) {
    // Tokenize the entire body at once: multiline state must neither reset at
    // line breaks nor escape into another block with the same language.
    const auto body = source.sliced(block.m_start, block.m_end - block.m_start);
    auto result = m_context->highlight(body, block.m_language);
    if (!result.error.isEmpty()) {
      qWarning() << "Native AsciiDoc source highlighting failed:" << result.error;
    }
    block.m_tokens = std::move(result.tokens);
    block.m_styles = std::move(result.styles);
  }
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

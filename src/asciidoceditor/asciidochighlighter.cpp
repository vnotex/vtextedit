#include "asciidochighlighter.h"

#include <vtextedit/texteditorconfig.h>

#include <QDebug>
#include <QTextBlock>
#include <QTextDocument>

#include <algorithm>
#include <utility>

using namespace vte;

QTextCharFormat adoc::syntaxFormat(const Theme &p_theme, Style p_style, int p_zoom) {
  // An explicit empty object disables inheritance for that role.
  static const struct {
    QString name;
    Theme::MarkdownSyntaxStyle fallback;
  } roles[] = {
      {QStringLiteral("h1"), Theme::H1},
      {QStringLiteral("h2"), Theme::H2},
      {QStringLiteral("h3"), Theme::H3},
      {QStringLiteral("h4"), Theme::H4},
      {QStringLiteral("h5"), Theme::H5},
      {QStringLiteral("h6"), Theme::H6},
      {QStringLiteral("strong"), Theme::STRONG},
      {QStringLiteral("emph"), Theme::EMPH},
      {QStringLiteral("mark"), Theme::MARK},
      {QStringLiteral("code"), Theme::CODE},
      {QStringLiteral("superscript"), Theme::REFERENCE},
      {QStringLiteral("subscript"), Theme::REFERENCE},
      {QStringLiteral("link"), Theme::LINK},
      {QStringLiteral("xref"), Theme::LINK},
      {QStringLiteral("anchor"), Theme::REFERENCE},
      {QStringLiteral("attribute"), Theme::REFERENCE},
      {QStringLiteral("image"), Theme::IMAGE},
      {QStringLiteral("stem"), Theme::INLINEEQUATION},
      {QStringLiteral("listmarker"), Theme::LIST_BULLET},
      {QStringLiteral("listnumber"), Theme::LIST_ENUMERATOR},
      {QStringLiteral("comment"), Theme::COMMENT},
      {QStringLiteral("blocktitle"), Theme::NOTE},
      {QStringLiteral("blockattribute"), Theme::FRONTMATTER},
      {QStringLiteral("delimiter"), Theme::HTML_ENTITY},
      {QStringLiteral("source"), Theme::FENCEDCODEBLOCK},
      {QStringLiteral("literal"), Theme::VERBATIM},
      {QStringLiteral("passthrough"), Theme::HTMLBLOCK},
      {QStringLiteral("formula"), Theme::DISPLAYFORMULA},
      {QStringLiteral("quote"), Theme::BLOCKQUOTE},
      {QStringLiteral("admonition"), Theme::NOTE},
      {QStringLiteral("table"), Theme::TABLE},
      {QStringLiteral("break"), Theme::HRULE},
  };
  static_assert(std::size(roles) == size_t(Style::Count));
  const auto &role = roles[size_t(p_style)];
  const auto &styles = p_theme.asciiDocSyntaxStyles();
  const auto found = styles.constFind(role.name);
  QTextCharFormat format;
  if (found != styles.constEnd()) {
    format = found->toTextCharFormat();
  } else if (const auto &markdown = p_theme.markdownSyntaxStyles()) {
    format = markdown->at(role.fallback).toTextCharFormat();
  }
  if (format.hasProperty(QTextFormat::FontPointSize)) {
    format.setFontPointSize(qMax(2.0, format.fontPointSize() + p_zoom));
  }
  return format;
}

AsciiDocHighlighter::AsciiDocHighlighter(QTextDocument *p_document,
                                         const TextEditorConfig &p_config)
    : PlainTextHighlighter(p_document), m_themeSelector(p_config.m_syntaxTheme) {
  updateFormats(*p_config.m_theme, 0);
}

void AsciiDocHighlighter::updateFormats(const Theme &p_theme, int p_zoom) {
  m_text = p_theme.editorStyle(Theme::Text).toTextCharFormat();
  // The widget owns the base font and palette, including zoom and selection.
  m_text.clearProperty(QTextFormat::FontFamilies);
  m_text.clearProperty(QTextFormat::FontPointSize);
  m_text.clearForeground();
  m_text.clearBackground();
  for (size_t i = 0; i < m_formats.size(); ++i) {
    m_formats[i] = adoc::syntaxFormat(p_theme, adoc::Style(i), p_zoom);
  }
  if (!m_highlights.isEmpty() || !m_sources.isEmpty() || !document()->isEmpty()) {
    rehighlight();
  }
}

void AsciiDocHighlighter::refreshTheme(const TextEditorConfig &p_config, int p_zoom) {
  // A file may have changed in place. Resolve lazily, only for language-tagged listings.
  m_themeSelector = p_config.m_syntaxTheme;
  m_context.reset();
  for (auto &block : m_sources) {
    if (!block.m_dirty) {
      tokenize(block);
    } else {
      block.m_tokens.clear();
    }
  }
  updateFormats(*p_config.m_theme, p_zoom);
}

void AsciiDocHighlighter::sourceChanged(int p_position, int p_removed, int p_added, bool p_reset) {
  if (p_reset) {
    m_sources.clear();
    m_highlights.clear();
    return;
  }
  const int after = p_position + p_removed;
  const int delta = p_added - p_removed;
  // Qt rehighlights edited lines synchronously. Keep untouched ranges aligned
  // while the parser is working, including nested styles in headings/quotes.
  int maxEnd = 0;
  auto outRange = m_highlights.begin();
  for (auto &range : m_highlights) {
    if (range.m_end > p_position) {
      if (range.m_start >= after) {
        range.m_start += delta;
        range.m_end += delta;
      } else {
        if (range.m_start >= p_position && range.m_end <= after) {
          continue;
        }
        range.m_start = qMin(range.m_start, p_position);
        range.m_end = qMax(p_position + p_added, range.m_end + delta);
      }
    }
    range.m_maxEnd = maxEnd = qMax(maxEnd, range.m_end);
    *outRange++ = range;
  }
  m_highlights.erase(outRange, m_highlights.end());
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

void AsciiDocHighlighter::setSnapshot(const AsciiDocDocumentPtr &p_document) {
  auto previous = std::exchange(m_sources, {});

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
      tokenize(added);
      changed.append({start, end});
    }
  }
  while (old < previous.size()) {
    retire();
  }
  const auto previousRanges = std::exchange(m_highlights, p_document ? p_document->highlights()
                                                                     : QVector<adoc::Highlight>{});
  // Merge three ordered streams: changed listings, retired runs, and new runs.
  // Skip unchanged runs so typing near the top doesn't relayout every later heading.
  qsizetype a = 0, b = 0, c = 0;
  int through = -1;
  while (a < previousRanges.size() || b < m_highlights.size() || c < changed.size()) {
    const auto *before = a < previousRanges.size() ? &previousRanges.at(a) : nullptr;
    const auto *now = b < m_highlights.size() ? &m_highlights.at(b) : nullptr;
    QPair<int, int> range;
    if (c < changed.size() && (!before || changed.at(c).first <= before->m_start) &&
        (!now || changed.at(c).first <= now->m_start)) {
      range = changed.at(c++);
    } else if (before && now && before->m_start == now->m_start) {
      ++a;
      ++b;
      if (before->m_end == now->m_end && before->m_style == now->m_style) {
        continue;
      }
      range = {before->m_start, qMax(before->m_end, now->m_end)};
    } else if (before && (!now || before->m_start < now->m_start)) {
      range = {before->m_start, before->m_end};
      ++a;
    } else {
      range = {now->m_start, now->m_end};
      ++b;
    }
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
        std::make_unique<SyntaxHighlighting>(SyntaxHighlighting::resolveTheme(m_themeSelector));
  }
  auto result = m_context->highlight(p_block.m_body, p_block.m_language);
  if (!result.error.isEmpty()) {
    qWarning() << "Native AsciiDoc source highlighting failed:" << result.error;
  }
  p_block.m_tokens = std::move(result.tokens);
  p_block.m_styles = std::move(result.styles);
}

void AsciiDocHighlighter::highlightBlock(const QString &p_text) {
  if (p_text.isEmpty()) {
    return;
  }
  const int start = currentBlock().position();
  const int end = start + int(p_text.size());
  if (!m_text.isEmpty()) {
    setFormat(0, int(p_text.size()), m_text);
  }
  auto run = std::upper_bound(
      m_highlights.cbegin(), m_highlights.cend(), start,
      [](int p_pos, const adoc::Highlight &p_run) { return p_pos < p_run.m_maxEnd; });
  for (; run != m_highlights.cend() && run->m_start < end; ++run) {
    const int first = qMax(run->m_start, start);
    const int last = qMin(run->m_end, end);
    if (first < last) {
      auto merged = format(first - start);
      merged.merge(m_formats[size_t(run->m_style)]);
      setFormat(first - start, last - first, merged);
    }
  }
  if (!m_sources.isEmpty()) {
    highlightSource(start, int(p_text.size()));
  }
  PlainTextHighlighter::highlightBlock(p_text);
}

void AsciiDocHighlighter::highlightSource(int p_start, int p_length) {
  const auto block = std::lower_bound(
      m_sources.cbegin(), m_sources.cend(), p_start,
      [](const SourceBlock &p_block, int p_position) { return p_block.m_end <= p_position; });
  if (block == m_sources.cend() || block->m_start > p_start) {
    return;
  }

  const int offset = p_start - block->m_start;
  const auto &tokens = block->m_tokens;
  auto token = std::lower_bound(tokens.cbegin(), tokens.cend(), offset,
                                [](const SyntaxHighlighting::Token &p_token, int p_offset) {
                                  return p_token.offset < p_offset;
                                });
  // Native tokens are UTF-16 offsets within a single physical line. Unknown
  // languages return none, preserving the theme's source style.
  for (; token != tokens.cend() && token->offset < offset + p_length; ++token) {
    const int first = int(token->offset - offset);
    auto merged = format(first);
    merged.merge(block->m_styles[token->styleIndex].format);
    setFormat(first, int(token->length), merged);
  }
}

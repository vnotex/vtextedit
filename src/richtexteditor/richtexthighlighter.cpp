#include "richtexthighlighter.h"

#include "richtextproperties.h"
#include <spellcheck/spellcheckhighlighthelper.h>
#include <texteditor/blockspellcheckdata.h>
#include <vtextedit/textblockdata.h>
#include <vtextedit/theme.h>

#include <QMetaObject>
#include <QTextBlock>
#include <QTextDocument>
#include <QTextFragment>

using namespace vte;

namespace {
bool isCodeBlock(const QTextBlock &p_block) {
  return p_block.isValid() && p_block.blockFormat().boolProperty(c_richTextCodeBlockProperty);
}

QString codeBlockLanguage(const QTextBlock &p_block) {
  return p_block.blockFormat().stringProperty(c_richTextCodeBlockLanguageProperty);
}

quint64 hashLines(const QString &p_joined, const QString &p_language) {
  // FNV-1a 64-bit over language + '\0' + joined UTF-16 code units.
  quint64 h = 14695981039346656037ULL;
  auto mix = [&](ushort v) {
    h ^= v;
    h *= 1099511628211ULL;
  };
  for (QChar ch : p_language) {
    mix(ch.unicode());
  }
  mix(0);
  for (QChar ch : p_joined) {
    mix(ch.unicode());
  }
  return h;
}
} // namespace

RichTextHighlighter::RichTextHighlighter(QTextDocument *p_doc, const QString &p_syntaxTheme,
                                         bool p_darkTheme)
    : VSyntaxHighlighter(static_cast<QTextDocument *>(nullptr)), m_syntaxTheme(p_syntaxTheme),
      m_darkTheme(p_darkTheme) {
  auto snapshot = SyntaxHighlighting::resolveTheme(m_syntaxTheme, m_darkTheme);
  m_syntaxHighlighting = std::make_unique<SyntaxHighlighting>(snapshot);

  // Connect contentsChange BEFORE setDocument(p_doc) so m_docGeneration always
  // advances before Qt's QSyntaxHighlighter triggers highlightBlock().
  if (p_doc) {
    connect(p_doc, &QTextDocument::contentsChange, this, &RichTextHighlighter::onContentsChange);
    setDocument(p_doc);
  }
}

void RichTextHighlighter::setSyntaxTheme(const QString &p_syntaxTheme, bool p_darkTheme) {
  if (m_syntaxTheme == p_syntaxTheme && m_darkTheme == p_darkTheme && m_syntaxHighlighting) {
    return;
  }
  m_syntaxTheme = p_syntaxTheme;
  m_darkTheme = p_darkTheme;
  ++m_themeGeneration;
  auto snapshot = SyntaxHighlighting::resolveTheme(m_syntaxTheme, m_darkTheme);
  m_syntaxHighlighting = std::make_unique<SyntaxHighlighting>(snapshot);
  m_codeGroups.clear();
  m_indexedGeneration = 0;
  rehighlight();
}

void RichTextHighlighter::setRichTextTheme(const Theme *p_theme, const QColor &p_baseBg,
                                           const QColor &p_baseFg) {
  RichTextPalette next;
  next.m_baseBg = p_baseBg;
  next.m_baseFg = p_baseFg;
  const QColor fallbackCodeBg = (p_baseBg.isValid() && p_baseBg.value() <= 128)
                                    ? QColor(0x2B, 0x2F, 0x36)
                                    : QColor(0xF2, 0xF3, 0xF5);
  if (p_theme) {
    const auto &cb = p_theme->richTextStyle(Theme::CodeBlock);
    next.m_codeBlockBg = cb.backgroundColor().isValid() ? cb.backgroundColor() : fallbackCodeBg;
    next.m_codeBlockFg = cb.textColor();

    const auto &ic = p_theme->richTextStyle(Theme::InlineCode);
    next.m_inlineCodeBg = ic.backgroundColor().isValid() ? ic.backgroundColor() : fallbackCodeBg;
    next.m_inlineCodeFg = ic.textColor();

    const auto &lk = p_theme->richTextStyle(Theme::Link);
    next.m_linkFg = lk.textColor();
    next.m_linkBg = lk.backgroundColor();
    next.m_linkHasUnderline = lk.m_hasUnderline;
    next.m_linkUnderline = lk.m_underline;

    const auto &bq = p_theme->richTextStyle(Theme::Blockquote);
    next.m_blockquoteFg = bq.textColor();
  } else {
    next.m_codeBlockBg = fallbackCodeBg;
    next.m_inlineCodeBg = fallbackCodeBg;
  }

  if (!m_hasBasePalette) {
    m_hasBasePalette = true;
    m_basePalette = next;
    m_activePalette = next;
    return;
  }
  const bool changed = (m_activePalette != next);
  m_activePalette = next;
  if (changed) {
    rehighlight();
  }
}

void RichTextHighlighter::resetBaseRichTextTheme() {
  m_basePalette = m_activePalette;
  m_hasBasePalette = true;
}

void RichTextHighlighter::invalidateCodeGroups() {
  ++m_docGeneration;
  m_codeGroups.clear();
  m_blockToGroupStart.clear();
  m_indexedGeneration = 0;
  rehighlight();
}

void RichTextHighlighter::onContentsChange(int, int, int) { ++m_docGeneration; }

void RichTextHighlighter::rebuildGroupIndexIfNeeded() {
  if (m_indexedGeneration == m_docGeneration) {
    return;
  }
  m_indexedGeneration = m_docGeneration;
  m_blockToGroupStart.clear();

  auto *doc = document();
  if (!doc) {
    m_codeGroups.clear();
    return;
  }

  QHash<int, CachedCodeGroup> nextGroups;
  QTextBlock b = doc->firstBlock();
  while (b.isValid()) {
    if (!isCodeBlock(b)) {
      b = b.next();
      continue;
    }

    const int startNum = b.blockNumber();
    const QString lang = codeBlockLanguage(b);
    int count = 0;
    QTextBlock cur = b;
    while (cur.isValid() && isCodeBlock(cur) && codeBlockLanguage(cur) == lang) {
      m_blockToGroupStart.insert(cur.blockNumber(), startNum);
      ++count;
      cur = cur.next();
    }

    auto prevIt = m_codeGroups.constFind(startNum);
    if (prevIt != m_codeGroups.constEnd() && prevIt->m_blockCount == count &&
        prevIt->m_language == lang && prevIt->m_themeGeneration == m_themeGeneration) {
      nextGroups.insert(startNum, *prevIt);
    } else {
      CachedCodeGroup g;
      g.m_startBlock = startNum;
      g.m_blockCount = count;
      g.m_language = lang;
      g.m_themeGeneration = 0; // force tokenization on demand
      nextGroups.insert(startNum, g);
    }

    b = cur;
  }

  m_codeGroups.swap(nextGroups);
}

void RichTextHighlighter::ensureGroupHighlighted(int p_groupStart) {
  auto it = m_codeGroups.find(p_groupStart);
  if (it == m_codeGroups.end()) {
    return;
  }
  CachedCodeGroup &group = it.value();
  // O(1) fast path: group already validated for the current document & theme generation.
  if (group.m_validatedDocGeneration == m_docGeneration &&
      group.m_themeGeneration == m_themeGeneration) {
    return;
  }
  if (group.m_language.isEmpty() || !m_syntaxHighlighting) {
    group.m_perBlockTokens.clear();
    group.m_styles.clear();
    group.m_themeGeneration = m_themeGeneration;
    group.m_validatedDocGeneration = m_docGeneration;
    return;
  }

  auto *doc = document();
  if (!doc) {
    return;
  }

  QVector<int> lineStarts;
  QVector<int> lineLengths;
  lineStarts.reserve(group.m_blockCount);
  lineLengths.reserve(group.m_blockCount);

  QString joined;
  QTextBlock b = doc->findBlockByNumber(group.m_startBlock);
  for (int i = 0; i < group.m_blockCount && b.isValid(); ++i, b = b.next()) {
    if (i > 0) {
      joined.append(QLatin1Char('\n'));
    }
    lineStarts.append(joined.size());
    const QString text = b.text();
    lineLengths.append(text.size());
    joined.append(text);
  }

  const quint64 newHash = hashLines(joined, group.m_language);
  if (group.m_themeGeneration == m_themeGeneration && group.m_contentHash == newHash &&
      group.m_perBlockTokens.size() == group.m_blockCount) {
    group.m_validatedDocGeneration = m_docGeneration;
    return;
  }

  const QVector<QTextCharFormat> oldStyles = group.m_styles;
  const QVector<QVector<BlockToken>> oldPerBlock = group.m_perBlockTokens;
  const bool hadPrevious =
      (group.m_themeGeneration == m_themeGeneration && oldPerBlock.size() == group.m_blockCount);

  ++m_highlightCallCount;
  const auto result = m_syntaxHighlighting->highlight(joined, group.m_language);

  group.m_styles.clear();
  group.m_styles.reserve(result.styles.size());
  for (const auto &st : result.styles) {
    group.m_styles.append(st.format);
  }

  group.m_perBlockTokens.clear();
  group.m_perBlockTokens.resize(group.m_blockCount);
  // Distribute UTF-16 tokens across the lines of the group in a single O(T + L) sweep.
  int lineIdx = 0;
  for (const auto &tok : result.tokens) {
    const int tokStart = static_cast<int>(tok.offset);
    const int tokEnd = tokStart + static_cast<int>(tok.length);
    if (tokEnd <= tokStart) {
      continue;
    }
    while (lineIdx < group.m_blockCount && lineStarts[lineIdx] + lineLengths[lineIdx] <= tokStart) {
      ++lineIdx;
    }
    int curLine = lineIdx;
    while (curLine < group.m_blockCount) {
      const int ls = lineStarts[curLine];
      const int le = ls + lineLengths[curLine];
      if (ls >= tokEnd) {
        break;
      }
      const int segStart = qMax(tokStart, ls);
      const int segEnd = qMin(tokEnd, le);
      if (segEnd > segStart) {
        group.m_perBlockTokens[curLine].append(
            BlockToken{segStart - ls, segEnd - segStart, tok.styleIndex});
      }
      if (tokEnd <= le) {
        break;
      }
      ++curLine;
    }
  }

  group.m_contentHash = newHash;
  group.m_themeGeneration = m_themeGeneration;
  group.m_validatedDocGeneration = m_docGeneration;

  // Mark any other block in the group whose resolved formats changed (comparing
  // actual QTextCharFormat values, not result-local style indices) using
  // document-owned TextBlockData flags.
  if (!m_inFlush) {
    const int currentNum = currentBlock().blockNumber();
    bool anyPending = false;
    QTextBlock cur = doc->findBlockByNumber(group.m_startBlock);
    for (int i = 0; i < group.m_blockCount && cur.isValid(); ++i, cur = cur.next()) {
      if (cur.blockNumber() == currentNum) {
        continue;
      }
      bool changed = !hadPrevious;
      if (!changed) {
        const auto &a = oldPerBlock[i];
        const auto &c = group.m_perBlockTokens[i];
        if (a.size() != c.size()) {
          changed = true;
        } else {
          for (int k = 0; k < a.size(); ++k) {
            if (a[k].m_offset != c[k].m_offset || a[k].m_length != c[k].m_length) {
              changed = true;
              break;
            }
            const QTextCharFormat oldFmt =
                (a[k].m_styleIndex >= 0 && a[k].m_styleIndex < oldStyles.size())
                    ? oldStyles[a[k].m_styleIndex]
                    : QTextCharFormat();
            const QTextCharFormat newFmt =
                (c[k].m_styleIndex >= 0 && c[k].m_styleIndex < group.m_styles.size())
                    ? group.m_styles[c[k].m_styleIndex]
                    : QTextCharFormat();
            if (oldFmt != newFmt) {
              changed = true;
              break;
            }
          }
        }
      }
      if (changed) {
        TextBlockData::get(cur)->setNeedsRehighlight(true);
        anyPending = true;
      }
    }
    if (anyPending) {
      schedulePendingRehighlightFlush();
    }
  }
}

void RichTextHighlighter::schedulePendingRehighlightFlush() {
  if (m_rehighlightFlushScheduled) {
    return;
  }
  m_rehighlightFlushScheduled = true;
  QMetaObject::invokeMethod(this, &RichTextHighlighter::flushPendingRehighlights,
                            Qt::QueuedConnection);
}

void RichTextHighlighter::flushPendingRehighlights() {
  m_rehighlightFlushScheduled = false;
  auto *doc = document();
  if (!doc) {
    return;
  }

  m_inFlush = true;
  // Traverse live blocks so deleted blocks can never alias newly inserted ones.
  for (QTextBlock b = doc->firstBlock(); b.isValid(); b = b.next()) {
    auto *data = static_cast<TextBlockData *>(b.userData());
    if (data && data->needsRehighlight()) {
      data->setNeedsRehighlight(false);
      rehighlightBlock(b);
    }
  }
  m_inFlush = false;
}

void RichTextHighlighter::highlightCodeBlock(const QTextBlock &p_block) {
  rebuildGroupIndexIfNeeded();
  const int blockNum = p_block.blockNumber();
  auto startIt = m_blockToGroupStart.constFind(blockNum);
  if (startIt == m_blockToGroupStart.constEnd()) {
    return;
  }
  const int groupStart = startIt.value();
  ensureGroupHighlighted(groupStart);

  auto gIt = m_codeGroups.constFind(groupStart);
  if (gIt == m_codeGroups.constEnd()) {
    return;
  }
  const CachedCodeGroup &group = gIt.value();
  const int lineOffset = blockNum - group.m_startBlock;
  if (lineOffset < 0 || lineOffset >= group.m_perBlockTokens.size()) {
    return;
  }

  for (const auto &tok : group.m_perBlockTokens[lineOffset]) {
    if (tok.m_styleIndex >= 0 && tok.m_styleIndex < group.m_styles.size()) {
      setFormat(tok.m_offset, tok.m_length, group.m_styles[tok.m_styleIndex]);
    }
  }
}

void RichTextHighlighter::highlightSpellCheck(const QTextBlock &p_block, const QString &p_text) {
  if (p_text.isEmpty() || !m_spellCheckEnabled) {
    return;
  }

  // Collect inline-code character intervals in this block so we never underline inline code.
  struct Interval {
    int start = 0;
    int end = 0;
  };
  QVector<Interval> codeSpans;
  const int blockPos = p_block.position();
  for (auto it = p_block.begin(); !it.atEnd(); ++it) {
    const QTextFragment frag = it.fragment();
    if (frag.isValid() && frag.charFormat().boolProperty(c_richTextInlineCodeProperty)) {
      const int s = frag.position() - blockPos;
      codeSpans.append({s, s + frag.length()});
    }
  }

  auto *data = TextBlockData::get(p_block);
  if (!SpellCheckHighlightHelper::checkBlock(p_block, p_text, m_autoDetectLanguageEnabled)) {
    return;
  }
  auto spellData = data->getBlockSpellCheckData();
  if (!spellData || !spellData->isValid(p_block.revision()) || spellData->isEmpty()) {
    return;
  }

  for (const auto &seg : spellData->m_misspellings) {
    const int segStart = seg.m_offset;
    const int segEnd = seg.m_offset + seg.m_length;
    bool overlapsCode = false;
    for (const auto &cs : codeSpans) {
      if (segStart < cs.end && segEnd > cs.start) {
        overlapsCode = true;
        break;
      }
    }
    if (overlapsCode) {
      continue;
    }
    auto fmt = QSyntaxHighlighter::format(seg.m_offset);
    fmt.setFontUnderline(true);
    fmt.setUnderlineStyle(QTextCharFormat::SpellCheckUnderline);
    fmt.setUnderlineColor(Qt::red);
    setFormat(seg.m_offset, seg.m_length, fmt);
  }
}

void RichTextHighlighter::highlightThemeOverrides(const QTextBlock &p_block,
                                                  const QString &p_text) {
  if (!m_hasBasePalette || m_activePalette == m_basePalette || p_text.isEmpty()) {
    return;
  }
  const int blockPos = p_block.position();
  const bool isBq = p_block.blockFormat().boolProperty(c_richTextBlockquoteProperty);
  auto isThemeOwnedColor = [](bool p_hasProp, const QColor &p_cur, const QColor &p_baseThemeColor) {
    if (!p_hasProp || !p_cur.isValid()) {
      return true;
    }
    return p_baseThemeColor.isValid() && p_cur == p_baseThemeColor;
  };

  for (auto it = p_block.begin(); !it.atEnd(); ++it) {
    const QTextFragment frag = it.fragment();
    if (!frag.isValid()) {
      continue;
    }
    const int start = frag.position() - blockPos;
    const int len = frag.length();
    if (start < 0 || len <= 0) {
      continue;
    }
    const QTextCharFormat cfmt = frag.charFormat();
    const bool hasFg =
        cfmt.hasProperty(QTextFormat::ForegroundBrush) && cfmt.foreground().style() != Qt::NoBrush;
    const bool hasBg =
        cfmt.hasProperty(QTextFormat::BackgroundBrush) && cfmt.background().style() != Qt::NoBrush;
    const QColor curFg = hasFg ? cfmt.foreground().color() : QColor();
    const QColor curBg = hasBg ? cfmt.background().color() : QColor();

    QTextCharFormat overlay;
    bool apply = false;

    if (cfmt.boolProperty(c_richTextInlineCodeProperty)) {
      if (isThemeOwnedColor(hasBg, curBg, m_basePalette.m_inlineCodeBg) &&
          m_activePalette.m_inlineCodeBg.isValid()) {
        overlay.setBackground(m_activePalette.m_inlineCodeBg);
        apply = true;
      }
      if (isThemeOwnedColor(hasFg, curFg, m_basePalette.m_inlineCodeFg)) {
        const QColor targetFg = m_activePalette.m_inlineCodeFg.isValid()
                                    ? m_activePalette.m_inlineCodeFg
                                    : m_activePalette.m_baseFg;
        if (targetFg.isValid() && (hasFg || m_activePalette.m_inlineCodeFg.isValid())) {
          overlay.setForeground(targetFg);
          apply = true;
        }
      }
    } else if (cfmt.isAnchor()) {
      const bool linkFgThemeOwned =
          isThemeOwnedColor(hasFg, curFg, m_basePalette.m_linkFg) ||
          (!m_basePalette.m_linkFg.isValid() && curFg == QColor(0, 0, 255));
      if (linkFgThemeOwned) {
        const QColor targetFg =
            m_activePalette.m_linkFg.isValid() ? m_activePalette.m_linkFg : QColor(0, 0, 255);
        overlay.setForeground(targetFg);
        apply = true;
      }
      if (isThemeOwnedColor(hasBg, curBg, m_basePalette.m_linkBg)) {
        if (m_activePalette.m_linkBg.isValid()) {
          overlay.setBackground(m_activePalette.m_linkBg);
          apply = true;
        } else if (hasBg && m_activePalette.m_baseBg.isValid()) {
          overlay.setBackground(m_activePalette.m_baseBg);
          apply = true;
        }
      }
      const bool baseUnderline =
          m_basePalette.m_linkHasUnderline ? m_basePalette.m_linkUnderline : true;
      if (cfmt.fontUnderline() == baseUnderline) {
        const bool targetUnderline =
            m_activePalette.m_linkHasUnderline ? m_activePalette.m_linkUnderline : true;
        if (targetUnderline != baseUnderline) {
          overlay.setFontUnderline(targetUnderline);
          apply = true;
        }
      }
    } else if (isBq && isThemeOwnedColor(hasFg, curFg, m_basePalette.m_blockquoteFg)) {
      const QColor targetFg = m_activePalette.m_blockquoteFg.isValid()
                                  ? m_activePalette.m_blockquoteFg
                                  : m_activePalette.m_baseFg;
      if (targetFg.isValid() && (hasFg || m_activePalette.m_blockquoteFg.isValid())) {
        overlay.setForeground(targetFg);
        apply = true;
      }
    }

    if (apply) {
      setFormat(start, len, overlay);
    }
  }
}

void RichTextHighlighter::highlightBlock(const QString &p_text) {
  const QTextBlock block = currentBlock();
  if (!block.isValid()) {
    return;
  }
  if (isCodeBlock(block)) {
    if (m_hasBasePalette && m_activePalette != m_basePalette && !p_text.isEmpty()) {
      const QColor targetFg = m_activePalette.m_codeBlockFg.isValid()
                                  ? m_activePalette.m_codeBlockFg
                                  : m_activePalette.m_baseFg;
      if (targetFg.isValid()) {
        QTextCharFormat baseFmt;
        baseFmt.setForeground(targetFg);
        setFormat(0, p_text.size(), baseFmt);
      }
    }
    highlightCodeBlock(block);
  } else {
    highlightThemeOverrides(block, p_text);
    highlightSpellCheck(block, p_text);
  }
}

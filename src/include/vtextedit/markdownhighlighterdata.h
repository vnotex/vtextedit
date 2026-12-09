#ifndef MARKDOWNHIGHLIGHTERDATA_H
#define MARKDOWNHIGHLIGHTERDATA_H

#include <QTextCharFormat>
#include <QVector>

#include "vtextedit_export.h"
#include <vtextedit/global.h>

namespace vte {
namespace md {
class HighlighterConfig {
public:
  // Whether enable math extension.
  bool m_mathExtEnabled = false;

  // Whether enable code block syntax highlight.
  bool m_codeBlockHighlightEnabled = true;

  // Whether enable syntax highlight of the LaTeX source of display math
  // ($$...$$). Only effective when m_mathExtEnabled is true.
  bool m_mathHighlightEnabled = true;
};

enum HighlightBlockState {
  // QTextBlock::userState() will return -1 if not defined.
  Normal = -1,

  // A fenced code block.
  CodeBlockStart,
  CodeBlock,
  CodeBlockEnd,
};

// Best-effort, AST-derived context of a text block.
struct VTEXTEDIT_EXPORT BlockContext {
  // True when the data below came from a parse result matching the current
  // document timestamp. Only fresh data may be used to insert text.
  bool m_fresh = false;

  // True when there is any usable data at all (fresh or stale).
  bool m_valid = false;

  // May be derived from a stale result; used only to suppress continuation.
  bool m_inFencedCode = false;

  // Number of enclosing block quotes (0 if none/unknown).
  int m_quoteDepth = 0;
};

// Inclusive AST ITEM block extent; marker bounds are half-open UTF-16 columns
// within m_startBlock, independent of edits in preceding blocks.
// Parent indexes refer to the nearest included ITEM in the same source-ordered vector.
struct ListItemRange {
  int m_startBlock = -1;
  int m_endBlock = -1;
  int m_markerStart = -1;
  int m_markerEnd = -1;
  int m_parent = -1;
};

// One continuous region for a certain markdown highlight style
// within a QTextBlock.
struct HLUnit {
  bool operator==(const HLUnit &p_a) const {
    return start == p_a.start && length == p_a.length && styleIndex == p_a.styleIndex;
  }

  QString toString() const {
    return QStringLiteral("HLUnit %1 %2 %3").arg(start).arg(length).arg(styleIndex);
  }

  // Highlight offset @start and @length with style @styleIndex.
  unsigned long start = 0;
  unsigned long length = 0;
  unsigned int styleIndex = 0;
};

// One continuous region for a certain markdown highlight style
// within a QTextBlock.
struct HLUnitStyle {
  bool operator==(const HLUnitStyle &p_a) const {
    if (start != p_a.start || length != p_a.length) {
      return false;
    }

    return format == p_a.format;
  }

  // Highlight offset @start and @length.
  unsigned long start = 0;
  unsigned long length = 0;
  QTextCharFormat format;
};

struct HLUnitLess {
  bool operator()(const HLUnit &p_a, const HLUnit &p_b) const {
    if (p_a.start < p_b.start) {
      return true;
    } else if (p_a.start == p_b.start) {
      return p_a.length > p_b.length;
    } else {
      return false;
    }
  }
};

// Denote the region of a certain Markdown element.
struct ElementRegion {
  ElementRegion() = default;

  ElementRegion(int p_start, int p_end) : m_startPos(p_start), m_endPos(p_end) {}

  // Whether this region contains @p_pos.
  bool contains(int p_pos) const { return m_startPos <= p_pos && m_endPos > p_pos; }

  bool contains(const ElementRegion &p_reg) const {
    return m_startPos <= p_reg.m_startPos && m_endPos >= p_reg.m_endPos;
  }

  bool intersect(int p_start, int p_end) const {
    return !(p_end <= m_startPos || p_start >= m_endPos);
  }

  bool operator==(const ElementRegion &p_other) const {
    return (m_startPos == p_other.m_startPos && m_endPos == p_other.m_endPos);
  }

  bool operator<(const ElementRegion &p_other) const {
    if (m_startPos < p_other.m_startPos) {
      return true;
    } else if (m_startPos == p_other.m_startPos) {
      // If a < b is true, then b < a must be false.
      return m_endPos < p_other.m_endPos;
    } else {
      return false;
    }
  }

  QString toString() const { return QStringLiteral("[%1,%2)").arg(m_startPos).arg(m_endPos); }

  // The start position of the region in document.
  int m_startPos = 0;

  // The end position of the region in document.
  int m_endPos = 0;
};

// Parser-proven element extent and its syntax spans, in absolute half-open UTF-16 positions.
// URL candidates have no syntax spans: shortening is an editor policy.
struct ConcealRange : ElementRegion {
  MarkdownConcealElement m_element = MarkdownConcealElement::None;
  int m_firstSpan = 0;
  int m_spanCount = 0;
};

struct ConcealRanges {
  QVector<ConcealRange> m_elements;
  QVector<ElementRegion> m_spans;

  bool isEmpty() const { return m_elements.isEmpty(); }
  void clear() {
    m_elements.clear();
    m_spans.clear();
  }
};

// A Markdown link, including explicit/reference links and linkified text.
struct LinkInfo {
  // Absolute, half-open UTF-16 source extent of the complete link.
  ElementRegion m_region;
  // Parser-resolved destination, not the raw source spelling.
  QString m_destination;
};

// One image link found by the parse that produced the current highlighting,
// carrying exactly what the two consumers of the highlighter's image channel
// need: PreviewMgr, to fetch and scale the preview, and VNote's context menu,
// to answer "is there an image under the cursor?".
//
// Deliberately NOT unified with the snapshot-side image struct: that one is
// content-oriented and needs alt text, title, resolved path and existence
// flags, none of which matter here. They share machinery, not a data type.
struct ImageLinkInfo {
  // How the image is spelled in the source. VNote's `Image > Set Size…` action
  // branches on it, and must never regenerate an HTML tag it did not author.
  enum class Syntax { Markdown, Html };

  ImageLinkInfo() = default;

  ImageLinkInfo(const ElementRegion &p_region, const QString &p_destination, int p_width,
                int p_height)
      : m_region(p_region), m_destination(p_destination), m_width(p_width), m_height(p_height) {}

  // The whole `![alt](dest)` construct, or the whole `<img …>` tag, in document
  // positions.
  ElementRegion m_region;

  // cmark-resolved destination: entities and backslash escapes are already
  // unescaped and any angle brackets stripped. NOT the raw source spelling, so
  // it must never be used to compute a replacement length.
  QString m_destination;

  // Declared size: from the `=WxH` extension for Markdown, from the `width` /
  // `height` attributes for HTML. 0 means unspecified for that axis.
  int m_width = 0;
  int m_height = 0;

  Syntax m_syntax = Syntax::Markdown;

  // Carried so a Markdown -> HTML size conversion can spell `alt` and `title`
  // without re-parsing the document. Decoded, like m_destination.
  QString m_alt;
  QString m_title;
};

// One heading found by the parse that produced the current highlighting.
//
// Carries what the editor-side outline needs: the level, the position, and the
// two AST-derived strings. Both are built from the same filtered inline walk
// (images, inline HTML and footnote markers contribute to neither), but they
// normalize whitespace differently, which is why there are two fields:
// m_title synthesizes a space for a line break and is trimmed, for display;
// m_anchorText mirrors markdown-it-anchor's raw concatenation of the surviving
// token content, dropping breaks entirely and preserving boundary whitespace,
// so its slug matches the preview's id.
//
// The editor and immutable MarkdownDocument use this same extraction with the
// effective parser profile. Native rendering supplies final unique heading IDs.
struct HeadingInfo {
  // Absolute, half-open UTF-16 document offsets, same convention as
  // ElementRegion.
  int m_startPos = 0;
  int m_endPos = 0;

  // Zero-based source line, including enclosing block-container offsets.
  int m_startLine = -1;

  // Zero-based final HTML order: main body, then referenced footnotes by
  // assigned number. Hidden definitions have -1 and must not reserve IDs.
  int m_renderOrder = -1;

  // 1..6, as reported by cmark.
  int m_level = -1;

  // No inline AST children, unlike image/HTML-only headings with an empty title.
  bool m_isEmpty = false;
  // Underlined heading syntax rather than hash-style ATX.
  bool m_isSetext = false;

  // AST-derived rendered text of the heading, trimmed. For display.
  QString m_title;

  // Slugify input, mirroring markdown-it-anchor's raw concatenation of the
  // heading's `text` and `code_inline` token content. Deliberately NOT trimmed
  // and with no whitespace synthesized for line breaks, so the slug matches the
  // preview's id.
  QString m_anchorText;
};

// Fenced code block only.
struct VTEXTEDIT_EXPORT FencedCodeBlock {
  bool equalContent(const FencedCodeBlock &p_block) const {
    return p_block.m_lang == m_lang && p_block.m_text == m_text;
  }

  void updateNonContent(const FencedCodeBlock &p_block) {
    m_startPos = p_block.m_startPos;
    m_startBlock = p_block.m_startBlock;
    m_endBlock = p_block.m_endBlock;
  }

  QString toString() const {
    return QStringLiteral("codeblock startPos %1 [%2,%3] lang %4")
        .arg(m_startPos)
        .arg(m_startBlock)
        .arg(m_endBlock)
        .arg(m_lang);
  }

  bool contains(int p_blockNumber) const {
    return m_startBlock <= p_blockNumber && p_blockNumber <= m_endBlock;
  }

  bool hasHighlight(int p_blockNumber) const {
    if (!contains(p_blockNumber)) {
      return false;
    }

    if (m_highlights.isEmpty()) {
      return false;
    }

    const int idx = p_blockNumber - m_startBlock;
    Q_ASSERT(m_highlights.size() == (m_endBlock - m_startBlock + 1));
    return idx >= 0 && idx < m_highlights.size();
  }

  const QVector<HLUnitStyle> &getHighlight(int p_blockNumber) const {
    Q_ASSERT(hasHighlight(p_blockNumber));
    return m_highlights[p_blockNumber - m_startBlock];
  }

  // Global position of the start.
  int m_startPos = 0;

  // Including the fences.
  int m_startBlock = 0;
  int m_endBlock = 0;

  QString m_lang;

  QString m_text;

  // Highlights for [m_startBlock, m_endBlock].
  QVector<QVector<HLUnitStyle>> m_highlights;
};

struct MathBlock {
  bool equalContent(const MathBlock &p_block) const { return m_text == p_block.m_text; }

  void updateNonContent(const MathBlock &p_block) {
    m_blockNumber = p_block.m_blockNumber;
    m_previewedAsBlock = p_block.m_previewedAsBlock;
    m_index = p_block.m_index;
    m_length = p_block.m_length;
  }

  // Block number for in-place preview.
  int m_blockNumber = -1;

  // Whether it should be previewed as block or not.
  bool m_previewedAsBlock = false;

  // Start index wihtin block with number m_blockNumber, including the start
  // mark.
  int m_index = -1;

  // Length of this mathjax in block with number m_blockNumber, including the
  // end mark.
  int m_length = -1;

  QString m_text;
};

struct VTEXTEDIT_EXPORT TableBlock {
  bool isValid() const { return m_startPos > -1 && m_endPos >= m_startPos; }

  void clear() {
    m_startPos = m_endPos = -1;
    m_borders.clear();
  }

  QString toString() const {
    return QStringLiteral("table [%1,%2) borders %3")
        .arg(m_startPos)
        .arg(m_endPos)
        .arg(m_borders.size());
  }

  int m_startPos = -1;
  int m_endPos = -1;

  // Global position of the table borders in ascending order.
  QVector<int> m_borders;
};
enum FoldingRegionType { Heading, FencedCode, Blockquote, Table, Math, FrontMatter };

struct VTEXTEDIT_EXPORT FoldingRegion {
  int m_startBlock = -1;
  int m_endBlock = -1;
  FoldingRegionType m_type = Heading;
  int m_level = 0;
};

} // namespace md
} // namespace vte

#endif // MARKDOWNHIGHLIGHTERDATA_H

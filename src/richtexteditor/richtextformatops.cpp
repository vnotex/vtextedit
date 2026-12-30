#include "richtextformatops.h"

#include "richtexthtmlcodec.h"
#include "richtextproperties.h"
#include <vtextedit/theme.h>
#include <vtextedit/vtextedit.h>

#include <QApplication>
#include <QClipboard>
#include <QFontDatabase>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMimeData>
#include <QPalette>
#include <QPointer>
#include <QTextBlock>
#include <QTextBlockFormat>
#include <QTextCharFormat>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextDocumentFragment>
#include <QTextFragment>
#include <QTextImageFormat>
#include <QTextList>
#include <QTextTable>
#include <QTextTableCell>
#include <QTextTableCellFormat>
#include <QTextTableFormat>
#include <QVector>

using namespace vte;

namespace {
constexpr qreal c_defaultBlockquoteHorizontalMargin = 24.0;
constexpr qreal c_defaultCodeBlockMargin = 8.0;

struct BlockMargins {
  qreal m_top = 0.0;
  qreal m_bottom = 0.0;
  qreal m_left = 0.0;
  qreal m_right = 0.0;
};

QString systemMonospaceFamily() {
  return QFontDatabase::systemFont(QFontDatabase::FixedFont).family();
}

QString themedCodeFontFamily(const Theme *p_theme, Theme::RichTextStyle p_style) {
  if (p_theme) {
    const auto &fmt = p_theme->richTextStyle(p_style);
    if (!fmt.m_fontFamily.isEmpty()) {
      return fmt.m_fontFamily;
    }
  }
  return systemMonospaceFamily();
}

QColor themedCodeBackground(const VTextEdit *p_textEdit, const Theme *p_theme,
                            Theme::RichTextStyle p_style) {
  if (p_theme) {
    const QColor c = p_theme->richTextStyle(p_style).backgroundColor();
    if (c.isValid()) {
      return c;
    }
  }
  const QColor base = p_textEdit->palette().color(QPalette::Base);
  return (base.value() > 128) ? QColor(0xF2, 0xF3, 0xF5) : QColor(0x2B, 0x2F, 0x36);
}

BlockMargins themedCodeBlockPadding(const Theme *p_theme) {
  BlockMargins p{0.0, 0.0, 0.0, 0.0};
  if (p_theme) {
    const auto &fmt = p_theme->richTextStyle(Theme::CodeBlock);
    if (fmt.m_hasPaddingTop) {
      p.m_top = fmt.m_paddingTop;
    }
    if (fmt.m_hasPaddingBottom) {
      p.m_bottom = fmt.m_paddingBottom;
    }
    if (fmt.m_hasPaddingLeft) {
      p.m_left = fmt.m_paddingLeft;
    }
    if (fmt.m_hasPaddingRight) {
      p.m_right = fmt.m_paddingRight;
    }
  }
  return p;
}

// Effective QTextBlockFormat margins reserved for code-block groups:
//   left/right = margin + padding
//   top/bottom = margin + padding (expanded to margin + paddingTop + paddingBottom
//                between two adjacent different-language code groups so Qt's
//                max(prev.bottom, cur.top) margin collapsing still leaves both
//                facing paddings plus the transparent outer margin).
BlockMargins themedCodeBlockMargins(const Theme *p_theme) {
  BlockMargins m{c_defaultCodeBlockMargin, c_defaultCodeBlockMargin, c_defaultCodeBlockMargin,
                 c_defaultCodeBlockMargin};
  if (p_theme) {
    const auto &fmt = p_theme->richTextStyle(Theme::CodeBlock);
    if (fmt.m_hasMarginTop) {
      m.m_top = fmt.m_marginTop;
    }
    if (fmt.m_hasMarginBottom) {
      m.m_bottom = fmt.m_marginBottom;
    }
    if (fmt.m_hasMarginLeft) {
      m.m_left = fmt.m_marginLeft;
    }
    if (fmt.m_hasMarginRight) {
      m.m_right = fmt.m_marginRight;
    }
  }
  const BlockMargins pad = themedCodeBlockPadding(p_theme);
  m.m_top += pad.m_top;
  m.m_bottom += pad.m_bottom;
  m.m_left += pad.m_left;
  m.m_right += pad.m_right;
  return m;
}

BlockMargins themedBlockquoteMargins(const Theme *p_theme) {
  BlockMargins m{0.0, 0.0, c_defaultBlockquoteHorizontalMargin,
                 c_defaultBlockquoteHorizontalMargin};
  if (p_theme) {
    const auto &fmt = p_theme->richTextStyle(Theme::Blockquote);
    if (fmt.m_hasMarginTop) {
      m.m_top = fmt.m_marginTop;
    }
    if (fmt.m_hasMarginBottom) {
      m.m_bottom = fmt.m_marginBottom;
    }
    if (fmt.m_hasMarginLeft) {
      m.m_left = fmt.m_marginLeft;
    }
    if (fmt.m_hasMarginRight) {
      m.m_right = fmt.m_marginRight;
    }
  }
  return m;
}

QColor themedLinkColor(const VTextEdit *p_textEdit, const Theme *p_theme) {
  if (p_theme) {
    const QColor c = p_theme->richTextStyle(Theme::Link).textColor();
    if (c.isValid()) {
      return c;
    }
  }
  const QColor c = p_textEdit->palette().color(QPalette::Link);
  return c.isValid() ? c : QColor(0x09, 0x69, 0xDA);
}

bool themedLinkUnderline(const Theme *p_theme) {
  if (p_theme) {
    const auto &fmt = p_theme->richTextStyle(Theme::Link);
    if (fmt.m_hasUnderline) {
      return fmt.m_underline;
    }
  }
  return true;
}

// Build a QTextCharFormat carrying all character-level properties configured on
// a Theme::RichTextStyle entry (font family, font size, foreground, optional
// background, bold/italic/underline/strikethrough).
QTextCharFormat themedCharProperties(const Theme *p_theme, Theme::RichTextStyle p_style,
                                     bool p_includeBackground) {
  QTextCharFormat out;
  if (!p_theme) {
    return out;
  }
  const auto &fmt = p_theme->richTextStyle(p_style);
  if (!fmt.m_fontFamily.isEmpty()) {
    out.setFontFamilies(QStringList{fmt.m_fontFamily});
  }
  if (fmt.m_fontPointSize > 0) {
    out.setFontPointSize(fmt.m_fontPointSize);
  }
  if (fmt.textColor().isValid()) {
    out.setForeground(fmt.textColor());
  }
  if (p_includeBackground && fmt.backgroundColor().isValid()) {
    out.setBackground(fmt.backgroundColor());
  }
  if (fmt.m_hasBold) {
    out.setFontWeight(fmt.m_bold ? QFont::Bold : QFont::Normal);
  }
  if (fmt.m_hasItalic) {
    out.setFontItalic(fmt.m_italic);
  }
  if (fmt.m_hasUnderline) {
    out.setFontUnderline(fmt.m_underline);
  }
  if (fmt.m_hasStrikeThrough) {
    out.setFontStrikeOut(fmt.m_strikeThrough);
  }
  return out;
}

void clearThemedCharProperties(QTextCharFormat &p_target, const Theme *p_theme,
                               Theme::RichTextStyle p_style, bool p_includeBackground) {
  if (!p_theme) {
    return;
  }
  const auto &fmt = p_theme->richTextStyle(p_style);
  if (!fmt.m_fontFamily.isEmpty()) {
    p_target.clearProperty(QTextFormat::FontFamilies);
  }
  if (fmt.m_fontPointSize > 0) {
    p_target.clearProperty(QTextFormat::FontPointSize);
  }
  if (fmt.textColor().isValid() && p_target.boolProperty(c_richTextThemeOwnedFgProperty)) {
    p_target.clearProperty(QTextFormat::ForegroundBrush);
    p_target.clearProperty(c_richTextThemeOwnedFgProperty);
  }
  if (p_includeBackground && fmt.backgroundColor().isValid() &&
      p_target.boolProperty(c_richTextThemeOwnedBgProperty)) {
    p_target.clearProperty(QTextFormat::BackgroundBrush);
    p_target.clearProperty(c_richTextThemeOwnedBgProperty);
  }
  if (fmt.m_hasBold) {
    p_target.clearProperty(QTextFormat::FontWeight);
  }
  if (fmt.m_hasItalic) {
    p_target.clearProperty(QTextFormat::FontItalic);
  }
  if (fmt.m_hasUnderline) {
    p_target.clearProperty(QTextFormat::FontUnderline);
    p_target.clearProperty(QTextFormat::TextUnderlineStyle);
  }
  if (fmt.m_hasStrikeThrough) {
    p_target.clearProperty(QTextFormat::FontStrikeOut);
  }
}
bool isSameCodeGroup(const QTextBlock &p_a, const QTextBlock &p_b) {
  if (!p_a.isValid() || !p_b.isValid()) {
    return false;
  }
  // Respect frame/table-cell boundaries: blocks in different frames or cells
  // are never part of the same visual code-block group.
  QTextCursor ca(p_a);
  QTextCursor cb(p_b);
  if (ca.currentFrame() != cb.currentFrame()) {
    return false;
  }
  if (QTextTable *table = ca.currentTable()) {
    const QTextTableCell cellA = table->cellAt(ca);
    const QTextTableCell cellB = table->cellAt(cb);
    if (cellA.row() != cellB.row() || cellA.column() != cellB.column()) {
      return false;
    }
  }
  const auto fa = p_a.blockFormat();
  const auto fb = p_b.blockFormat();
  return fa.boolProperty(c_richTextCodeBlockProperty) &&
         fb.boolProperty(c_richTextCodeBlockProperty) &&
         fa.stringProperty(c_richTextCodeBlockLanguageProperty) ==
             fb.stringProperty(c_richTextCodeBlockLanguageProperty);
}

// Apply outer top/bottom margins on first/last blocks of each contiguous
// same-language code-block group touching [p_firstBlock, p_lastBlock], and
// 0 margin between interior lines. Caller owns any surrounding edit block.
void normalizeCodeBlockMarginsInEdit(QTextCursor &p_edit, QTextDocument *p_doc, int p_firstBlock,
                                     int p_lastBlock, const Theme *p_theme,
                                     bool *p_openedEditBlock = nullptr,
                                     bool p_joinPreviousEditBlock = false) {
  if (!p_doc || p_doc->blockCount() <= 0) {
    return;
  }
  const int maxIdx = p_doc->blockCount() - 1;
  const int startIdx = qBound(0, p_firstBlock - 1, maxIdx);
  const int endIdx = qBound(startIdx, p_lastBlock + 1, maxIdx);

  QTextBlock first = p_doc->findBlockByNumber(startIdx);
  while (first.isValid() && isSameCodeGroup(first.previous(), first)) {
    first = first.previous();
  }
  QTextBlock last = p_doc->findBlockByNumber(endIdx);
  while (last.isValid() && isSameCodeGroup(last, last.next())) {
    last = last.next();
  }

  const BlockMargins cm = themedCodeBlockMargins(p_theme);
  const BlockMargins pad = themedCodeBlockPadding(p_theme);
  for (QTextBlock b = first; b.isValid(); b = b.next()) {
    if (b.blockFormat().boolProperty(c_richTextCodeBlockProperty)) {
      const bool isGroupStart = !isSameCodeGroup(b.previous(), b);
      const bool isGroupEnd = !isSameCodeGroup(b, b.next());
      auto sameContainer = [](const QTextBlock &x, const QTextBlock &y) {
        if (!x.isValid() || !y.isValid()) {
          return false;
        }
        QTextCursor cx(x);
        QTextCursor cy(y);
        if (cx.currentFrame() != cy.currentFrame()) {
          return false;
        }
        if (QTextTable *t = cx.currentTable()) {
          const auto a = t->cellAt(cx);
          const auto c = t->cellAt(cy);
          return a.row() == c.row() && a.column() == c.column();
        }
        return true;
      };
      const bool prevIsOtherCode =
          isGroupStart && sameContainer(b.previous(), b) &&
          b.previous().blockFormat().boolProperty(c_richTextCodeBlockProperty);
      const bool nextIsOtherCode = isGroupEnd && sameContainer(b, b.next()) &&
                                   b.next().blockFormat().boolProperty(c_richTextCodeBlockProperty);
      // When two different-language code groups touch in the same container, Qt
      // collapses their margins with max(prev.bottom, cur.top); add the facing
      // padding so both paddings plus the transparent outer margin fit.
      const qreal desiredTop =
          isGroupStart ? (cm.m_top + (prevIsOtherCode ? pad.m_bottom : 0.0)) : 0.0;
      const qreal desiredBottom =
          isGroupEnd ? (cm.m_bottom + (nextIsOtherCode ? pad.m_top : 0.0)) : 0.0;
      QTextBlockFormat bfmt = b.blockFormat();
      if (!qFuzzyCompare(bfmt.topMargin() + 1.0, desiredTop + 1.0) ||
          !qFuzzyCompare(bfmt.bottomMargin() + 1.0, desiredBottom + 1.0)) {
        if (p_openedEditBlock && !*p_openedEditBlock) {
          if (p_joinPreviousEditBlock) {
            p_edit.joinPreviousEditBlock();
          } else {
            p_edit.beginEditBlock();
          }
          *p_openedEditBlock = true;
        }
        bfmt.setTopMargin(desiredTop);
        bfmt.setBottomMargin(desiredBottom);
        p_edit.setPosition(b.position());
        p_edit.setBlockFormat(bfmt);
      }
    }
    if (b == last) {
      break;
    }
  }
}
// Qt's serializable heading scale (FontSizeAdjustment in [-1, +3]).
int headingSizeAdjustment(int p_level) {
  switch (p_level) {
  case 1:
    return 3;
  case 2:
    return 2;
  case 3:
    return 1;
  case 4:
    return 0;
  case 5:
    return -1;
  case 6:
    return -1;
  default:
    return 0;
  }
}

bool isCodeBlock(const QTextBlock &p_block) {
  return p_block.isValid() && p_block.blockFormat().boolProperty(c_richTextCodeBlockProperty);
}

struct TextRange {
  int m_start = 0;
  int m_end = 0;
};

QVector<QTextBlock> collectAffectedBlocks(QTextDocument *p_doc, const QTextCursor &p_cursor,
                                          bool &p_isComplexSelection);

// Collect non-code-block character ranges covered by @p_cursor's selection,
// respecting complex rectangular table cell selections.
QVector<TextRange> collectNonCodeSelectionRanges(QTextDocument *p_doc,
                                                 const QTextCursor &p_cursor) {
  QVector<TextRange> ranges;
  if (!p_doc || !p_cursor.hasSelection()) {
    return ranges;
  }
  bool complex = false;
  const auto blocks = collectAffectedBlocks(p_doc, p_cursor, complex);
  const int selStart = p_cursor.selectionStart();
  const int selEnd = p_cursor.selectionEnd();
  for (const QTextBlock &b : blocks) {
    if (isCodeBlock(b)) {
      continue;
    }
    const int bStart = b.position();
    const int bEnd = bStart + b.length() - 1;
    const int s = complex ? bStart : qMax(bStart, selStart);
    const int e = complex ? bEnd : qMin(bEnd, selEnd);
    if (s < e) {
      ranges.append({s, e});
    }
  }
  return ranges;
}

// Resolve the representative QTextCharFormat for toggle direction on @p_cursor,
// skipping code blocks so mixed selections derive toggle state from normal text.
bool resolveToggleSourceCharFormat(const VTextEdit *p_textEdit, QTextCharFormat &p_outFormat) {
  const QTextCursor cursor = p_textEdit->textCursor();
  if (!cursor.hasSelection()) {
    if (isCodeBlock(cursor.block())) {
      return false;
    }
    p_outFormat = cursor.charFormat();
    return true;
  }
  auto *doc = p_textEdit->document();
  auto probeCharAt = [doc, &p_outFormat](int p_pos) {
    // Probe the first character inside the eligible selected range so the format
    // always comes from selected normal text (never an unselected prefix or an
    // adjacent code block).
    QTextCursor probe(doc);
    probe.setPosition(p_pos);
    probe.setPosition(p_pos + 1, QTextCursor::KeepAnchor);
    p_outFormat = probe.charFormat();
    return true;
  };
  if (!cursor.hasComplexSelection()) {
    const int selStart = cursor.selectionStart();
    const int selEnd = cursor.selectionEnd();
    QTextBlock firstBlock = doc->findBlock(selStart);
    QTextBlock lastBlock = doc->findBlock(selEnd);
    if (selEnd > selStart && lastBlock.isValid() && lastBlock.position() == selEnd &&
        lastBlock != firstBlock) {
      lastBlock = lastBlock.previous();
    }
    for (QTextBlock b = firstBlock; b.isValid(); b = b.next()) {
      if (!isCodeBlock(b)) {
        const int bStart = b.position();
        const int bEnd = bStart + b.length() - 1;
        const int s = qMax(bStart, selStart);
        const int e = qMin(bEnd, selEnd);
        if (s < e) {
          return probeCharAt(s);
        }
      }
      if (b == lastBlock) {
        break;
      }
    }
    return false;
  }
  const auto ranges = collectNonCodeSelectionRanges(doc, cursor);
  if (ranges.isEmpty()) {
    return false;
  }
  return probeCharAt(ranges.first().m_start);
}

bool mergeCharFormatOnSelectionOrCursor(VTextEdit *p_textEdit, const QTextCharFormat &p_fmt) {
  QTextCursor cursor = p_textEdit->textCursor();
  if (!cursor.hasSelection()) {
    if (isCodeBlock(cursor.block())) {
      return false;
    }
    p_textEdit->mergeCurrentCharFormat(p_fmt);
    return true;
  }
  const auto ranges = collectNonCodeSelectionRanges(p_textEdit->document(), cursor);
  if (ranges.isEmpty()) {
    return false;
  }
  QTextCursor edit(p_textEdit->document());
  edit.setPosition(ranges.last().m_end);
  edit.beginEditBlock();
  for (const auto &r : ranges) {
    edit.setPosition(r.m_start);
    edit.setPosition(r.m_end, QTextCursor::KeepAnchor);
    edit.mergeCharFormat(p_fmt);
  }
  edit.endEditBlock();
  p_textEdit->setTextCursor(cursor);
  return true;
}

// Return the [firstBlock, lastBlock] range touched by @p_cursor.
// If selection ends at column 0 of a subsequent block, exclude that trailing block.
QPair<QTextBlock, QTextBlock> touchedBlocks(const QTextCursor &p_cursor) {
  auto *doc = p_cursor.document();
  QTextBlock first = doc->findBlock(p_cursor.selectionStart());
  int endPos = p_cursor.selectionEnd();
  if (p_cursor.hasSelection() && endPos > p_cursor.selectionStart()) {
    QTextBlock endBlock = doc->findBlock(endPos);
    if (endBlock.isValid() && endBlock.position() == endPos && endBlock != first) {
      endBlock = endBlock.previous();
    }
    return {first, endBlock.isValid() ? endBlock : first};
  }
  return {first, first};
}

// Find the character range [start, end) of the link under @p_cursor, if any.
bool findLinkRange(const QTextCursor &p_cursor, int &p_start, int &p_end, QString &p_href) {
  const QTextBlock block = p_cursor.block();
  const int pos = p_cursor.position();

  for (auto it = block.begin(); !it.atEnd(); ++it) {
    const QTextFragment frag = it.fragment();
    if (!frag.isValid()) {
      continue;
    }
    const int fStart = frag.position();
    const int fEnd = fStart + frag.length();
    if (pos < fStart || pos > fEnd) {
      continue;
    }
    const QTextCharFormat fmt = frag.charFormat();
    if (!fmt.isAnchor() || fmt.anchorHref().isEmpty()) {
      continue;
    }
    // Prefer fragment containing pos strictly, or touching from left if at end.
    p_href = fmt.anchorHref();
    p_start = fStart;
    p_end = fEnd;

    // Expand across adjacent fragments with the exact same href.
    auto prevIt = it;
    while (prevIt != block.begin()) {
      --prevIt;
      const QTextFragment pf = prevIt.fragment();
      if (pf.isValid() && pf.charFormat().isAnchor() && pf.charFormat().anchorHref() == p_href &&
          pf.position() + pf.length() == p_start) {
        p_start = pf.position();
      } else {
        break;
      }
    }
    auto nextIt = it;
    ++nextIt;
    while (!nextIt.atEnd()) {
      const QTextFragment nf = nextIt.fragment();
      if (nf.isValid() && nf.charFormat().isAnchor() && nf.charFormat().anchorHref() == p_href &&
          nf.position() == p_end) {
        p_end = nf.position() + nf.length();
        ++nextIt;
      } else {
        break;
      }
    }
    return true;
  }
  return false;
}

// Locate an image format at or immediately before/after the cursor.
// Returns the cursor selecting the single U+FFFC object replacement character, or null cursor.
QTextCursor findImageCursor(const VTextEdit *p_textEdit) {
  QTextCursor cursor = p_textEdit->textCursor();
  auto *doc = p_textEdit->document();
  if (cursor.hasSelection() && cursor.selectionEnd() - cursor.selectionStart() == 1) {
    const int pos = cursor.selectionStart();
    if (doc->characterAt(pos) == QChar::ObjectReplacementCharacter) {
      QTextCursor check(doc);
      check.setPosition(pos);
      check.setPosition(pos + 1, QTextCursor::KeepAnchor);
      if (check.charFormat().isImageFormat()) {
        return check;
      }
    }
  }

  const int pos = cursor.position();
  // Check character right after cursor first, then right before cursor.
  for (int probe : {pos, pos - 1}) {
    if (probe >= 0 && doc->characterAt(probe) == QChar::ObjectReplacementCharacter) {
      QTextCursor check(doc);
      check.setPosition(probe);
      check.setPosition(probe + 1, QTextCursor::KeepAnchor);
      if (check.charFormat().isImageFormat()) {
        return check;
      }
    }
  }
  return QTextCursor();
}

void tableCellSelectionCapabilities(const QTextCursor &p_cursor, bool &p_inTable, bool &p_canMerge,
                                    bool &p_canSplit) {
  p_inTable = false;
  p_canMerge = false;
  p_canSplit = false;

  QTextTable *table = p_cursor.currentTable();
  if (!table) {
    return;
  }
  p_inTable = true;

  int firstRow = -1, numRows = -1, firstCol = -1, numCols = -1;
  p_cursor.selectedTableCells(&firstRow, &numRows, &firstCol, &numCols);
  if (firstRow >= 0 && (numRows > 1 || numCols > 1)) {
    p_canMerge = true;
  }

  const QTextTableCell cell = table->cellAt(p_cursor);
  if (cell.isValid() && (cell.rowSpan() > 1 || cell.columnSpan() > 1)) {
    p_canSplit = true;
  }
}

// Images store their source and dimensions in the character format itself. Only replace
// the text runs between embedded objects, leaving the editor's selection untouched.
void replaceTextFormats(const QTextBlock &p_block, int p_start, int p_end,
                        const QTextCharFormat &p_format) {
  if (p_start >= p_end) {
    return;
  }
  QVector<QPair<int, int>> objects;
  for (auto it = p_block.begin(); !it.atEnd(); ++it) {
    const auto fragment = it.fragment();
    if (fragment.position() >= p_end) {
      break;
    }
    const int end = fragment.position() + fragment.length();
    if (end > p_start && fragment.charFormat().objectType() != QTextFormat::NoObject) {
      objects.append({fragment.position(), end});
    }
  }
  QTextCursor range(p_block);
  auto replaceUntil = [&](int p_limit) {
    if (p_start < p_limit) {
      range.setPosition(p_start);
      range.setPosition(p_limit, QTextCursor::KeepAnchor);
      range.setCharFormat(p_format);
    }
  };
  for (const auto &[start, end] : objects) {
    replaceUntil(start);
    p_start = end;
  }
  replaceUntil(p_end);
}

void clearTextFormats(const QTextBlock &p_block, int p_start, int p_end) {
  replaceTextFormats(p_block, p_start, p_end, QTextCharFormat());
}
} // namespace

void RichTextFormatOps::toggleBold(VTextEdit *p_textEdit) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  QTextCharFormat curFmt;
  if (!resolveToggleSourceCharFormat(p_textEdit, curFmt)) {
    return;
  }
  const bool currentlyBold = curFmt.fontWeight() >= QFont::Bold;
  QTextCharFormat fmt;
  fmt.setFontWeight(currentlyBold ? QFont::Normal : QFont::Bold);
  mergeCharFormatOnSelectionOrCursor(p_textEdit, fmt);
}

void RichTextFormatOps::toggleItalic(VTextEdit *p_textEdit) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  QTextCharFormat curFmt;
  if (!resolveToggleSourceCharFormat(p_textEdit, curFmt)) {
    return;
  }
  QTextCharFormat fmt;
  fmt.setFontItalic(!curFmt.fontItalic());
  mergeCharFormatOnSelectionOrCursor(p_textEdit, fmt);
}

void RichTextFormatOps::toggleUnderline(VTextEdit *p_textEdit) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  QTextCharFormat curFmt;
  if (!resolveToggleSourceCharFormat(p_textEdit, curFmt)) {
    return;
  }
  QTextCharFormat fmt;
  fmt.setFontUnderline(!curFmt.fontUnderline());
  mergeCharFormatOnSelectionOrCursor(p_textEdit, fmt);
}

void RichTextFormatOps::toggleStrikethrough(VTextEdit *p_textEdit) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  QTextCharFormat curFmt;
  if (!resolveToggleSourceCharFormat(p_textEdit, curFmt)) {
    return;
  }
  QTextCharFormat fmt;
  fmt.setFontStrikeOut(!curFmt.fontStrikeOut());
  mergeCharFormatOnSelectionOrCursor(p_textEdit, fmt);
}

void RichTextFormatOps::toggleInlineCode(VTextEdit *p_textEdit, const Theme *p_theme) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  QTextCharFormat srcFmt;
  if (!resolveToggleSourceCharFormat(p_textEdit, srcFmt)) {
    return;
  }
  QTextCursor cursor = p_textEdit->textCursor();
  const bool isCode = srcFmt.boolProperty(c_richTextInlineCodeProperty);

  if (isCode) {
    if (cursor.hasSelection()) {
      const auto ranges = collectNonCodeSelectionRanges(p_textEdit->document(), cursor);
      if (ranges.isEmpty()) {
        return;
      }
      QTextCursor walk(p_textEdit->document());
      walk.setPosition(ranges.last().m_end);
      walk.beginEditBlock();
      for (const auto &r : ranges) {
        QTextBlock block = p_textEdit->document()->findBlock(r.m_start);
        if (!block.isValid() || isCodeBlock(block)) {
          continue;
        }
        struct Patch {
          int s;
          int e;
          QTextCharFormat fmt;
        };
        QVector<Patch> patches;
        for (auto it = block.begin(); !it.atEnd(); ++it) {
          const QTextFragment frag = it.fragment();
          const int fs = qMax(frag.position(), r.m_start);
          const int fe = qMin(frag.position() + frag.length(), r.m_end);
          if (fs >= fe || !frag.charFormat().boolProperty(c_richTextInlineCodeProperty)) {
            continue;
          }
          QTextCharFormat cfmt = frag.charFormat();
          cfmt.clearProperty(c_richTextInlineCodeProperty);
          cfmt.clearProperty(QTextFormat::FontFamilies);
          cfmt.clearProperty(QTextFormat::FontFixedPitch);
          if (cfmt.boolProperty(c_richTextThemeOwnedBgProperty)) {
            cfmt.clearProperty(QTextFormat::BackgroundBrush);
            cfmt.clearProperty(c_richTextThemeOwnedBgProperty);
          }
          clearThemedCharProperties(cfmt, p_theme, Theme::InlineCode, true);
          patches.append({fs, fe, cfmt});
        }
        for (const auto &p : patches) {
          walk.setPosition(p.s);
          walk.setPosition(p.e, QTextCursor::KeepAnchor);
          walk.setCharFormat(p.fmt);
        }
      }
      walk.endEditBlock();
    } else {
      QTextCharFormat curFmt = p_textEdit->currentCharFormat();
      curFmt.clearProperty(c_richTextInlineCodeProperty);
      curFmt.clearProperty(QTextFormat::FontFamilies);
      curFmt.clearProperty(QTextFormat::FontFixedPitch);
      if (curFmt.boolProperty(c_richTextThemeOwnedBgProperty)) {
        curFmt.clearProperty(QTextFormat::BackgroundBrush);
        curFmt.clearProperty(c_richTextThemeOwnedBgProperty);
      }
      clearThemedCharProperties(curFmt, p_theme, Theme::InlineCode, true);
      p_textEdit->setCurrentCharFormat(curFmt);
    }
  } else {
    QTextCharFormat fmt = themedCharProperties(p_theme, Theme::InlineCode, true);
    fmt.setProperty(c_richTextInlineCodeProperty, true);
    if (!fmt.hasProperty(QTextFormat::FontFamilies)) {
      fmt.setFontFamilies(QStringList{themedCodeFontFamily(p_theme, Theme::InlineCode)});
    }
    fmt.setFontFixedPitch(true);
    if (!fmt.hasProperty(QTextFormat::BackgroundBrush)) {
      fmt.setBackground(themedCodeBackground(p_textEdit, p_theme, Theme::InlineCode));
    }
    if (fmt.hasProperty(QTextFormat::BackgroundBrush)) {
      fmt.setProperty(c_richTextThemeOwnedBgProperty, true);
    }
    if (fmt.hasProperty(QTextFormat::ForegroundBrush)) {
      fmt.setProperty(c_richTextThemeOwnedFgProperty, true);
    }
    mergeCharFormatOnSelectionOrCursor(p_textEdit, fmt);
  }
}

void RichTextFormatOps::setTextColor(VTextEdit *p_textEdit, const QColor &p_color) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  QTextCursor cursor = p_textEdit->textCursor();
  if (!cursor.hasSelection() && !p_color.isValid()) {
    if (isCodeBlock(cursor.block())) {
      return;
    }
    QTextCharFormat cur = p_textEdit->currentCharFormat();
    cur.clearProperty(QTextFormat::ForegroundBrush);
    cur.clearProperty(c_richTextThemeOwnedFgProperty);
    p_textEdit->setCurrentCharFormat(cur);
    return;
  }

  QTextCharFormat fmt;
  fmt.setForeground(p_color.isValid() ? QBrush(p_color) : QBrush());
  fmt.setProperty(c_richTextThemeOwnedFgProperty, false);
  if (!cursor.hasSelection()) {
    if (isCodeBlock(cursor.block())) {
      return;
    }
    p_textEdit->mergeCurrentCharFormat(fmt);
    return;
  }

  if (!mergeCharFormatOnSelectionOrCursor(p_textEdit, fmt)) {
    return;
  }
  // Unlike other styles, applying a color finishes the selection in either drag direction.
  cursor.setPosition(cursor.selectionEnd());
  p_textEdit->setTextCursor(cursor);
}

void RichTextFormatOps::setBackgroundColor(VTextEdit *p_textEdit, const QColor &p_color) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  QTextCursor cursor = p_textEdit->textCursor();
  if (!cursor.hasSelection() && !p_color.isValid()) {
    if (isCodeBlock(cursor.block())) {
      return;
    }
    QTextCharFormat cur = p_textEdit->currentCharFormat();
    cur.clearProperty(QTextFormat::BackgroundBrush);
    cur.clearProperty(c_richTextThemeOwnedBgProperty);
    p_textEdit->setCurrentCharFormat(cur);
    return;
  }

  QTextCharFormat fmt;
  fmt.setBackground(p_color.isValid() ? QBrush(p_color) : QBrush());
  fmt.setProperty(c_richTextThemeOwnedBgProperty, false);
  if (!cursor.hasSelection()) {
    if (isCodeBlock(cursor.block())) {
      return;
    }
    p_textEdit->mergeCurrentCharFormat(fmt);
    return;
  }

  if (!mergeCharFormatOnSelectionOrCursor(p_textEdit, fmt)) {
    return;
  }
  // Unlike other styles, applying a color finishes the selection in either drag direction.
  cursor.setPosition(cursor.selectionEnd());
  p_textEdit->setTextCursor(cursor);
}

void RichTextFormatOps::setFontFamily(VTextEdit *p_textEdit, const QString &p_family) {
  if (!p_textEdit || p_textEdit->isReadOnly() || p_family.isEmpty()) {
    return;
  }
  QTextCharFormat fmt;
  fmt.setFontFamilies(QStringList{p_family});
  mergeCharFormatOnSelectionOrCursor(p_textEdit, fmt);
}

void RichTextFormatOps::setFontPointSize(VTextEdit *p_textEdit, qreal p_pointSize) {
  if (!p_textEdit || p_textEdit->isReadOnly() || p_pointSize <= 0.0) {
    return;
  }
  QTextCharFormat fmt;
  fmt.setFontPointSize(p_pointSize);
  fmt.setProperty(c_richTextExplicitFontSizeProperty, p_pointSize);
  mergeCharFormatOnSelectionOrCursor(p_textEdit, fmt);
}

void RichTextFormatOps::mergeCharFormat(VTextEdit *p_textEdit, const QTextCharFormat &p_format) {
  if (!p_textEdit || p_textEdit->isReadOnly() || p_format.propertyCount() == 0) {
    return;
  }
  QTextCharFormat fmt = p_format;
  if (fmt.hasProperty(QTextFormat::FontPointSize) && fmt.fontPointSize() > 0.0 &&
      !fmt.hasProperty(c_richTextExplicitFontSizeProperty)) {
    fmt.setProperty(c_richTextExplicitFontSizeProperty, fmt.fontPointSize());
  }
  mergeCharFormatOnSelectionOrCursor(p_textEdit, fmt);
}

void RichTextFormatOps::clearFormatting(VTextEdit *p_textEdit, const Theme *p_theme) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  QTextCursor cursor = p_textEdit->textCursor();
  bool complex = false;
  const auto blocks = collectAffectedBlocks(p_textEdit->document(), cursor, complex);
  if (blocks.isEmpty()) {
    return;
  }
  cursor.beginEditBlock();
  const QTextCharFormat cleanChar;
  if (!cursor.hasSelection()) {
    p_textEdit->setCurrentCharFormat(cleanChar);
  }

  // Reset heading level / blockquote / code block and their owned margins on touched blocks.
  int firstNum = blocks.first().blockNumber();
  int lastNum = firstNum;
  QTextCursor blockCur(p_textEdit->document());
  for (const auto &b : blocks) {
    const int number = b.blockNumber();
    firstNum = qMin(firstNum, number);
    lastNum = qMax(lastNum, number);
    if (cursor.hasSelection()) {
      const int start = b.position();
      const int end = start + b.length() - 1;
      clearTextFormats(b, complex ? start : qMax(start, cursor.selectionStart()),
                       complex ? end : qMin(end, cursor.selectionEnd()));
    }
    QTextBlockFormat bfmt = b.blockFormat();
    bfmt.setHeadingLevel(0);
    bfmt.setNonBreakableLines(false);
    bfmt.clearProperty(c_richTextBlockquoteProperty);
    bfmt.clearProperty(c_richTextCodeBlockProperty);
    bfmt.clearProperty(c_richTextCodeBlockLanguageProperty);
    bfmt.setLeftMargin(0);
    bfmt.setRightMargin(0);
    bfmt.clearProperty(QTextFormat::BlockTopMargin);
    bfmt.clearProperty(QTextFormat::BlockBottomMargin);
    bfmt.clearProperty(QTextFormat::BackgroundBrush);
    bfmt.clearProperty(c_richTextThemeOwnedBgProperty);
    blockCur.setPosition(b.position());
    blockCur.setBlockFormat(bfmt);
    blockCur.setBlockCharFormat(cleanChar);
  }
  // Re-normalize any adjacent code-block groups whose edges were exposed.
  normalizeCodeBlockMarginsInEdit(blockCur, p_textEdit->document(), firstNum, lastNum, p_theme);
  cursor.endEditBlock();
}

void RichTextFormatOps::setHeadingLevel(VTextEdit *p_textEdit, int p_level) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  const int level = qBound(0, p_level, 6);
  const QTextCursor origCursor = p_textEdit->textCursor();
  bool complex = false;
  const auto affected = collectAffectedBlocks(p_textEdit->document(), origCursor, complex);
  QVector<QTextBlock> eligible;
  eligible.reserve(affected.size());
  for (const QTextBlock &b : affected) {
    if (!isCodeBlock(b)) {
      eligible.append(b);
    }
  }
  if (eligible.isEmpty()) {
    return;
  }

  QTextCharFormat charFmt;
  if (level > 0) {
    charFmt.setFontWeight(QFont::Bold);
    charFmt.setProperty(QTextFormat::FontSizeAdjustment, headingSizeAdjustment(level));
  } else {
    charFmt.setFontWeight(QFont::Normal);
    charFmt.setProperty(QTextFormat::FontSizeAdjustment, 0);
  }

  QTextCursor edit(p_textEdit->document());
  edit.setPosition(origCursor.position());
  edit.beginEditBlock();
  for (const QTextBlock &b : eligible) {
    QTextBlockFormat bfmt = b.blockFormat();
    bfmt.setHeadingLevel(level);
    edit.setPosition(b.position());
    edit.setBlockFormat(bfmt);
    edit.mergeBlockCharFormat(charFmt);

    // Apply character formatting to all existing text in the block so populated
    // paragraphs immediately become bold and sized (or restored at level 0).
    const int textLen = b.length() - 1;
    if (textLen > 0) {
      edit.setPosition(b.position());
      edit.setPosition(b.position() + textLen, QTextCursor::KeepAnchor);
      edit.mergeCharFormat(charFmt);
    }
  }
  edit.endEditBlock();

  p_textEdit->setTextCursor(origCursor);
  if (!origCursor.hasSelection() && !isCodeBlock(origCursor.block())) {
    p_textEdit->mergeCurrentCharFormat(charFmt);
  }
}

void RichTextFormatOps::setAlignment(VTextEdit *p_textEdit, Qt::Alignment p_alignment) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  QTextCursor cursor = p_textEdit->textCursor();
  QTextBlockFormat bfmt;
  bfmt.setAlignment(p_alignment);
  cursor.beginEditBlock();
  cursor.mergeBlockFormat(bfmt);
  cursor.endEditBlock();
}

namespace {
QVector<QTextBlock> collectAffectedBlocks(QTextDocument *p_doc, const QTextCursor &p_cursor,
                                          bool &p_isComplexSelection) {
  QVector<QTextBlock> blocks;
  auto collectRange = [p_doc, &blocks](int p_start, int p_end, bool p_trimTrailingBoundary) {
    QTextBlock firstBlock = p_doc->findBlock(p_start);
    QTextBlock lastBlock = p_doc->findBlock(p_end);
    if (p_trimTrailingBoundary && p_end > p_start && lastBlock.isValid() &&
        lastBlock.position() == p_end && lastBlock != firstBlock) {
      lastBlock = lastBlock.previous();
    }
    for (QTextBlock block = firstBlock; block.isValid(); block = block.next()) {
      blocks.append(block);
      if (block == lastBlock) {
        break;
      }
    }
  };

  p_isComplexSelection = p_cursor.hasComplexSelection();
  if (p_isComplexSelection) {
    int firstRow = -1, numRows = -1, firstCol = -1, numCols = -1;
    p_cursor.selectedTableCells(&firstRow, &numRows, &firstCol, &numCols);
    if (auto *table = p_cursor.currentTable(); table && numRows > 0 && numCols > 0) {
      for (int r = firstRow; r < firstRow + numRows; ++r) {
        for (int c = firstCol; c < firstCol + numCols; ++c) {
          const QTextTableCell cell = table->cellAt(r, c);
          if (cell.isValid()) {
            collectRange(cell.firstPosition(), cell.lastPosition(), false);
          }
        }
      }
    }
  }
  if (blocks.isEmpty()) {
    collectRange(p_cursor.selectionStart(), p_cursor.selectionEnd(), true);
  }
  return blocks;
}

void toggleListWithMarker(VTextEdit *p_textEdit, QTextListFormat::Style p_style,
                          QTextBlockFormat::MarkerType p_targetMarker) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  QTextDocument *doc = p_textEdit->document();
  QTextCursor cursor = p_textEdit->textCursor();
  bool isComplexSelection = false;
  const QVector<QTextBlock> affectedBlocks = collectAffectedBlocks(doc, cursor, isComplexSelection);
  if (affectedBlocks.isEmpty()) {
    return;
  }

  bool allSameStyle = true;
  bool allSameKind = true;
  for (const QTextBlock &block : affectedBlocks) {
    QTextList *list = block.textList();
    const bool styleMatches = list && list->format().style() == p_style;
    if (!styleMatches) {
      allSameStyle = false;
      allSameKind = false;
      break;
    }
    if (block.blockFormat().marker() != p_targetMarker) {
      allSameKind = false;
    }
  }

  cursor.beginEditBlock();
  if (allSameKind) {
    for (const QTextBlock &block : affectedBlocks) {
      if (auto *lst = block.textList()) {
        lst->remove(block);
      }
      QTextCursor bc(block);
      QTextBlockFormat bfmt = block.blockFormat();
      bfmt.setIndent(0);
      bfmt.setMarker(QTextBlockFormat::MarkerType::NoMarker);
      bc.setBlockFormat(bfmt);
    }
  } else {
    if (!allSameStyle) {
      QTextListFormat listFmt;
      if (QTextList *currentList = cursor.currentList()) {
        listFmt = currentList->format();
      } else {
        listFmt.setIndent(1);
      }
      listFmt.setStyle(p_style);
      if (isComplexSelection) {
        cursor.createList(listFmt);
      } else {
        QTextCursor listCur(doc);
        listCur.setPosition(affectedBlocks.first().position());
        listCur.setPosition(affectedBlocks.last().position(), QTextCursor::KeepAnchor);
        listCur.createList(listFmt);
      }
    }
    for (const QTextBlock &block : affectedBlocks) {
      QTextCursor bc(block);
      QTextBlockFormat bfmt = block.blockFormat();
      bfmt.setMarker(p_targetMarker);
      bc.setBlockFormat(bfmt);
    }
  }
  cursor.endEditBlock();
}
} // namespace

void RichTextFormatOps::toggleList(VTextEdit *p_textEdit, QTextListFormat::Style p_style) {
  toggleListWithMarker(p_textEdit, p_style, QTextBlockFormat::MarkerType::NoMarker);
}

void RichTextFormatOps::toggleTaskList(VTextEdit *p_textEdit, bool p_checked) {
  toggleListWithMarker(p_textEdit, QTextListFormat::ListDisc,
                       p_checked ? QTextBlockFormat::MarkerType::Checked
                                 : QTextBlockFormat::MarkerType::Unchecked);
}

void RichTextFormatOps::indentBlock(VTextEdit *p_textEdit) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  QTextCursor cursor = p_textEdit->textCursor();
  cursor.beginEditBlock();
  if (QTextList *list = cursor.currentList()) {
    QTextListFormat fmt = list->format();
    fmt.setIndent(fmt.indent() + 1);
    cursor.createList(fmt);
  } else {
    auto [first, last] = touchedBlocks(cursor);
    QTextCursor edit(p_textEdit->document());
    for (QTextBlock b = first; b.isValid(); b = b.next()) {
      QTextBlockFormat bfmt = b.blockFormat();
      bfmt.setIndent(bfmt.indent() + 1);
      edit.setPosition(b.position());
      edit.setBlockFormat(bfmt);
      if (b == last) {
        break;
      }
    }
  }
  cursor.endEditBlock();
}

void RichTextFormatOps::outdentBlock(VTextEdit *p_textEdit) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  QTextCursor cursor = p_textEdit->textCursor();
  cursor.beginEditBlock();
  if (QTextList *list = cursor.currentList()) {
    QTextListFormat fmt = list->format();
    if (fmt.indent() > 1) {
      fmt.setIndent(fmt.indent() - 1);
      cursor.createList(fmt);
    } else {
      auto [first, last] = touchedBlocks(cursor);
      for (QTextBlock b = first; b.isValid(); b = b.next()) {
        if (auto *lst = b.textList()) {
          lst->remove(b);
        }
        if (b == last) {
          break;
        }
      }
    }
  } else {
    auto [first, last] = touchedBlocks(cursor);
    QTextCursor edit(p_textEdit->document());
    for (QTextBlock b = first; b.isValid(); b = b.next()) {
      QTextBlockFormat bfmt = b.blockFormat();
      if (bfmt.indent() > 0) {
        bfmt.setIndent(bfmt.indent() - 1);
        edit.setPosition(b.position());
        edit.setBlockFormat(bfmt);
      }
      if (b == last) {
        break;
      }
    }
  }
  cursor.endEditBlock();
}

void RichTextFormatOps::toggleBlockquote(VTextEdit *p_textEdit, const Theme *p_theme) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  const QTextCursor cursor = p_textEdit->textCursor();
  auto [first, last] = touchedBlocks(cursor);
  const bool turnOff = first.blockFormat().boolProperty(c_richTextBlockquoteProperty);
  const BlockMargins bm = themedBlockquoteMargins(p_theme);
  const QColor bqBg =
      p_theme ? p_theme->richTextStyle(Theme::Blockquote).backgroundColor() : QColor();
  QTextCharFormat bqCharFmt = themedCharProperties(p_theme, Theme::Blockquote, false);
  if (bqCharFmt.hasProperty(QTextFormat::ForegroundBrush)) {
    bqCharFmt.setProperty(c_richTextThemeOwnedFgProperty, true);
  }

  QTextCursor edit(p_textEdit->document());
  edit.setPosition(cursor.position());
  edit.beginEditBlock();
  for (QTextBlock b = first; b.isValid(); b = b.next()) {
    QTextBlockFormat bfmt = b.blockFormat();
    const bool isCode = bfmt.boolProperty(c_richTextCodeBlockProperty);
    if (turnOff) {
      bfmt.clearProperty(c_richTextBlockquoteProperty);
      if (!isCode) {
        bfmt.setLeftMargin(0);
        bfmt.setRightMargin(0);
        if (p_theme && p_theme->richTextStyle(Theme::Blockquote).m_hasMarginTop) {
          bfmt.clearProperty(QTextFormat::BlockTopMargin);
        }
        if (p_theme && p_theme->richTextStyle(Theme::Blockquote).m_hasMarginBottom) {
          bfmt.clearProperty(QTextFormat::BlockBottomMargin);
        }
        if (bqBg.isValid() && bfmt.boolProperty(c_richTextThemeOwnedBgProperty)) {
          bfmt.clearProperty(QTextFormat::BackgroundBrush);
          bfmt.clearProperty(c_richTextThemeOwnedBgProperty);
        }
      }
    } else {
      bfmt.setProperty(c_richTextBlockquoteProperty, true);
      if (!isCode) {
        bfmt.setLeftMargin(bm.m_left);
        bfmt.setRightMargin(bm.m_right);
        if (p_theme && p_theme->richTextStyle(Theme::Blockquote).m_hasMarginTop) {
          bfmt.setTopMargin(bm.m_top);
        }
        if (p_theme && p_theme->richTextStyle(Theme::Blockquote).m_hasMarginBottom) {
          bfmt.setBottomMargin(bm.m_bottom);
        }
        if (bqBg.isValid()) {
          bfmt.setBackground(bqBg);
          bfmt.setProperty(c_richTextThemeOwnedBgProperty, true);
        }
      }
    }
    edit.setPosition(b.position());
    edit.setBlockFormat(bfmt);

    if (!isCode && !bqCharFmt.isEmpty()) {
      if (turnOff) {
        QTextCharFormat bcf = b.charFormat();
        clearThemedCharProperties(bcf, p_theme, Theme::Blockquote, false);
        edit.setBlockCharFormat(bcf);
        struct Patch {
          int s;
          int e;
          QTextCharFormat fmt;
        };
        QVector<Patch> patches;
        for (auto it = b.begin(); !it.atEnd(); ++it) {
          const QTextFragment frag = it.fragment();
          if (!frag.isValid()) {
            continue;
          }
          QTextCharFormat f = frag.charFormat();
          clearThemedCharProperties(f, p_theme, Theme::Blockquote, false);
          patches.append({frag.position(), frag.position() + frag.length(), f});
        }
        for (const auto &p : patches) {
          edit.setPosition(p.s);
          edit.setPosition(p.e, QTextCursor::KeepAnchor);
          edit.setCharFormat(p.fmt);
        }
      } else {
        edit.mergeBlockCharFormat(bqCharFmt);
        const int textLen = b.length() - 1;
        if (textLen > 0) {
          edit.setPosition(b.position());
          edit.setPosition(b.position() + textLen, QTextCursor::KeepAnchor);
          edit.mergeCharFormat(bqCharFmt);
        }
      }
    }

    if (b == last) {
      break;
    }
  }
  edit.endEditBlock();
}

void RichTextFormatOps::insertHorizontalRule(VTextEdit *p_textEdit) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  QTextCursor cursor = p_textEdit->textCursor();
  cursor.beginEditBlock();
  cursor.insertHtml(QStringLiteral("<hr />"));
  // Qt stores the rule on the block; don't repeat it in the typing paragraph.
  auto nextFormat = cursor.blockFormat();
  nextFormat.clearProperty(QTextFormat::BlockTrailingHorizontalRulerWidth);
  cursor.insertBlock(nextFormat);
  cursor.endEditBlock();
  p_textEdit->setTextCursor(cursor);
}

void RichTextFormatOps::toggleCodeBlock(VTextEdit *p_textEdit, const QString &p_language,
                                        const Theme *p_theme, bool p_lineWrap) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  const QTextCursor origCursor = p_textEdit->textCursor();
  bool complex = false;
  const auto affected = collectAffectedBlocks(p_textEdit->document(), origCursor, complex);
  if (affected.isEmpty()) {
    return;
  }
  const bool turnOff = isCodeBlock(affected.first());
  int firstNum = affected.first().blockNumber();
  int lastNum = firstNum;
  for (const QTextBlock &b : affected) {
    firstNum = qMin(firstNum, b.blockNumber());
    lastNum = qMax(lastNum, b.blockNumber());
  }
  const BlockMargins cm = themedCodeBlockMargins(p_theme);
  const QString codeFont = themedCodeFontFamily(p_theme, Theme::CodeBlock);
  const QColor codeBg = themedCodeBackground(p_textEdit, p_theme, Theme::CodeBlock);

  QTextCursor edit(p_textEdit->document());
  edit.setPosition(origCursor.position());
  edit.beginEditBlock();
  QTextCharFormat lastAppliedCodeCharFmt;
  for (const QTextBlock &b : affected) {
    QTextBlockFormat bfmt = b.blockFormat();
    QTextCharFormat cfmt;
    if (turnOff) {
      bfmt.clearProperty(c_richTextCodeBlockProperty);
      bfmt.clearProperty(c_richTextCodeBlockLanguageProperty);
      bfmt.setNonBreakableLines(false);
      bfmt.setLeftMargin(0);
      bfmt.setRightMargin(0);
      bfmt.clearProperty(QTextFormat::BlockTopMargin);
      bfmt.clearProperty(QTextFormat::BlockBottomMargin);
      if (bfmt.boolProperty(c_richTextThemeOwnedBgProperty)) {
        bfmt.clearProperty(QTextFormat::BackgroundBrush);
        bfmt.clearProperty(c_richTextThemeOwnedBgProperty);
      }
      cfmt.clearProperty(QTextFormat::FontFamilies);
      cfmt.clearProperty(QTextFormat::FontFixedPitch);
    } else {
      // If the block is inside a list, detach it from the QTextList so it does
      // not draw a stray bullet/number, and keep the list's indent level so it
      // aligns cleanly as a continuation block under the list item. Preceding
      // and following list items stay in the same QTextList (preserving numbering).
      if (QTextList *list = b.textList()) {
        const int listIndent = list->format().indent();
        list->remove(b);
        bfmt = b.blockFormat();
        bfmt.setIndent(qMax(bfmt.indent(), listIndent));
      }
      bfmt.setHeadingLevel(0);
      bfmt.setProperty(c_richTextCodeBlockProperty, true);
      if (!p_language.isEmpty()) {
        bfmt.setProperty(c_richTextCodeBlockLanguageProperty, p_language);
      } else {
        bfmt.clearProperty(c_richTextCodeBlockLanguageProperty);
      }
      bfmt.setNonBreakableLines(!p_lineWrap);
      bfmt.setLeftMargin(cm.m_left);
      bfmt.setRightMargin(cm.m_right);
      bfmt.setTopMargin(0);
      bfmt.setBottomMargin(0);
      bfmt.setBackground(codeBg);
      bfmt.setProperty(c_richTextThemeOwnedBgProperty, true);
      cfmt = themedCharProperties(p_theme, Theme::CodeBlock, false);
      if (cfmt.hasProperty(QTextFormat::ForegroundBrush)) {
        cfmt.setProperty(c_richTextThemeOwnedFgProperty, true);
      }
      if (!cfmt.hasProperty(QTextFormat::FontFamilies)) {
        cfmt.setFontFamilies(QStringList{codeFont});
      }
      cfmt.setFontFixedPitch(true);
    }
    edit.setPosition(b.position());
    edit.setBlockFormat(bfmt);
    if (turnOff) {
      QTextCharFormat blockCf = b.charFormat();
      blockCf.clearProperty(QTextFormat::FontFamilies);
      blockCf.clearProperty(QTextFormat::FontFixedPitch);
      clearThemedCharProperties(blockCf, p_theme, Theme::CodeBlock, false);
      edit.setBlockCharFormat(blockCf);
      // Clear only code-block-owned properties per fragment, preserving unrelated formatting.
      struct FragPatch {
        int s;
        int e;
        QTextCharFormat fmt;
      };
      QVector<FragPatch> patches;
      for (auto it = b.begin(); !it.atEnd(); ++it) {
        const QTextFragment frag = it.fragment();
        if (!frag.isValid()) {
          continue;
        }
        QTextCharFormat f = frag.charFormat();
        f.clearProperty(QTextFormat::FontFamilies);
        f.clearProperty(QTextFormat::FontFixedPitch);
        clearThemedCharProperties(f, p_theme, Theme::CodeBlock, false);
        patches.append({frag.position(), frag.position() + frag.length(), f});
      }
      for (const auto &p : patches) {
        edit.setPosition(p.s);
        edit.setPosition(p.e, QTextCursor::KeepAnchor);
        edit.setCharFormat(p.fmt);
      }
    } else {
      // Strip any existing custom inline styling (underline, bold, colors, fonts, etc.)
      // so code blocks contain clean code-block formatting only, while preserving objects.
      // When @b is the first block of a QTextTableCell, b.charFormat() is the cell's
      // QTextTableCellFormat (holding row/col spans, borders, padding, background);
      // preserve cell structural properties when updating block char format.
      QTextCharFormat blockCf = cfmt;
      if (QTextTable *table = edit.currentTable()) {
        const QTextTableCell cell = table->cellAt(edit);
        if (cell.isValid() && cell.firstPosition() == b.position()) {
          QTextCharFormat cellFmt = cell.format();
          // Strip inline text-styling properties from the cell format while keeping
          // table-cell structural & visual properties (spans, borders, padding, bg).
          cellFmt.clearProperty(QTextFormat::FontWeight);
          cellFmt.clearProperty(QTextFormat::FontItalic);
          cellFmt.clearProperty(QTextFormat::FontUnderline);
          cellFmt.clearProperty(QTextFormat::TextUnderlineStyle);
          cellFmt.clearProperty(QTextFormat::FontStrikeOut);
          cellFmt.clearProperty(QTextFormat::FontPointSize);
          cellFmt.clearProperty(QTextFormat::FontSizeAdjustment);
          cellFmt.clearProperty(QTextFormat::ForegroundBrush);
          cellFmt.clearProperty(QTextFormat::IsAnchor);
          cellFmt.clearProperty(QTextFormat::AnchorHref);
          cellFmt.clearProperty(c_richTextInlineCodeProperty);
          cellFmt.clearProperty(c_richTextExplicitFontSizeProperty);
          cellFmt.clearProperty(c_richTextThemeOwnedFgProperty);
          cellFmt.merge(cfmt);
          blockCf = cellFmt;
        }
      }
      edit.setBlockCharFormat(blockCf);
      const int textLen = b.length() - 1;
      if (textLen > 0) {
        replaceTextFormats(b, b.position(), b.position() + textLen, cfmt);
      }
      lastAppliedCodeCharFmt = cfmt;
    }
  }
  normalizeCodeBlockMarginsInEdit(edit, p_textEdit->document(), firstNum, lastNum, p_theme);
  edit.endEditBlock();

  if (complex) {
    p_textEdit->setTextCursor(origCursor);
  } else {
    // Reconstruct a fresh cursor from anchor/position so any cached insertion format
    // (e.g. from turning code block ON immediately before turning it OFF) is cleared.
    QTextCursor restored(p_textEdit->document());
    restored.setPosition(origCursor.anchor());
    restored.setPosition(origCursor.position(), QTextCursor::KeepAnchor);
    p_textEdit->setTextCursor(restored);
    if (!turnOff && !restored.hasSelection() && isCodeBlock(restored.block())) {
      p_textEdit->setCurrentCharFormat(lastAppliedCodeCharFmt);
    }
  }
}

void RichTextFormatOps::setCodeBlockLanguage(VTextEdit *p_textEdit, const QString &p_language,
                                             const Theme *p_theme) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  const QTextCursor cursor = p_textEdit->textCursor();
  auto [selFirst, selLast] = touchedBlocks(cursor);

  // Expand selection boundaries only across contiguous code blocks sharing the
  // exact same language as the boundary code block (matching RichTextHighlighter
  // group boundaries) and never stamp non-code paragraphs inside a mixed selection.
  QTextBlock first = selFirst;
  if (first.blockFormat().boolProperty(c_richTextCodeBlockProperty)) {
    while (isSameCodeGroup(first.previous(), first)) {
      first = first.previous();
    }
  }

  QTextBlock last = selLast;
  if (last.blockFormat().boolProperty(c_richTextCodeBlockProperty)) {
    while (isSameCodeGroup(last, last.next())) {
      last = last.next();
    }
  }
  bool anyCodeBlock = false;
  for (QTextBlock b = first; b.isValid(); b = b.next()) {
    if (b.blockFormat().boolProperty(c_richTextCodeBlockProperty)) {
      anyCodeBlock = true;
      break;
    }
    if (b == last) {
      break;
    }
  }
  if (!anyCodeBlock) {
    return;
  }

  const int firstNum = first.blockNumber();
  const int lastNum = last.blockNumber();
  QTextCursor edit(p_textEdit->document());
  edit.setPosition(cursor.position());
  edit.beginEditBlock();
  for (QTextBlock b = first; b.isValid(); b = b.next()) {
    QTextBlockFormat bfmt = b.blockFormat();
    if (bfmt.boolProperty(c_richTextCodeBlockProperty)) {
      if (!p_language.isEmpty()) {
        bfmt.setProperty(c_richTextCodeBlockLanguageProperty, p_language);
      } else {
        bfmt.clearProperty(c_richTextCodeBlockLanguageProperty);
      }
      edit.setPosition(b.position());
      edit.setBlockFormat(bfmt);
    }
    if (b == last) {
      break;
    }
  }
  normalizeCodeBlockMarginsInEdit(edit, p_textEdit->document(), firstNum, lastNum, p_theme);
  edit.endEditBlock();
}

bool RichTextFormatOps::setCodeBlockLanguageAtBlock(VTextEdit *p_textEdit,
                                                    const QTextBlock &p_block,
                                                    const QString &p_language,
                                                    const Theme *p_theme) {
  if (!p_textEdit || p_textEdit->isReadOnly() || !p_block.isValid() ||
      p_block.document() != p_textEdit->document() ||
      !p_block.blockFormat().boolProperty(c_richTextCodeBlockProperty)) {
    return false;
  }

  const QString currentLang =
      p_block.blockFormat().stringProperty(c_richTextCodeBlockLanguageProperty);
  if (currentLang == p_language) {
    return false;
  }

  QTextBlock first = p_block;
  while (isSameCodeGroup(first.previous(), first)) {
    first = first.previous();
  }
  QTextBlock last = p_block;
  while (isSameCodeGroup(last, last.next())) {
    last = last.next();
  }

  const int firstNum = first.blockNumber();
  const int lastNum = last.blockNumber();
  QTextCursor edit(p_textEdit->document());
  edit.setPosition(p_block.position());
  edit.beginEditBlock();
  for (QTextBlock b = first; b.isValid(); b = b.next()) {
    QTextBlockFormat bfmt = b.blockFormat();
    if (!p_language.isEmpty()) {
      bfmt.setProperty(c_richTextCodeBlockLanguageProperty, p_language);
    } else {
      bfmt.clearProperty(c_richTextCodeBlockLanguageProperty);
    }
    edit.setPosition(b.position());
    edit.setBlockFormat(bfmt);
    if (b == last) {
      break;
    }
  }
  normalizeCodeBlockMarginsInEdit(edit, p_textEdit->document(), firstNum, lastNum, p_theme);
  edit.endEditBlock();
  return true;
}

void RichTextFormatOps::normalizeCodeBlockMargins(QTextDocument *p_doc, int p_firstBlock,
                                                  int p_lastBlock, const Theme *p_theme,
                                                  bool p_joinPreviousEditBlock) {
  if (!p_doc || p_doc->blockCount() <= 0) {
    return;
  }
  QTextCursor edit(p_doc);
  bool openedEditBlock = false;
  normalizeCodeBlockMarginsInEdit(edit, p_doc, p_firstBlock, p_lastBlock, p_theme, &openedEditBlock,
                                  p_joinPreviousEditBlock);
  if (openedEditBlock) {
    edit.endEditBlock();
  }
}

void RichTextFormatOps::insertOrUpdateLink(VTextEdit *p_textEdit, const QString &p_url,
                                           const QString &p_text, const Theme *p_theme) {
  if (!p_textEdit || p_textEdit->isReadOnly() || p_url.isEmpty()) {
    return;
  }
  QTextCursor cursor = p_textEdit->textCursor();
  // Merge ONLY link-owned properties so mixed bold/italic/etc. inside the selection survives.
  QTextCharFormat linkDelta = themedCharProperties(p_theme, Theme::Link, true);
  linkDelta.setAnchor(true);
  linkDelta.setAnchorHref(p_url);
  if (!linkDelta.hasProperty(QTextFormat::ForegroundBrush)) {
    linkDelta.setForeground(themedLinkColor(p_textEdit, p_theme));
  }
  linkDelta.setProperty(c_richTextThemeOwnedFgProperty, true);
  if (linkDelta.hasProperty(QTextFormat::BackgroundBrush)) {
    linkDelta.setProperty(c_richTextThemeOwnedBgProperty, true);
  }
  if (!linkDelta.hasProperty(QTextFormat::FontUnderline)) {
    linkDelta.setFontUnderline(themedLinkUnderline(p_theme));
  }
  QTextCharFormat insertFmt = cursor.charFormat();
  insertFmt.merge(linkDelta);

  cursor.beginEditBlock();
  if (cursor.hasSelection()) {
    if (!p_text.isEmpty()) {
      cursor.insertText(p_text, insertFmt);
    } else {
      cursor.mergeCharFormat(linkDelta);
    }
  } else {
    int lStart = 0;
    int lEnd = 0;
    QString existingHref;
    if (findLinkRange(cursor, lStart, lEnd, existingHref)) {
      cursor.setPosition(lStart);
      cursor.setPosition(lEnd, QTextCursor::KeepAnchor);
      if (!p_text.isEmpty()) {
        cursor.insertText(p_text, insertFmt);
      } else {
        cursor.mergeCharFormat(linkDelta);
      }
    } else {
      const QString display = p_text.isEmpty() ? p_url : p_text;
      cursor.insertText(display, insertFmt);
    }
  }
  cursor.endEditBlock();
  p_textEdit->setTextCursor(cursor);
}

void RichTextFormatOps::stripLinkFormatting(QTextCharFormat &p_format, const Theme *p_theme) {
  p_format.setAnchor(false);
  p_format.clearProperty(QTextFormat::AnchorHref);
  p_format.clearProperty(QTextFormat::AnchorName);
  p_format.clearProperty(QTextFormat::FontUnderline);
  p_format.clearProperty(QTextFormat::TextUnderlineStyle);
  if (p_format.boolProperty(c_richTextThemeOwnedFgProperty)) {
    p_format.clearProperty(QTextFormat::ForegroundBrush);
    p_format.clearProperty(c_richTextThemeOwnedFgProperty);
  }
  clearThemedCharProperties(p_format, p_theme, Theme::Link, true);
}

void RichTextFormatOps::removeLink(VTextEdit *p_textEdit, const Theme *p_theme) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  QTextCursor cursor = p_textEdit->textCursor();
  const bool hadSelection = cursor.hasSelection();
  if (!hadSelection) {
    int lStart = 0;
    int lEnd = 0;
    QString existingHref;
    if (!findLinkRange(cursor, lStart, lEnd, existingHref)) {
      return;
    }
    cursor.setPosition(lStart);
    cursor.setPosition(lEnd, QTextCursor::KeepAnchor);
  }

  const int start = cursor.selectionStart();
  const int end = cursor.selectionEnd();
  QTextCursor walk(p_textEdit->document());
  walk.setPosition(end);
  walk.beginEditBlock();
  QTextBlock block = p_textEdit->document()->findBlock(start);
  while (block.isValid() && block.position() < end) {
    struct Patch {
      int s;
      int e;
      QTextCharFormat fmt;
    };
    QVector<Patch> patches;
    for (auto it = block.begin(); !it.atEnd(); ++it) {
      const QTextFragment frag = it.fragment();
      const int fs = qMax(frag.position(), start);
      const int fe = qMin(frag.position() + frag.length(), end);
      if (fs >= fe) {
        continue;
      }
      QTextCharFormat f = frag.charFormat();
      // Skip non-link fragments so surrounding formatting in a mixed selection survives.
      if (!f.isAnchor() || f.anchorHref().isEmpty()) {
        continue;
      }
      stripLinkFormatting(f, p_theme);
      patches.append({fs, fe, f});
    }
    for (const auto &p : patches) {
      walk.setPosition(p.s);
      walk.setPosition(p.e, QTextCursor::KeepAnchor);
      walk.setCharFormat(p.fmt);
    }
    block = block.next();
  }
  walk.endEditBlock();

  if (!hadSelection) {
    QTextCharFormat cur = p_textEdit->currentCharFormat();
    stripLinkFormatting(cur, p_theme);
    p_textEdit->setCurrentCharFormat(cur);
  }
}

QString RichTextFormatOps::linkAtCursor(const VTextEdit *p_textEdit) {
  if (!p_textEdit) {
    return QString();
  }
  const QTextCursor cursor = p_textEdit->textCursor();
  if (cursor.charFormat().isAnchor() && !cursor.charFormat().anchorHref().isEmpty()) {
    return cursor.charFormat().anchorHref();
  }
  int lStart = 0;
  int lEnd = 0;
  QString href;
  if (findLinkRange(cursor, lStart, lEnd, href)) {
    return href;
  }
  return QString();
}

void RichTextFormatOps::insertImage(VTextEdit *p_textEdit, const QString &p_src,
                                    const QString &p_alt, int p_width, int p_height) {
  if (!p_textEdit || p_textEdit->isReadOnly() || p_src.isEmpty()) {
    return;
  }
  QTextImageFormat imgFmt;
  imgFmt.setName(p_src);
  if (!p_alt.isEmpty()) {
    imgFmt.setProperty(QTextFormat::ImageAltText, p_alt);
  }
  if (p_width > 0) {
    imgFmt.setWidth(p_width);
  }
  if (p_height > 0) {
    imgFmt.setHeight(p_height);
  }

  QTextCursor cursor = p_textEdit->textCursor();
  cursor.beginEditBlock();
  cursor.insertImage(imgFmt);
  cursor.endEditBlock();
  p_textEdit->setTextCursor(cursor);
}

bool RichTextFormatOps::resizeImageAtCursor(VTextEdit *p_textEdit, int p_width, int p_height) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return false;
  }
  QTextCursor imgCursor = findImageCursor(p_textEdit);
  if (imgCursor.isNull()) {
    return false;
  }
  QTextImageFormat imgFmt = imgCursor.charFormat().toImageFormat();
  if (p_width > 0) {
    imgFmt.setWidth(p_width);
  } else {
    imgFmt.clearProperty(QTextFormat::ImageWidth);
  }
  if (p_height > 0) {
    imgFmt.setHeight(p_height);
  } else {
    imgFmt.clearProperty(QTextFormat::ImageHeight);
  }
  imgCursor.beginEditBlock();
  imgCursor.setCharFormat(imgFmt);
  imgCursor.endEditBlock();
  return true;
}

RichTextImageInfo RichTextFormatOps::imageAtCursor(const VTextEdit *p_textEdit) {
  RichTextImageInfo info;
  if (!p_textEdit) {
    return info;
  }
  const QTextCursor imgCursor = findImageCursor(p_textEdit);
  if (imgCursor.isNull()) {
    return info;
  }
  const QTextImageFormat imgFmt = imgCursor.charFormat().toImageFormat();
  info.m_src = imgFmt.name();
  info.m_width = qRound(imgFmt.width());
  info.m_height = qRound(imgFmt.height());
  return info;
}

void RichTextFormatOps::insertTable(VTextEdit *p_textEdit, int p_rows, int p_cols) {
  if (!p_textEdit || p_textEdit->isReadOnly() || p_rows < 1 || p_cols < 1) {
    return;
  }
  QTextTableFormat fmt;
  fmt.setBorder(1);
  fmt.setBorderCollapse(true);
  fmt.setCellPadding(4);
  fmt.setCellSpacing(0);

  QTextCursor cursor = p_textEdit->textCursor();
  cursor.beginEditBlock();
  if (QTextTable *table = cursor.insertTable(p_rows, p_cols, fmt)) {
    // Fixed column widths wrap phrases prematurely. Horizontal padding gives empty
    // cells a usable width while leaving the columns sized by their contents.
    constexpr qreal horizontalPadding = 12.0;
    QTextTableCellFormat cellFormat;
    cellFormat.setLeftPadding(horizontalPadding);
    cellFormat.setRightPadding(horizontalPadding);

    // The new table contains only cell markers. Include the end marker so Qt
    // inherits the same padding when appending rows or columns.
    QTextCursor cells(cursor);
    cells.setPosition(table->firstPosition() - 1);
    cells.setPosition(table->lastPosition() + 1, QTextCursor::KeepAnchor);
    cells.mergeCharFormat(cellFormat);
  }
  cursor.endEditBlock();
  p_textEdit->setTextCursor(cursor);
}

void RichTextFormatOps::insertTableRow(VTextEdit *p_textEdit, bool p_after) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  QTextCursor cursor = p_textEdit->textCursor();
  QTextTable *table = cursor.currentTable();
  if (!table) {
    return;
  }
  const QTextTableCell cell = table->cellAt(cursor);
  if (!cell.isValid()) {
    return;
  }
  cursor.beginEditBlock();
  table->insertRows(p_after ? (cell.row() + cell.rowSpan()) : cell.row(), 1);
  cursor.endEditBlock();
}

void RichTextFormatOps::removeTableRow(VTextEdit *p_textEdit) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  QTextCursor cursor = p_textEdit->textCursor();
  QPointer<QTextTable> table(cursor.currentTable());
  if (!table) {
    return;
  }
  const QTextTableCell cell = table->cellAt(cursor);
  if (!cell.isValid()) {
    return;
  }
  const int targetRow = cell.row();
  const int targetCol = cell.column();
  cursor.beginEditBlock();
  table->removeRows(targetRow, 1);
  cursor.endEditBlock();
  if (table && table->rows() > 0 && table->columns() > 0) {
    const int r = qMin(targetRow, table->rows() - 1);
    const int c = qMin(targetCol, table->columns() - 1);
    p_textEdit->setTextCursor(table->cellAt(r, c).firstCursorPosition());
  }
}

void RichTextFormatOps::insertTableColumn(VTextEdit *p_textEdit, bool p_after) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  QTextCursor cursor = p_textEdit->textCursor();
  QTextTable *table = cursor.currentTable();
  if (!table) {
    return;
  }
  const QTextTableCell cell = table->cellAt(cursor);
  if (!cell.isValid()) {
    return;
  }
  cursor.beginEditBlock();
  table->insertColumns(p_after ? (cell.column() + cell.columnSpan()) : cell.column(), 1);
  cursor.endEditBlock();
}

void RichTextFormatOps::removeTableColumn(VTextEdit *p_textEdit) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  QTextCursor cursor = p_textEdit->textCursor();
  QTextTable *table = cursor.currentTable();
  if (!table) {
    return;
  }
  const QTextTableCell cell = table->cellAt(cursor);
  if (!cell.isValid()) {
    return;
  }
  cursor.beginEditBlock();
  table->removeColumns(cell.column(), 1);
  cursor.endEditBlock();
}

namespace {
struct BlockListInfo {
  QTextList *m_rawList = nullptr;
  QPointer<QTextList> m_liveList;
  QTextListFormat m_format;
};

struct TableCellSnapshot {
  int m_row = 0;
  int m_col = 0;
  int m_rowSpan = 1;
  int m_colSpan = 1;
  int m_blockCount = 1;
  QTextTableCellFormat m_cellFormat;
  QTextBlockFormat m_firstBlockFormat;
  QTextCharFormat m_firstBlockCharFormat;
  bool m_firstBlockHasList = false;
  QTextListFormat m_firstBlockListFormat;
  QVector<BlockListInfo> m_directBlockLists;
  QTextDocumentFragment m_fragment;
};

int countCellBlocks(const QTextTableCell &p_cell) {
  int count = 0;
  const QTextBlock lastBlk = p_cell.lastCursorPosition().block();
  for (QTextBlock b = p_cell.firstCursorPosition().block(); b.isValid(); b = b.next()) {
    ++count;
    if (b == lastBlk) {
      break;
    }
  }
  return count;
}

TableCellSnapshot snapshotTableCell(const QTextTable *p_table, const QTextTableCell &p_cell) {
  TableCellSnapshot snap;
  snap.m_row = p_cell.row();
  snap.m_col = p_cell.column();
  snap.m_rowSpan = p_cell.rowSpan();
  snap.m_colSpan = p_cell.columnSpan();
  snap.m_blockCount = countCellBlocks(p_cell);
  snap.m_cellFormat = p_cell.format().toTableCellFormat();

  const QTextBlock firstBlk = p_cell.firstCursorPosition().block();
  const QTextBlock lastBlk = p_cell.lastCursorPosition().block();
  snap.m_firstBlockFormat = firstBlk.blockFormat();
  snap.m_firstBlockCharFormat = firstBlk.charFormat();
  if (QTextList *list = firstBlk.textList()) {
    snap.m_firstBlockHasList = true;
    snap.m_firstBlockListFormat = list->format();
  }
  for (QTextBlock b = firstBlk; b.isValid(); b = b.next()) {
    if (QTextCursor(b).currentTable() == p_table) {
      BlockListInfo info;
      if (QTextList *list = b.textList()) {
        info.m_rawList = list;
        info.m_liveList = list;
        info.m_format = list->format();
      }
      snap.m_directBlockLists.append(info);
    }
    if (b == lastBlk) {
      break;
    }
  }

  QTextCursor sel(p_cell.firstCursorPosition());
  sel.setPosition(p_cell.lastCursorPosition().position(), QTextCursor::KeepAnchor);
  snap.m_fragment = QTextDocumentFragment(sel);
  return snap;
}

void restoreTableCell(QTextTable *p_table, int p_row, int p_col, const TableCellSnapshot &p_snap,
                      QHash<QTextList *, QPointer<QTextList>> &p_listMap) {
  QTextTableCell dstCell = p_table->cellAt(p_row, p_col);
  if (!dstCell.isValid()) {
    return;
  }

  // Clear existing cell contents and detach any stale list membership on its first block.
  QTextCursor clearCur(dstCell.firstCursorPosition());
  clearCur.setPosition(dstCell.lastCursorPosition().position(), QTextCursor::KeepAnchor);
  clearCur.removeSelectedText();
  if (QTextList *oldList = dstCell.firstCursorPosition().block().textList()) {
    oldList->remove(dstCell.firstCursorPosition().block());
  }

  dstCell.setFormat(p_snap.m_cellFormat);

  QTextCursor dst(dstCell.firstCursorPosition());
  QTextBlockFormat initialFmt = p_snap.m_firstBlockFormat;
  initialFmt.clearProperty(QTextFormat::ObjectIndex);
  dst.setBlockFormat(initialFmt);
  dst.setBlockCharFormat(p_snap.m_firstBlockCharFormat);
  if (!p_snap.m_fragment.isEmpty()) {
    dst.insertFragment(p_snap.m_fragment);
  }

  // When a fragment starts with a QTextList, Qt's QTextCopyHelper / insertFragment can prepend a
  // spurious empty block before the list. Remove that exact extra block while keeping list
  // identity intact so numbering and markers are preserved.
  QTextBlock firstBlk = dstCell.firstCursorPosition().block();
  if (p_snap.m_firstBlockHasList) {
    while (countCellBlocks(dstCell) > p_snap.m_blockCount && firstBlk.length() == 1) {
      const QTextBlock nextBlk = firstBlk.next();
      if (!nextBlk.isValid() || nextBlk.position() > dstCell.lastPosition()) {
        break;
      }
      if (!firstBlk.textList() && nextBlk.textList()) {
        nextBlk.textList()->add(firstBlk);
      }
      QTextCursor del(firstBlk);
      del.movePosition(QTextCursor::NextCharacter, QTextCursor::KeepAnchor);
      del.removeSelectedText();
      firstBlk = dstCell.firstCursorPosition().block();
    }
  }

  // Reconcile QTextList identity across cells (including untouched cells sharing a multi-cell
  // numbered list) so fragment remapping never splits a cross-cell list.
  int directIdx = 0;
  const QTextBlock lastBlk = dstCell.lastCursorPosition().block();
  for (QTextBlock b = dstCell.firstCursorPosition().block();
       b.isValid() && directIdx < p_snap.m_directBlockLists.size(); b = b.next()) {
    if (QTextCursor(b).currentTable() == p_table) {
      const BlockListInfo &info = p_snap.m_directBlockLists[directIdx++];
      if (info.m_rawList != nullptr) {
        QTextList *targetList = info.m_liveList.data();
        if (targetList && targetList->document() != p_table->document()) {
          targetList = nullptr;
        }
        if (!targetList) {
          targetList = p_listMap.value(info.m_rawList).data();
        }
        if (targetList) {
          if (b.textList() != targetList) {
            targetList->add(b);
          }
        } else {
          QTextList *created = b.textList();
          if (!created) {
            created = QTextCursor(b).createList(info.m_format);
          }
          p_listMap.insert(info.m_rawList, created);
        }
      }
    }
    if (b == lastBlk) {
      break;
    }
  }

  firstBlk = dstCell.firstCursorPosition().block();
  if (p_snap.m_firstBlockHasList) {
    QTextBlockFormat restoredFmt = p_snap.m_firstBlockFormat;
    restoredFmt.setObjectIndex(firstBlk.blockFormat().objectIndex());
    QTextCursor fmtCur(firstBlk);
    fmtCur.setBlockFormat(restoredFmt);
  } else if (firstBlk.length() == 1) {
    QTextBlockFormat restoredFmt = p_snap.m_firstBlockFormat;
    restoredFmt.clearProperty(QTextFormat::ObjectIndex);
    QTextCursor fmtCur(firstBlk);
    fmtCur.setBlockFormat(restoredFmt);
    fmtCur.setBlockCharFormat(p_snap.m_firstBlockCharFormat);
  }
}

bool rowHasRowSpan(const QTextTable *p_table, int p_row) {
  for (int c = 0; c < p_table->columns(); ++c) {
    const QTextTableCell cell = p_table->cellAt(p_row, c);
    if (cell.isValid() && cell.rowSpan() > 1) {
      return true;
    }
  }
  return false;
}
} // namespace

bool RichTextFormatOps::canMoveTableRow(const QTextTable *p_table, int p_row, int p_delta) {
  if (!p_table || (p_delta != -1 && p_delta != 1)) {
    return false;
  }
  const int otherRow = p_row + p_delta;
  if (p_row < 0 || p_row >= p_table->rows() || otherRow < 0 || otherRow >= p_table->rows()) {
    return false;
  }
  return !rowHasRowSpan(p_table, p_row) && !rowHasRowSpan(p_table, otherRow);
}

void RichTextFormatOps::moveTableRow(VTextEdit *p_textEdit, int p_delta) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  QTextCursor cursor = p_textEdit->textCursor();
  QPointer<QTextTable> table(cursor.currentTable());
  if (!table) {
    return;
  }
  const QTextTableCell curCell = table->cellAt(cursor);
  if (!curCell.isValid()) {
    return;
  }
  const int row = curCell.row();
  const int col = curCell.column();
  if (!canMoveTableRow(table, row, p_delta)) {
    return;
  }
  const int otherRow = row + p_delta;
  const int cols = table->columns();

  QVector<TableCellSnapshot> rowSnaps;
  QVector<TableCellSnapshot> otherSnaps;
  for (int c = 0; c < cols;) {
    const QTextTableCell cell = table->cellAt(row, c);
    rowSnaps.append(snapshotTableCell(table, cell));
    c = qMax(c + 1, cell.column() + cell.columnSpan());
  }
  for (int c = 0; c < cols;) {
    const QTextTableCell cell = table->cellAt(otherRow, c);
    otherSnaps.append(snapshotTableCell(table, cell));
    c = qMax(c + 1, cell.column() + cell.columnSpan());
  }

  cursor.beginEditBlock();
  // Split any horizontal merges in both rows before re-applying swapped merges.
  for (const auto &snap : rowSnaps) {
    if (snap.m_colSpan > 1) {
      table->splitCell(row, snap.m_col, 1, 1);
    }
  }
  for (const auto &snap : otherSnaps) {
    if (snap.m_colSpan > 1) {
      table->splitCell(otherRow, snap.m_col, 1, 1);
    }
  }
  for (const auto &snap : otherSnaps) {
    if (snap.m_colSpan > 1) {
      table->mergeCells(row, snap.m_col, 1, snap.m_colSpan);
    }
  }
  for (const auto &snap : rowSnaps) {
    if (snap.m_colSpan > 1) {
      table->mergeCells(otherRow, snap.m_col, 1, snap.m_colSpan);
    }
  }
  QHash<QTextList *, QPointer<QTextList>> listMap;
  for (const auto &snap : otherSnaps) {
    restoreTableCell(table, row, snap.m_col, snap, listMap);
  }
  for (const auto &snap : rowSnaps) {
    restoreTableCell(table, otherRow, snap.m_col, snap, listMap);
  }
  cursor.endEditBlock();

  if (table && otherRow >= 0 && otherRow < table->rows() && col >= 0 && col < table->columns()) {
    p_textEdit->setTextCursor(table->cellAt(otherRow, col).firstCursorPosition());
  }
}

bool RichTextFormatOps::canMoveTableColumn(const QTextTable *p_table, int p_column, int p_delta) {
  if (!p_table || (p_delta != -1 && p_delta != 1)) {
    return false;
  }
  const int otherCol = p_column + p_delta;
  if (p_column < 0 || p_column >= p_table->columns() || otherCol < 0 ||
      otherCol >= p_table->columns()) {
    return false;
  }
  return !isTableColumnSpanned(p_table, p_column) && !isTableColumnSpanned(p_table, otherCol);
}

void RichTextFormatOps::moveTableColumn(VTextEdit *p_textEdit, int p_delta) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  QTextCursor cursor = p_textEdit->textCursor();
  QPointer<QTextTable> table(cursor.currentTable());
  if (!table) {
    return;
  }
  const QTextTableCell curCell = table->cellAt(cursor);
  if (!curCell.isValid()) {
    return;
  }
  const int row = curCell.row();
  const int col = curCell.column();
  if (!canMoveTableColumn(table, col, p_delta)) {
    return;
  }
  const int otherCol = col + p_delta;
  const int rows = table->rows();

  QVector<TableCellSnapshot> colSnaps;
  QVector<TableCellSnapshot> otherSnaps;
  for (int r = 0; r < rows;) {
    const QTextTableCell cell = table->cellAt(r, col);
    colSnaps.append(snapshotTableCell(table, cell));
    r = qMax(r + 1, cell.row() + cell.rowSpan());
  }
  for (int r = 0; r < rows;) {
    const QTextTableCell cell = table->cellAt(r, otherCol);
    otherSnaps.append(snapshotTableCell(table, cell));
    r = qMax(r + 1, cell.row() + cell.rowSpan());
  }

  cursor.beginEditBlock();
  for (const auto &snap : colSnaps) {
    if (snap.m_rowSpan > 1) {
      table->splitCell(snap.m_row, col, 1, 1);
    }
  }
  for (const auto &snap : otherSnaps) {
    if (snap.m_rowSpan > 1) {
      table->splitCell(snap.m_row, otherCol, 1, 1);
    }
  }
  for (const auto &snap : otherSnaps) {
    if (snap.m_rowSpan > 1) {
      table->mergeCells(snap.m_row, col, snap.m_rowSpan, 1);
    }
  }
  for (const auto &snap : colSnaps) {
    if (snap.m_rowSpan > 1) {
      table->mergeCells(snap.m_row, otherCol, snap.m_rowSpan, 1);
    }
  }
  QHash<QTextList *, QPointer<QTextList>> listMap;
  for (const auto &snap : otherSnaps) {
    restoreTableCell(table, snap.m_row, col, snap, listMap);
  }
  for (const auto &snap : colSnaps) {
    restoreTableCell(table, snap.m_row, otherCol, snap, listMap);
  }

  QTextTableFormat tf = table->format();
  QList<QTextLength> constraints = tf.columnWidthConstraints();
  if (constraints.size() == table->columns()) {
    constraints.swapItemsAt(col, otherCol);
    tf.setColumnWidthConstraints(constraints);
    table->setFormat(tf);
  }
  cursor.endEditBlock();

  if (table && row >= 0 && row < table->rows() && otherCol >= 0 && otherCol < table->columns()) {
    p_textEdit->setTextCursor(table->cellAt(row, otherCol).firstCursorPosition());
  }
}

namespace {
constexpr int c_tableClipboardVersion = 1;
constexpr int c_maxTableClipboardRows = 1000;
constexpr int c_maxTableClipboardCols = 200;
constexpr qint64 c_maxTableClipboardCells = 10000;
const char *c_tableRowsMimeType = "application/x-vtextedit-table-rows";
const char *c_tableColumnsMimeType = "application/x-vtextedit-table-columns";

bool withinTableLimits(qint64 p_rows, qint64 p_cols) {
  return p_rows >= 1 && p_cols >= 1 && p_rows <= c_maxTableClipboardRows &&
         p_cols <= c_maxTableClipboardCols && p_rows * p_cols <= c_maxTableClipboardCells;
}

struct TableSelectionBounds {
  int m_firstRow = -1;
  int m_rowCount = 0;
  int m_firstCol = -1;
  int m_colCount = 0;
  bool isValid() const {
    return m_firstRow >= 0 && m_rowCount > 0 && m_firstCol >= 0 && m_colCount > 0;
  }
};

TableSelectionBounds tableSelectionBounds(const QTextTable *p_table, const QTextCursor &p_cursor) {
  TableSelectionBounds bounds;
  if (!p_table || p_table->rows() <= 0 || p_table->columns() <= 0) {
    return bounds;
  }

  int firstRow = -1, numRows = -1, firstCol = -1, numCols = -1;
  p_cursor.selectedTableCells(&firstRow, &numRows, &firstCol, &numCols);
  if (firstRow >= 0 && numRows > 0 && firstCol >= 0 && numCols > 0) {
    bounds.m_firstRow = firstRow;
    bounds.m_rowCount = numRows;
    bounds.m_firstCol = firstCol;
    bounds.m_colCount = numCols;
    return bounds;
  }

  if (p_cursor.hasSelection()) {
    const int selStart = p_cursor.selectionStart();
    const int selEnd = p_cursor.selectionEnd();
    const int tableFirst = p_table->firstPosition();
    const int tableLast = p_table->lastPosition();
    if (selEnd > tableFirst && selStart <= tableLast) {
      const int lo = qMax(selStart, tableFirst);
      const int hi = qMin(selEnd, tableLast);
      const QTextTableCell c1 = p_table->cellAt(lo);
      const QTextTableCell c2 = p_table->cellAt(hi);
      if (c1.isValid() && c2.isValid()) {
        const int r0 = qMin(c1.row(), c2.row());
        const int r1 = qMax(c1.row() + c1.rowSpan() - 1, c2.row() + c2.rowSpan() - 1);
        const int col0 = qMin(c1.column(), c2.column());
        const int col1 = qMax(c1.column() + c1.columnSpan() - 1, c2.column() + c2.columnSpan() - 1);
        bounds.m_firstRow = r0;
        bounds.m_rowCount = r1 - r0 + 1;
        bounds.m_firstCol = col0;
        bounds.m_colCount = col1 - col0 + 1;
        return bounds;
      }
    }
  }

  const QTextTableCell cell = p_table->cellAt(p_cursor);
  if (cell.isValid()) {
    bounds.m_firstRow = cell.row();
    bounds.m_rowCount = cell.rowSpan();
    bounds.m_firstCol = cell.column();
    bounds.m_colCount = cell.columnSpan();
  }
  return bounds;
}

bool rowsHaveBoundaryCrossingSpan(const QTextTable *p_table, int p_startRow, int p_rowCount) {
  const int endRow = p_startRow + p_rowCount;
  const int cols = p_table->columns();
  for (int r = p_startRow; r < endRow; ++r) {
    for (int c = 0; c < cols; ++c) {
      const QTextTableCell cell = p_table->cellAt(r, c);
      if (cell.isValid() && (cell.row() < p_startRow || cell.row() + cell.rowSpan() > endRow)) {
        return true;
      }
    }
  }
  return false;
}

bool columnsHaveBoundaryCrossingSpan(const QTextTable *p_table, int p_startCol, int p_colCount) {
  const int endCol = p_startCol + p_colCount;
  const int rows = p_table->rows();
  for (int r = 0; r < rows; ++r) {
    for (int c = p_startCol; c < endCol; ++c) {
      const QTextTableCell cell = p_table->cellAt(r, c);
      if (cell.isValid() &&
          (cell.column() < p_startCol || cell.column() + cell.columnSpan() > endCol)) {
        return true;
      }
    }
  }
  return false;
}

bool seamHasCrossingRowSpan(const QTextTable *p_table, int p_insertRow) {
  if (p_insertRow <= 0 || p_insertRow >= p_table->rows()) {
    return false;
  }
  const int cols = p_table->columns();
  for (int c = 0; c < cols; ++c) {
    const QTextTableCell cell = p_table->cellAt(p_insertRow, c);
    if (cell.isValid() && cell.row() < p_insertRow) {
      return true;
    }
  }
  return false;
}

bool seamHasCrossingColSpan(const QTextTable *p_table, int p_insertCol) {
  if (p_insertCol <= 0 || p_insertCol >= p_table->columns()) {
    return false;
  }
  const int rows = p_table->rows();
  for (int r = 0; r < rows; ++r) {
    const QTextTableCell cell = p_table->cellAt(r, p_insertCol);
    if (cell.isValid() && cell.column() < p_insertCol) {
      return true;
    }
  }
  return false;
}

struct TableClipboardPayload {
  int m_rows = 0;
  int m_cols = 0;
  QString m_html;
  QList<QTextLength> m_columnWidths;
  bool isValid() const { return withinTableLimits(m_rows, m_cols) && !m_html.isEmpty(); }
};

constexpr int c_maxTableClipboardHtmlChars = 16 * 1024 * 1024;

int findTagEndQuoteAware(const QString &p_html, int p_from) {
  const int len = p_html.size();
  QChar quote;
  for (int i = p_from; i < len; ++i) {
    const QChar ch = p_html[i];
    if (!quote.isNull()) {
      if (ch == quote) {
        quote = QChar();
      }
    } else if (ch == QLatin1Char('"') || ch == QLatin1Char('\'')) {
      quote = ch;
    } else if (ch == QLatin1Char('>')) {
      return i;
    }
  }
  return -1;
}

qint64 parsePositiveSpanAttr(QStringView p_tag, QStringView p_attrName, qint64 p_limit) {
  const int tagLen = p_tag.size();
  const int nameLen = p_attrName.size();
  int i = 0;
  while (i < tagLen) {
    while (i < tagLen && p_tag[i].isSpace()) {
      ++i;
    }
    if (i >= tagLen || p_tag[i] == QLatin1Char('/')) {
      break;
    }
    const int nameStart = i;
    while (i < tagLen && !p_tag[i].isSpace() && p_tag[i] != QLatin1Char('=') &&
           p_tag[i] != QLatin1Char('/')) {
      ++i;
    }
    const int parsedNameLen = i - nameStart;
    bool match = (parsedNameLen == nameLen);
    for (int k = 0; match && k < nameLen; ++k) {
      if (p_tag[nameStart + k].toLower() != p_attrName[k]) {
        match = false;
      }
    }
    while (i < tagLen && p_tag[i].isSpace()) {
      ++i;
    }
    if (i >= tagLen || p_tag[i] != QLatin1Char('=')) {
      continue;
    }
    ++i;
    while (i < tagLen && p_tag[i].isSpace()) {
      ++i;
    }
    QChar quote;
    if (i < tagLen && (p_tag[i] == QLatin1Char('"') || p_tag[i] == QLatin1Char('\''))) {
      quote = p_tag[i++];
    }
    const int valStart = i;
    if (!quote.isNull()) {
      while (i < tagLen && p_tag[i] != quote) {
        ++i;
      }
    } else {
      while (i < tagLen && !p_tag[i].isSpace()) {
        ++i;
      }
    }
    const int valEnd = i;
    if (!quote.isNull() && i < tagLen) {
      ++i;
    }
    if (!match) {
      continue;
    }
    const QStringView trimmed = p_tag.mid(valStart, valEnd - valStart).trimmed();
    bool ok = false;
    const qint64 val = trimmed.toLongLong(&ok);
    if (ok && val > p_limit) {
      return p_limit + 1;
    }
    return (ok && val > 0) ? val : 1;
  }
  return 1;
}

bool htmlWithinClipboardCellBound(const QString &p_html) {
  if (p_html.isEmpty() || p_html.size() > c_maxTableClipboardHtmlChars) {
    return false;
  }
  struct TableGridBudget {
    qint64 m_rows = 0;
    qint64 m_maxRowEnd = 0;
    qint64 m_maxCols = 0;
    qint64 m_colCursor = 0;
    QVector<qint64> m_colBusyUntilRow;
  };
  QVector<TableGridBudget> tableStack;
  qint64 totalTrCount = 0;
  qint64 totalLogicalCells = 0;
  int pos = 0;
  const int len = p_html.size();
  while (pos < len) {
    const int lt = p_html.indexOf(QLatin1Char('<'), pos);
    if (lt < 0 || lt + 1 >= len) {
      break;
    }
    if (lt + 3 < len && p_html[lt + 1] == QLatin1Char('!') && p_html[lt + 2] == QLatin1Char('-') &&
        p_html[lt + 3] == QLatin1Char('-')) {
      const int commentEnd = p_html.indexOf(QLatin1String("-->"), lt + 4);
      if (commentEnd < 0) {
        break;
      }
      pos = commentEnd + 3;
      continue;
    }
    const int gt = findTagEndQuoteAware(p_html, lt + 1);
    if (gt < 0) {
      break;
    }
    int nameStart = lt + 1;
    bool isClosing = false;
    if (nameStart < gt && p_html[nameStart] == QLatin1Char('/')) {
      isClosing = true;
      ++nameStart;
    }
    int nameEnd = nameStart;
    while (nameEnd < gt && p_html[nameEnd].isLetter()) {
      ++nameEnd;
    }
    const int nameLen = nameEnd - nameStart;
    const bool validBoundary =
        (nameEnd == gt) || p_html[nameEnd] == QLatin1Char('/') || p_html[nameEnd].isSpace();
    if (nameLen >= 2 && nameLen <= 5 && validBoundary) {
      const QString tagName = p_html.mid(nameStart, nameLen).toLower();
      if (tagName == QLatin1String("table")) {
        if (isClosing) {
          if (!tableStack.isEmpty()) {
            tableStack.removeLast();
          }
        } else {
          tableStack.append(TableGridBudget{});
        }
      } else if (!isClosing && (tagName == QLatin1String("tr") || tagName == QLatin1String("td") ||
                                tagName == QLatin1String("th"))) {
        if (tableStack.isEmpty()) {
          tableStack.append(TableGridBudget{});
        }
        TableGridBudget &cur = tableStack.last();
        if (tagName == QLatin1String("tr")) {
          ++cur.m_rows;
          ++totalTrCount;
          cur.m_colCursor = 0;
          const qint64 effRows = qMax(cur.m_rows, cur.m_maxRowEnd);
          if (totalTrCount > c_maxTableClipboardRows || effRows > c_maxTableClipboardRows ||
              (cur.m_maxCols > 0 && effRows * cur.m_maxCols > c_maxTableClipboardCells)) {
            return false;
          }
        } else {
          if (cur.m_rows == 0) {
            cur.m_rows = 1;
            ++totalTrCount;
          }
          const QStringView attrs = QStringView(p_html).mid(nameEnd, gt - nameEnd);
          const qint64 rs = parsePositiveSpanAttr(attrs, u"rowspan", c_maxTableClipboardRows);
          const qint64 cs = parsePositiveSpanAttr(attrs, u"colspan", c_maxTableClipboardCols);
          if (rs > c_maxTableClipboardRows || cs > c_maxTableClipboardCols) {
            return false;
          }
          while (cur.m_colCursor < cur.m_colBusyUntilRow.size() &&
                 cur.m_colBusyUntilRow[cur.m_colCursor] >= cur.m_rows) {
            ++cur.m_colCursor;
          }
          const qint64 endCol = cur.m_colCursor + cs;
          if (endCol > c_maxTableClipboardCols) {
            return false;
          }
          if (endCol > cur.m_colBusyUntilRow.size()) {
            cur.m_colBusyUntilRow.resize(static_cast<int>(endCol), 0);
          }
          if (rs > 1) {
            const qint64 busyUntil = cur.m_rows + rs - 1;
            for (qint64 k = cur.m_colCursor; k < endCol; ++k) {
              cur.m_colBusyUntilRow[k] = qMax(cur.m_colBusyUntilRow[k], busyUntil);
            }
          }
          cur.m_colCursor = endCol;
          cur.m_maxCols = qMax(cur.m_maxCols, endCol);
          cur.m_maxRowEnd = qMax(cur.m_maxRowEnd, cur.m_rows + rs - 1);
          const qint64 effRows = qMax(cur.m_rows, cur.m_maxRowEnd);
          totalLogicalCells += rs * cs;
          if (effRows > c_maxTableClipboardRows ||
              effRows * cur.m_maxCols > c_maxTableClipboardCells ||
              totalLogicalCells > c_maxTableClipboardCells) {
            return false;
          }
        }
      }
    }
    pos = gt + 1;
  }
  return totalTrCount > 0 && totalLogicalCells > 0;
}

TableClipboardPayload parseTableClipboardPayload(bool p_isRows) {
  TableClipboardPayload payload;
  const QClipboard *cb = QApplication::clipboard();
  if (!cb) {
    return payload;
  }
  const QMimeData *mime = cb->mimeData();
  if (!mime) {
    return payload;
  }
  const QString mimeType =
      QString::fromLatin1(p_isRows ? c_tableRowsMimeType : c_tableColumnsMimeType);
  if (!mime->hasFormat(mimeType)) {
    return payload;
  }

  QJsonParseError err;
  const QJsonDocument jdoc = QJsonDocument::fromJson(mime->data(mimeType), &err);
  if (err.error != QJsonParseError::NoError || !jdoc.isObject()) {
    return payload;
  }
  const QJsonObject obj = jdoc.object();
  if (obj.value(QStringLiteral("version")).toInt(-1) != c_tableClipboardVersion) {
    return payload;
  }
  const QString expectedKind = p_isRows ? QStringLiteral("rows") : QStringLiteral("columns");
  if (obj.value(QStringLiteral("kind")).toString() != expectedKind) {
    return payload;
  }
  const int rows = obj.value(QStringLiteral("rows")).toInt(0);
  const int cols = obj.value(QStringLiteral("cols")).toInt(0);
  const QString html = obj.value(QStringLiteral("html")).toString();
  if (!withinTableLimits(rows, cols) || !htmlWithinClipboardCellBound(html)) {
    return payload;
  }

  if (!p_isRows && obj.contains(QStringLiteral("columnWidths"))) {
    const QJsonArray arr = obj.value(QStringLiteral("columnWidths")).toArray();
    if (arr.size() == cols) {
      QList<QTextLength> widths;
      widths.reserve(cols);
      bool allValid = true;
      for (const QJsonValue &v : arr) {
        if (!v.isObject()) {
          allValid = false;
          break;
        }
        const QJsonObject wo = v.toObject();
        const int typeInt = wo.value(QStringLiteral("type")).toInt(-1);
        const qreal val = wo.value(QStringLiteral("value")).toDouble(0.0);
        if (typeInt < QTextLength::VariableLength || typeInt > QTextLength::PercentageLength ||
            val < 0.0) {
          allValid = false;
          break;
        }
        widths.append(QTextLength(static_cast<QTextLength::Type>(typeInt), val));
      }
      if (allValid) {
        payload.m_columnWidths = widths;
      }
    }
  }

  payload.m_rows = rows;
  payload.m_cols = cols;
  payload.m_html = html;
  return payload;
}

QString cellPlainText(const QTextTableCell &p_cell) {
  QStringList parts;
  const QTextBlock lastBlk = p_cell.lastCursorPosition().block();
  for (QTextBlock blk = p_cell.firstCursorPosition().block(); blk.isValid(); blk = blk.next()) {
    parts.append(blk.text());
    if (blk == lastBlk) {
      break;
    }
  }
  return parts.join(QLatin1Char(' '));
}

bool serializeTableSliceToClipboard(const VTextEdit *p_textEdit, const QTextTable *p_table,
                                    bool p_isRows, int p_startRow, int p_rowCount, int p_startCol,
                                    int p_colCount) {
  QClipboard *cb = QApplication::clipboard();
  if (!cb || !p_textEdit || !p_textEdit->document() || !p_table) {
    return false;
  }
  if (!withinTableLimits(p_rowCount, p_colCount)) {
    return false;
  }

  QVector<TableCellSnapshot> snaps;
  QStringList tsvRows;
  tsvRows.reserve(p_rowCount);
  for (int r = p_startRow; r < p_startRow + p_rowCount; ++r) {
    QStringList tsvCols;
    tsvCols.reserve(p_colCount);
    for (int c = p_startCol; c < p_startCol + p_colCount; ++c) {
      const QTextTableCell cell = p_table->cellAt(r, c);
      if (!cell.isValid()) {
        tsvCols.append(QString());
        continue;
      }
      if (cell.row() == r && cell.column() == c) {
        snaps.append(snapshotTableCell(p_table, cell));
        tsvCols.append(cellPlainText(cell));
      } else {
        tsvCols.append(QString());
      }
    }
    tsvRows.append(tsvCols.join(QLatin1Char('\t')));
  }

  QTextDocument tmpDoc;
  tmpDoc.setUndoRedoEnabled(false);
  tmpDoc.setDefaultFont(p_textEdit->document()->defaultFont());

  QTextTableFormat tmpFmt = p_table->format();
  const QList<QTextLength> origConstraints = tmpFmt.columnWidthConstraints();
  if (!p_isRows && origConstraints.size() == p_table->columns()) {
    tmpFmt.setColumnWidthConstraints(origConstraints.mid(p_startCol, p_colCount));
  } else if (origConstraints.size() != p_colCount) {
    tmpFmt.clearColumnWidthConstraints();
  }
  const int origHeaderRows = tmpFmt.headerRowCount();
  tmpFmt.setHeaderRowCount(p_isRows ? qBound(0, origHeaderRows - p_startRow, p_rowCount)
                                    : qBound(0, origHeaderRows, p_rowCount));

  QTextCursor tmpCur(&tmpDoc);
  QTextTable *tmpTable = tmpCur.insertTable(p_rowCount, p_colCount, tmpFmt);
  if (!tmpTable) {
    return false;
  }

  for (const auto &snap : snaps) {
    if (snap.m_rowSpan > 1 || snap.m_colSpan > 1) {
      tmpTable->mergeCells(snap.m_row - p_startRow, snap.m_col - p_startCol, snap.m_rowSpan,
                           snap.m_colSpan);
    }
  }
  QHash<QTextList *, QPointer<QTextList>> listMap;
  for (const auto &snap : snaps) {
    restoreTableCell(tmpTable, snap.m_row - p_startRow, snap.m_col - p_startCol, snap, listMap);
  }

  const QString html = RichTextHtmlCodec::toHtml(&tmpDoc);
  if (!htmlWithinClipboardCellBound(html)) {
    return false;
  }

  QJsonObject obj;
  obj.insert(QStringLiteral("version"), c_tableClipboardVersion);
  obj.insert(QStringLiteral("kind"), p_isRows ? QStringLiteral("rows") : QStringLiteral("columns"));
  obj.insert(QStringLiteral("rows"), p_rowCount);
  obj.insert(QStringLiteral("cols"), p_colCount);
  obj.insert(QStringLiteral("html"), html);
  if (!p_isRows && origConstraints.size() == p_table->columns()) {
    QJsonArray widthsArr;
    for (int i = 0; i < p_colCount; ++i) {
      const QTextLength &len = origConstraints[p_startCol + i];
      QJsonObject wo;
      wo.insert(QStringLiteral("type"), static_cast<int>(len.type()));
      wo.insert(QStringLiteral("value"), len.rawValue());
      widthsArr.append(wo);
    }
    obj.insert(QStringLiteral("columnWidths"), widthsArr);
  }

  auto *mime = new QMimeData();
  mime->setData(QString::fromLatin1(p_isRows ? c_tableRowsMimeType : c_tableColumnsMimeType),
                QJsonDocument(obj).toJson(QJsonDocument::Compact));
  mime->setHtml(html);
  mime->setText(tsvRows.join(QLatin1Char('\n')));
  cb->setMimeData(mime);
  return true;
}

struct CellMerge {
  int m_row = 0;
  int m_col = 0;
  int m_rowSpan = 1;
  int m_colSpan = 1;
};

QVector<CellMerge> collectMergesInRange(const QTextTable *p_table, int p_startRow, int p_rowCount,
                                        int p_startCol, int p_colCount) {
  QVector<CellMerge> result;
  for (int r = p_startRow; r < p_startRow + p_rowCount; ++r) {
    for (int c = p_startCol; c < p_startCol + p_colCount; ++c) {
      const QTextTableCell cell = p_table->cellAt(r, c);
      if (!cell.isValid() || cell.row() != r || cell.column() != c) {
        continue;
      }
      if (cell.rowSpan() > 1 || cell.columnSpan() > 1) {
        result.append({r, c, cell.rowSpan(), cell.columnSpan()});
      }
    }
  }
  return result;
}

QVector<CellMerge> collectAllVerticalMerges(const QTextTable *p_table) {
  QVector<CellMerge> result;
  const int rows = p_table->rows();
  const int cols = p_table->columns();
  for (int r = 0; r < rows; ++r) {
    for (int c = 0; c < cols; ++c) {
      const QTextTableCell cell = p_table->cellAt(r, c);
      if (!cell.isValid() || cell.row() != r || cell.column() != c) {
        continue;
      }
      if (cell.rowSpan() > 1) {
        result.append({r, c, cell.rowSpan(), cell.columnSpan()});
      }
    }
  }
  return result;
}

QTextTable *findFirstTable(QTextDocument *p_doc) {
  if (!p_doc || !p_doc->rootFrame()) {
    return nullptr;
  }
  for (QTextFrame *frame : p_doc->rootFrame()->childFrames()) {
    if (auto *table = qobject_cast<QTextTable *>(frame)) {
      return table;
    }
  }
  return nullptr;
}
} // namespace

QPair<int, int> RichTextFormatOps::selectedTableRowRange(const QTextTable *p_table,
                                                         const QTextCursor &p_cursor) {
  const TableSelectionBounds b = tableSelectionBounds(p_table, p_cursor);
  return b.isValid() ? qMakePair(b.m_firstRow, b.m_rowCount) : qMakePair(-1, 0);
}

QPair<int, int> RichTextFormatOps::selectedTableColumnRange(const QTextTable *p_table,
                                                            const QTextCursor &p_cursor) {
  const TableSelectionBounds b = tableSelectionBounds(p_table, p_cursor);
  return b.isValid() ? qMakePair(b.m_firstCol, b.m_colCount) : qMakePair(-1, 0);
}

bool RichTextFormatOps::canCopyTableRows(const QTextTable *p_table, int p_startRow,
                                         int p_rowCount) {
  if (!p_table || p_startRow < 0 || p_rowCount <= 0 || p_startRow + p_rowCount > p_table->rows()) {
    return false;
  }
  if (!withinTableLimits(p_rowCount, p_table->columns())) {
    return false;
  }
  return !rowsHaveBoundaryCrossingSpan(p_table, p_startRow, p_rowCount);
}

bool RichTextFormatOps::canCutTableRows(const QTextTable *p_table, int p_startRow, int p_rowCount) {
  return canCopyTableRows(p_table, p_startRow, p_rowCount) && p_rowCount < p_table->rows();
}

bool RichTextFormatOps::canPasteTableRowsAt(const QTextTable *p_table, int p_insertRow) {
  if (!p_table || p_insertRow < 0 || p_insertRow > p_table->rows()) {
    return false;
  }
  if (seamHasCrossingRowSpan(p_table, p_insertRow)) {
    return false;
  }
  const TableClipboardPayload payload = parseTableClipboardPayload(true);
  if (!payload.isValid()) {
    return false;
  }
  const qint64 finalRows = qint64(p_table->rows()) + payload.m_rows;
  const qint64 finalCols = qMax<qint64>(p_table->columns(), payload.m_cols);
  return withinTableLimits(finalRows, finalCols);
}

int RichTextFormatOps::clipboardTableRowCount() {
  const TableClipboardPayload payload = parseTableClipboardPayload(true);
  return payload.isValid() ? payload.m_rows : 0;
}

bool RichTextFormatOps::copyTableRows(const VTextEdit *p_textEdit) {
  if (!p_textEdit) {
    return false;
  }
  const QTextCursor cursor = p_textEdit->textCursor();
  const QTextTable *table = cursor.currentTable();
  if (!table) {
    return false;
  }
  const QPair<int, int> range = selectedTableRowRange(table, cursor);
  if (!canCopyTableRows(table, range.first, range.second)) {
    return false;
  }
  return serializeTableSliceToClipboard(p_textEdit, table, true, range.first, range.second, 0,
                                        table->columns());
}

void RichTextFormatOps::cutTableRows(VTextEdit *p_textEdit) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  QTextCursor cursor = p_textEdit->textCursor();
  QPointer<QTextTable> table(cursor.currentTable());
  if (!table) {
    return;
  }
  const QTextTableCell curCell = table->cellAt(cursor);
  const int curCol = curCell.isValid() ? curCell.column() : 0;
  const QPair<int, int> range = selectedTableRowRange(table, cursor);
  if (!canCutTableRows(table, range.first, range.second)) {
    return;
  }
  if (!serializeTableSliceToClipboard(p_textEdit, table, true, range.first, range.second, 0,
                                      table->columns())) {
    return;
  }

  const QVector<CellMerge> mergesToSplit =
      collectMergesInRange(table, range.first, range.second, 0, table->columns());
  cursor.beginEditBlock();
  for (const auto &m : mergesToSplit) {
    table->splitCell(m.m_row, m.m_col, 1, 1);
  }
  table->removeRows(range.first, range.second);
  if (table && table->rows() > 0) {
    QTextTableFormat tf = table->format();
    if (tf.headerRowCount() > table->rows()) {
      tf.setHeaderRowCount(table->rows());
      table->setFormat(tf);
    }
  }
  cursor.endEditBlock();

  if (table && table->rows() > 0 && table->columns() > 0) {
    const int r = qMin(range.first, table->rows() - 1);
    const int c = qMin(curCol, table->columns() - 1);
    p_textEdit->setTextCursor(table->cellAt(r, c).firstCursorPosition());
  }
}

void RichTextFormatOps::pasteTableRows(VTextEdit *p_textEdit, bool p_after, const Theme *p_theme) {
  if (!p_textEdit || p_textEdit->isReadOnly() || !p_textEdit->document()) {
    return;
  }
  QTextCursor cursor = p_textEdit->textCursor();
  QPointer<QTextTable> table(cursor.currentTable());
  if (!table) {
    return;
  }
  const QTextTableCell curCell = table->cellAt(cursor);
  if (!curCell.isValid()) {
    return;
  }
  const int curCol = curCell.column();
  const int insertRow = p_after ? (curCell.row() + curCell.rowSpan()) : curCell.row();
  if (!canPasteTableRowsAt(table, insertRow)) {
    return;
  }
  const TableClipboardPayload payload = parseTableClipboardPayload(true);
  if (!payload.isValid() || !htmlWithinClipboardCellBound(payload.m_html)) {
    return;
  }
  const QSharedPointer<QTextDocument> srcDoc = RichTextHtmlCodec::documentFromHtmlForEditor(
      payload.m_html, p_textEdit->document()->defaultFont(), p_theme);
  QTextTable *srcTable = findFirstTable(srcDoc.data());
  if (!srcTable || srcTable->rows() != payload.m_rows || srcTable->columns() != payload.m_cols) {
    return;
  }

  const int origRows = table->rows();
  const int origCols = table->columns();
  const int srcRows = srcTable->rows();
  const int srcCols = srcTable->columns();
  if (!withinTableLimits(qint64(origRows) + srcRows, qMax<qint64>(origCols, srcCols))) {
    return;
  }

  QVector<TableCellSnapshot> srcSnaps;
  for (int r = 0; r < srcRows; ++r) {
    for (int c = 0; c < srcCols; ++c) {
      const QTextTableCell cell = srcTable->cellAt(r, c);
      if (cell.isValid() && cell.row() == r && cell.column() == c) {
        srcSnaps.append(snapshotTableCell(srcTable, cell));
      }
    }
  }

  const QVector<CellMerge> rightEdgeMerges =
      (srcCols > origCols) ? collectAllVerticalMerges(table) : QVector<CellMerge>();
  const QList<QTextLength> origConstraints = table->format().columnWidthConstraints();

  cursor.beginEditBlock();
  if (srcCols > origCols) {
    for (const auto &m : rightEdgeMerges) {
      table->splitCell(m.m_row, m.m_col, 1, 1);
    }
    table->appendColumns(srcCols - origCols);
    for (const auto &m : rightEdgeMerges) {
      table->mergeCells(m.m_row, m.m_col, m.m_rowSpan, m.m_colSpan);
    }
    if (origConstraints.size() == origCols) {
      QTextTableFormat tf = table->format();
      QList<QTextLength> constraints = origConstraints;
      for (int i = origCols; i < srcCols; ++i) {
        constraints.append(QTextLength(QTextLength::VariableLength, 0));
      }
      tf.setColumnWidthConstraints(constraints);
      table->setFormat(tf);
    }
  }

  table->insertRows(insertRow, srcRows);
  for (const auto &snap : srcSnaps) {
    if (snap.m_rowSpan > 1 || snap.m_colSpan > 1) {
      table->mergeCells(insertRow + snap.m_row, snap.m_col, snap.m_rowSpan, snap.m_colSpan);
    }
  }
  QHash<QTextList *, QPointer<QTextList>> listMap;
  for (const auto &snap : srcSnaps) {
    restoreTableCell(table, insertRow + snap.m_row, snap.m_col, snap, listMap);
  }
  cursor.endEditBlock();

  if (table && insertRow < table->rows() && table->columns() > 0) {
    const int c = qMin(curCol, table->columns() - 1);
    p_textEdit->setTextCursor(table->cellAt(insertRow, c).firstCursorPosition());
  }
}

bool RichTextFormatOps::canCopyTableColumns(const QTextTable *p_table, int p_startCol,
                                            int p_colCount) {
  if (!p_table || p_startCol < 0 || p_colCount <= 0 ||
      p_startCol + p_colCount > p_table->columns()) {
    return false;
  }
  if (!withinTableLimits(p_table->rows(), p_colCount)) {
    return false;
  }
  return !columnsHaveBoundaryCrossingSpan(p_table, p_startCol, p_colCount);
}

bool RichTextFormatOps::canCutTableColumns(const QTextTable *p_table, int p_startCol,
                                           int p_colCount) {
  return canCopyTableColumns(p_table, p_startCol, p_colCount) && p_colCount < p_table->columns();
}

bool RichTextFormatOps::canPasteTableColumnsAt(const QTextTable *p_table, int p_insertCol) {
  if (!p_table || p_insertCol < 0 || p_insertCol > p_table->columns()) {
    return false;
  }
  if (seamHasCrossingColSpan(p_table, p_insertCol)) {
    return false;
  }
  const TableClipboardPayload payload = parseTableClipboardPayload(false);
  if (!payload.isValid()) {
    return false;
  }
  const qint64 finalRows = qMax<qint64>(p_table->rows(), payload.m_rows);
  const qint64 finalCols = qint64(p_table->columns()) + payload.m_cols;
  return withinTableLimits(finalRows, finalCols);
}

int RichTextFormatOps::clipboardTableColumnCount() {
  const TableClipboardPayload payload = parseTableClipboardPayload(false);
  return payload.isValid() ? payload.m_cols : 0;
}

bool RichTextFormatOps::copyTableColumns(const VTextEdit *p_textEdit) {
  if (!p_textEdit) {
    return false;
  }
  const QTextCursor cursor = p_textEdit->textCursor();
  const QTextTable *table = cursor.currentTable();
  if (!table) {
    return false;
  }
  const QPair<int, int> range = selectedTableColumnRange(table, cursor);
  if (!canCopyTableColumns(table, range.first, range.second)) {
    return false;
  }
  return serializeTableSliceToClipboard(p_textEdit, table, false, 0, table->rows(), range.first,
                                        range.second);
}

void RichTextFormatOps::cutTableColumns(VTextEdit *p_textEdit) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  QTextCursor cursor = p_textEdit->textCursor();
  QPointer<QTextTable> table(cursor.currentTable());
  if (!table) {
    return;
  }
  const QTextTableCell curCell = table->cellAt(cursor);
  const int curRow = curCell.isValid() ? curCell.row() : 0;
  const int origCols = table->columns();
  const QList<QTextLength> origConstraints = table->format().columnWidthConstraints();
  const QPair<int, int> range = selectedTableColumnRange(table, cursor);
  if (!canCutTableColumns(table, range.first, range.second)) {
    return;
  }
  if (!serializeTableSliceToClipboard(p_textEdit, table, false, 0, table->rows(), range.first,
                                      range.second)) {
    return;
  }

  const QVector<CellMerge> mergesToSplit =
      collectMergesInRange(table, 0, table->rows(), range.first, range.second);
  cursor.beginEditBlock();
  for (const auto &m : mergesToSplit) {
    table->splitCell(m.m_row, m.m_col, 1, 1);
  }
  table->removeColumns(range.first, range.second);
  if (table && table->columns() > 0 && origConstraints.size() == origCols) {
    QTextTableFormat tf = table->format();
    QList<QTextLength> constraints = origConstraints;
    constraints.remove(range.first, range.second);
    tf.setColumnWidthConstraints(constraints);
    table->setFormat(tf);
  }
  cursor.endEditBlock();

  if (table && table->rows() > 0 && table->columns() > 0) {
    const int r = qMin(curRow, table->rows() - 1);
    const int c = qMin(range.first, table->columns() - 1);
    p_textEdit->setTextCursor(table->cellAt(r, c).firstCursorPosition());
  }
}

void RichTextFormatOps::pasteTableColumns(VTextEdit *p_textEdit, bool p_after,
                                          const Theme *p_theme) {
  if (!p_textEdit || p_textEdit->isReadOnly() || !p_textEdit->document()) {
    return;
  }
  QTextCursor cursor = p_textEdit->textCursor();
  QPointer<QTextTable> table(cursor.currentTable());
  if (!table) {
    return;
  }
  const QTextTableCell curCell = table->cellAt(cursor);
  if (!curCell.isValid()) {
    return;
  }
  const int curRow = curCell.row();
  const int insertCol = p_after ? (curCell.column() + curCell.columnSpan()) : curCell.column();
  if (!canPasteTableColumnsAt(table, insertCol)) {
    return;
  }
  const TableClipboardPayload payload = parseTableClipboardPayload(false);
  if (!payload.isValid() || !htmlWithinClipboardCellBound(payload.m_html)) {
    return;
  }
  const QSharedPointer<QTextDocument> srcDoc = RichTextHtmlCodec::documentFromHtmlForEditor(
      payload.m_html, p_textEdit->document()->defaultFont(), p_theme);
  QTextTable *srcTable = findFirstTable(srcDoc.data());
  if (!srcTable || srcTable->rows() != payload.m_rows || srcTable->columns() != payload.m_cols) {
    return;
  }

  const int origRows = table->rows();
  const int origCols = table->columns();
  const int srcRows = srcTable->rows();
  const int srcCols = srcTable->columns();
  if (!withinTableLimits(qMax<qint64>(origRows, srcRows), qint64(origCols) + srcCols)) {
    return;
  }

  QVector<TableCellSnapshot> srcSnaps;
  for (int r = 0; r < srcRows; ++r) {
    for (int c = 0; c < srcCols; ++c) {
      const QTextTableCell cell = srcTable->cellAt(r, c);
      if (cell.isValid() && cell.row() == r && cell.column() == c) {
        srcSnaps.append(snapshotTableCell(srcTable, cell));
      }
    }
  }

  const QVector<CellMerge> verticalMerges = collectAllVerticalMerges(table);
  const QList<QTextLength> origConstraints = table->format().columnWidthConstraints();

  cursor.beginEditBlock();
  if (srcRows > origRows) {
    table->appendRows(srcRows - origRows);
  }
  for (const auto &m : verticalMerges) {
    table->splitCell(m.m_row, m.m_col, 1, 1);
  }
  if (insertCol == origCols) {
    table->appendColumns(srcCols);
  } else {
    table->insertColumns(insertCol, srcCols);
  }
  for (const auto &m : verticalMerges) {
    const int shiftedCol = (m.m_col >= insertCol) ? (m.m_col + srcCols) : m.m_col;
    table->mergeCells(m.m_row, shiftedCol, m.m_rowSpan, m.m_colSpan);
  }
  for (const auto &snap : srcSnaps) {
    if (snap.m_rowSpan > 1 || snap.m_colSpan > 1) {
      table->mergeCells(snap.m_row, insertCol + snap.m_col, snap.m_rowSpan, snap.m_colSpan);
    }
  }
  QHash<QTextList *, QPointer<QTextList>> listMap;
  for (const auto &snap : srcSnaps) {
    restoreTableCell(table, snap.m_row, insertCol + snap.m_col, snap, listMap);
  }

  const bool hasSrcWidths = (payload.m_columnWidths.size() == srcCols);
  if (origConstraints.size() == origCols || (origConstraints.isEmpty() && hasSrcWidths)) {
    QTextTableFormat tf = table->format();
    QList<QTextLength> constraints = origConstraints;
    if (constraints.isEmpty()) {
      constraints.fill(QTextLength(QTextLength::VariableLength, 0), origCols);
    }
    for (int i = 0; i < srcCols; ++i) {
      const QTextLength w =
          hasSrcWidths ? payload.m_columnWidths[i] : QTextLength(QTextLength::VariableLength, 0);
      constraints.insert(insertCol + i, w);
    }
    tf.setColumnWidthConstraints(constraints);
    table->setFormat(tf);
  }
  cursor.endEditBlock();

  if (table && table->rows() > 0 && insertCol < table->columns()) {
    const int r = qMin(curRow, table->rows() - 1);
    p_textEdit->setTextCursor(table->cellAt(r, insertCol).firstCursorPosition());
  }
}

void RichTextFormatOps::resizeTable(VTextEdit *p_textEdit, int p_rows, int p_cols) {
  if (!p_textEdit || p_textEdit->isReadOnly() || p_rows < 1 || p_cols < 1) {
    return;
  }
  QTextCursor cursor = p_textEdit->textCursor();
  QPointer<QTextTable> table(cursor.currentTable());
  if (!table) {
    return;
  }
  const int currentRows = table->rows();
  const int currentCols = table->columns();
  if (p_rows == currentRows && p_cols == currentCols) {
    return;
  }
  const QTextTableCell curCell = table->cellAt(cursor);
  const int targetRow = curCell.isValid() ? curCell.row() : 0;
  const int targetCol = curCell.isValid() ? curCell.column() : 0;

  struct SurvivingMerge {
    int m_row = 0;
    int m_col = 0;
    int m_rowSpan = 1;
    int m_colSpan = 1;
  };
  QVector<SurvivingMerge> toSplit;
  QVector<SurvivingMerge> toRemerge;
  if (p_rows < currentRows || p_cols < currentCols || p_cols > currentCols) {
    for (int r = 0; r < currentRows; ++r) {
      for (int c = 0; c < currentCols; ++c) {
        const QTextTableCell cell = table->cellAt(r, c);
        if (!cell.isValid() || cell.row() != r || cell.column() != c) {
          continue;
        }
        const int rs = cell.rowSpan();
        const int cs = cell.columnSpan();
        if (rs <= 1 && cs <= 1) {
          continue;
        }
        const bool intersectsRemoved = (r + rs > p_rows) || (c + cs > p_cols);
        const bool touchesGrowingRightEdge =
            (p_cols > currentCols) && (rs > 1) && (c + cs == currentCols);
        if (intersectsRemoved || touchesGrowingRightEdge) {
          toSplit.append({r, c, rs, cs});
          if (r < p_rows && c < p_cols) {
            const int keepRows = qMin(r + rs, p_rows) - r;
            const int keepCols = qMin(c + cs, p_cols) - c;
            if (keepRows > 1 || keepCols > 1) {
              toRemerge.append({r, c, keepRows, keepCols});
            }
          }
        }
      }
    }
  }

  cursor.beginEditBlock();
  for (const auto &m : toSplit) {
    table->splitCell(m.m_row, m.m_col, 1, 1);
  }
  // Shrink before growing to avoid creating huge intermediate cell grids on mixed resizes.
  if (p_rows < currentRows) {
    table->removeRows(p_rows, currentRows - p_rows);
  }
  if (p_cols < currentCols) {
    table->removeColumns(p_cols, currentCols - p_cols);
  }
  if (p_rows > currentRows) {
    table->appendRows(p_rows - currentRows);
  }
  if (p_cols > currentCols) {
    table->appendColumns(p_cols - currentCols);
  }
  for (const auto &m : toRemerge) {
    table->mergeCells(m.m_row, m.m_col, m.m_rowSpan, m.m_colSpan);
  }

  QTextTableFormat tf = table->format();
  bool formatChanged = false;
  if (tf.headerRowCount() > p_rows) {
    tf.setHeaderRowCount(p_rows);
    formatChanged = true;
  }
  QList<QTextLength> constraints = tf.columnWidthConstraints();
  if (constraints.size() > p_cols) {
    constraints.resize(p_cols);
    tf.setColumnWidthConstraints(constraints);
    formatChanged = true;
  }
  if (formatChanged) {
    table->setFormat(tf);
  }
  cursor.endEditBlock();

  if (table && table->rows() > 0 && table->columns() > 0) {
    const int r = qMin(targetRow, table->rows() - 1);
    const int c = qMin(targetCol, table->columns() - 1);
    p_textEdit->setTextCursor(table->cellAt(r, c).firstCursorPosition());
  }
}

void RichTextFormatOps::mergeTableCells(VTextEdit *p_textEdit) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  QTextCursor cursor = p_textEdit->textCursor();
  QTextTable *table = cursor.currentTable();
  if (!table) {
    return;
  }
  int firstRow = -1, numRows = -1, firstCol = -1, numCols = -1;
  cursor.selectedTableCells(&firstRow, &numRows, &firstCol, &numCols);
  if (firstRow < 0 || (numRows <= 1 && numCols <= 1)) {
    return;
  }
  cursor.beginEditBlock();
  table->mergeCells(cursor);
  cursor.endEditBlock();
}

void RichTextFormatOps::splitTableCell(VTextEdit *p_textEdit) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  QTextCursor cursor = p_textEdit->textCursor();
  QTextTable *table = cursor.currentTable();
  if (!table) {
    return;
  }
  const QTextTableCell cell = table->cellAt(cursor);
  if (!cell.isValid() || (cell.rowSpan() <= 1 && cell.columnSpan() <= 1)) {
    return;
  }
  cursor.beginEditBlock();
  table->splitCell(cell.row(), cell.column(), 1, 1);
  cursor.endEditBlock();
}

void RichTextFormatOps::deleteTable(VTextEdit *p_textEdit) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  QTextCursor cursor = p_textEdit->textCursor();
  QTextTable *table = cursor.currentTable();
  if (!table || table->rows() <= 0) {
    return;
  }
  cursor.beginEditBlock();
  table->removeRows(0, table->rows());
  cursor.endEditBlock();
}

bool RichTextFormatOps::isTableColumnSpanned(const QTextTable *p_table, int p_column) {
  if (!p_table || p_column < 0 || p_column >= p_table->columns()) {
    return false;
  }
  for (int r = 0; r < p_table->rows(); ++r) {
    const QTextTableCell cell = p_table->cellAt(r, p_column);
    if (cell.isValid() && cell.columnSpan() > 1) {
      return true;
    }
  }
  return false;
}

Qt::Alignment RichTextFormatOps::tableColumnAlignment(const QTextTable *p_table, int p_column) {
  if (!p_table || p_column < 0 || p_column >= p_table->columns()) {
    return Qt::Alignment();
  }
  bool sawAny = false;
  Qt::Alignment common;
  for (int r = 0; r < p_table->rows(); ++r) {
    const QTextTableCell cell = p_table->cellAt(r, p_column);
    if (!cell.isValid() || cell.row() != r || cell.column() != p_column || cell.columnSpan() > 1) {
      continue;
    }
    const QTextBlock lastBlk = cell.lastCursorPosition().block();
    for (QTextBlock blk = cell.firstCursorPosition().block(); blk.isValid(); blk = blk.next()) {
      const QTextBlockFormat bf = blk.blockFormat();
      Qt::Alignment horiz;
      if (bf.hasProperty(QTextFormat::BlockAlignment)) {
        const Qt::Alignment a = bf.alignment() & Qt::AlignHorizontal_Mask;
        if (a == Qt::AlignHCenter || a == Qt::AlignRight || a == Qt::AlignLeft) {
          horiz = a;
        }
      }
      if (!sawAny) {
        common = horiz;
        sawAny = true;
      } else if (common != horiz) {
        return Qt::Alignment();
      }
      if (blk == lastBlk) {
        break;
      }
    }
  }
  return sawAny ? common : Qt::Alignment();
}

void RichTextFormatOps::setTableColumnAlignment(VTextEdit *p_textEdit, int p_column,
                                                Qt::Alignment p_alignment) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  QTextCursor cursor = p_textEdit->textCursor();
  QTextTable *table = cursor.currentTable();
  if (!table || p_column < 0 || p_column >= table->columns() ||
      isTableColumnSpanned(table, p_column)) {
    return;
  }
  const Qt::Alignment desired = p_alignment & Qt::AlignHorizontal_Mask;
  // Check whether any affected block actually needs an update (handles mixed alignment
  // columns when resetting to Default, where tableColumnAlignment() returns Qt::Alignment()).
  bool needsUpdate = false;
  for (int r = 0; r < table->rows() && !needsUpdate; ++r) {
    const QTextTableCell cell = table->cellAt(r, p_column);
    if (!cell.isValid() || cell.row() != r || cell.column() != p_column || cell.columnSpan() > 1) {
      continue;
    }
    const QTextBlock lastBlk = cell.lastCursorPosition().block();
    for (QTextBlock blk = cell.firstCursorPosition().block(); blk.isValid(); blk = blk.next()) {
      const QTextBlockFormat bf = blk.blockFormat();
      if (desired == Qt::Alignment()) {
        if (bf.hasProperty(QTextFormat::BlockAlignment)) {
          needsUpdate = true;
          break;
        }
      } else {
        if (!bf.hasProperty(QTextFormat::BlockAlignment) ||
            (bf.alignment() & Qt::AlignHorizontal_Mask) != desired) {
          needsUpdate = true;
          break;
        }
      }
      if (blk == lastBlk) {
        break;
      }
    }
  }
  if (!needsUpdate) {
    return;
  }

  cursor.beginEditBlock();
  for (int r = 0; r < table->rows(); ++r) {
    const QTextTableCell cell = table->cellAt(r, p_column);
    if (!cell.isValid() || cell.row() != r || cell.column() != p_column || cell.columnSpan() > 1) {
      continue;
    }
    const QTextBlock lastBlk = cell.lastCursorPosition().block();
    for (QTextBlock blk = cell.firstCursorPosition().block(); blk.isValid(); blk = blk.next()) {
      QTextCursor edit(blk);
      QTextBlockFormat bf = blk.blockFormat();
      if (desired == Qt::Alignment()) {
        bf.clearProperty(QTextFormat::BlockAlignment);
      } else {
        bf.setAlignment(desired);
      }
      edit.setBlockFormat(bf);
      if (blk == lastBlk) {
        break;
      }
    }
  }
  cursor.endEditBlock();
}

QString RichTextFormatOps::tableToHtml(const QTextTable *p_table) {
  if (!p_table || p_table->rows() <= 0 || p_table->columns() <= 0) {
    return QString();
  }
  const int rows = p_table->rows();
  const int cols = p_table->columns();
  const int headerRowCount = p_table->format().headerRowCount();

  QString html = QStringLiteral("<table>\n"); // html-table-allow: generated from QTextTable
  for (int r = 0; r < rows; ++r) {
    html += QStringLiteral("  <tr>\n");
    for (int c = 0; c < cols; ++c) {
      const QTextTableCell cell = p_table->cellAt(r, c);
      if (!cell.isValid() || cell.row() != r || cell.column() != c) {
        continue;
      }
      const bool isHeader = (r < headerRowCount);
      const QString tag = isHeader ? QStringLiteral("th") : QStringLiteral("td");
      html += QStringLiteral("    <") + tag;
      if (cell.rowSpan() > 1) {
        html += QStringLiteral(" rowspan=\"%1\"").arg(cell.rowSpan());
      }
      if (cell.columnSpan() > 1) {
        html += QStringLiteral(" colspan=\"%1\"").arg(cell.columnSpan());
      }
      // Emit align attribute only if ALL blocks in this cell share the same explicit alignment.
      const QTextBlock firstBlk = cell.firstCursorPosition().block();
      const QTextBlock lastBlk = cell.lastCursorPosition().block();
      bool uniformAlign = true;
      bool hasAlign = false;
      Qt::Alignment cellAlign;
      for (QTextBlock blk = firstBlk; blk.isValid(); blk = blk.next()) {
        const QTextBlockFormat bf = blk.blockFormat();
        Qt::Alignment a;
        if (bf.hasProperty(QTextFormat::BlockAlignment)) {
          const Qt::Alignment h = bf.alignment() & Qt::AlignHorizontal_Mask;
          if (h == Qt::AlignLeft || h == Qt::AlignHCenter || h == Qt::AlignRight) {
            a = h;
          }
        }
        if (!hasAlign) {
          cellAlign = a;
          hasAlign = true;
        } else if (cellAlign != a) {
          uniformAlign = false;
          break;
        }
        if (blk == lastBlk) {
          break;
        }
      }
      if (uniformAlign && hasAlign) {
        if (cellAlign == Qt::AlignLeft) {
          html += QStringLiteral(" align=\"left\"");
        } else if (cellAlign == Qt::AlignHCenter) {
          html += QStringLiteral(" align=\"center\"");
        } else if (cellAlign == Qt::AlignRight) {
          html += QStringLiteral(" align=\"right\"");
        }
      }
      html += QLatin1Char('>');

      QStringList lines;
      for (QTextBlock blk = firstBlk; blk.isValid(); blk = blk.next()) {
        QString escaped = blk.text().toHtmlEscaped();
        escaped.replace(QChar::LineSeparator, QStringLiteral("<br>"));
        lines.append(escaped);
        if (blk == lastBlk) {
          break;
        }
      }
      html += lines.join(QStringLiteral("<br>"));
      html += QStringLiteral("</") + tag + QStringLiteral(">\n");
    }
    html += QStringLiteral("  </tr>\n");
  }
  html += QStringLiteral("</table>");
  return html;
}

bool RichTextFormatOps::isInTable(const VTextEdit *p_textEdit) {
  return p_textEdit && p_textEdit->textCursor().currentTable() != nullptr;
}

RichTextFormatState RichTextFormatOps::formatState(const VTextEdit *p_textEdit) {
  RichTextFormatState state;
  if (!p_textEdit) {
    return state;
  }

  const QTextCursor cursor = p_textEdit->textCursor();
  QTextCharFormat cfmt;
  if (!resolveToggleSourceCharFormat(p_textEdit, cfmt)) {
    cfmt = cursor.charFormat();
  }
  const QTextBlockFormat bfmt = cursor.blockFormat();

  state.m_bold = cfmt.fontWeight() >= QFont::Bold;
  state.m_italic = cfmt.fontItalic();
  state.m_underline = cfmt.fontUnderline();
  state.m_strikethrough = cfmt.fontStrikeOut();
  state.m_inlineCode = cfmt.boolProperty(c_richTextInlineCodeProperty);

  if (cfmt.hasProperty(QTextFormat::ForegroundBrush) && cfmt.foreground().style() != Qt::NoBrush) {
    state.m_textColor = cfmt.foreground().color();
  }
  if (cfmt.hasProperty(QTextFormat::BackgroundBrush) && cfmt.background().style() != Qt::NoBrush) {
    state.m_backgroundColor = cfmt.background().color();
  }
  if (cfmt.hasProperty(QTextFormat::FontFamilies)) {
    const auto fams = cfmt.fontFamilies().toStringList();
    if (!fams.isEmpty()) {
      state.m_fontFamily = fams.first();
    }
  }
  if (state.m_fontFamily.isEmpty()) {
    state.m_fontFamily = p_textEdit->document()->defaultFont().family();
  }
  if (cfmt.hasProperty(QTextFormat::FontPointSize) && cfmt.fontPointSize() > 0) {
    state.m_fontPointSize = cfmt.fontPointSize();
  } else {
    state.m_fontPointSize = p_textEdit->document()->defaultFont().pointSizeF();
  }

  state.m_headingLevel = bfmt.headingLevel();
  state.m_alignment = bfmt.alignment();
  if (QTextList *list = cursor.currentList()) {
    state.m_listStyle = list->format().style();
    const auto marker = bfmt.marker();
    if (marker == QTextBlockFormat::MarkerType::Unchecked) {
      state.m_taskList = true;
    } else if (marker == QTextBlockFormat::MarkerType::Checked) {
      state.m_checkedTaskList = true;
    }
  }
  state.m_inBlockquote = bfmt.boolProperty(c_richTextBlockquoteProperty);
  state.m_inCodeBlock = bfmt.boolProperty(c_richTextCodeBlockProperty);
  if (state.m_inCodeBlock) {
    state.m_codeBlockLanguage = bfmt.stringProperty(c_richTextCodeBlockLanguageProperty);
  }

  state.m_linkHref = linkAtCursor(p_textEdit);
  tableCellSelectionCapabilities(cursor, state.m_inTable, state.m_canMergeTableCells,
                                 state.m_canSplitTableCell);
  return state;
}

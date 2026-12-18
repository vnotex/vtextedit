#include "richtextformatops.h"

#include "richtextproperties.h"
#include <vtextedit/theme.h>
#include <vtextedit/vtextedit.h>

#include <QFontDatabase>
#include <QPalette>
#include <QPointer>
#include <QTextBlock>
#include <QTextBlockFormat>
#include <QTextCharFormat>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextFragment>
#include <QTextImageFormat>
#include <QTextList>
#include <QTextTable>
#include <QTextTableCell>
#include <QTextTableCellFormat>
#include <QTextTableFormat>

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

void mergeCharFormatOnSelectionOrCursor(VTextEdit *p_textEdit, const QTextCharFormat &p_fmt) {
  QTextCursor cursor = p_textEdit->textCursor();
  if (cursor.hasSelection()) {
    cursor.beginEditBlock();
    cursor.mergeCharFormat(p_fmt);
    cursor.endEditBlock();
    p_textEdit->setTextCursor(cursor);
  } else {
    p_textEdit->mergeCurrentCharFormat(p_fmt);
  }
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

QVector<QTextBlock> collectAffectedBlocks(QTextDocument *p_doc, const QTextCursor &p_cursor,
                                          bool &p_isComplexSelection);

// Images store their source and dimensions in the character format itself. Only replace
// the text runs between embedded objects, leaving the editor's selection untouched.
void clearTextFormats(const QTextBlock &p_block, int p_start, int p_end) {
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
  auto clearUntil = [&](int p_limit) {
    if (p_start < p_limit) {
      range.setPosition(p_start);
      range.setPosition(p_limit, QTextCursor::KeepAnchor);
      range.setCharFormat(QTextCharFormat());
    }
  };
  for (const auto &[start, end] : objects) {
    clearUntil(start);
    p_start = end;
  }
  clearUntil(p_end);
}
} // namespace

void RichTextFormatOps::toggleBold(VTextEdit *p_textEdit) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  const bool currentlyBold = p_textEdit->textCursor().charFormat().fontWeight() >= QFont::Bold;
  QTextCharFormat fmt;
  fmt.setFontWeight(currentlyBold ? QFont::Normal : QFont::Bold);
  mergeCharFormatOnSelectionOrCursor(p_textEdit, fmt);
}

void RichTextFormatOps::toggleItalic(VTextEdit *p_textEdit) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  QTextCharFormat fmt;
  fmt.setFontItalic(!p_textEdit->textCursor().charFormat().fontItalic());
  mergeCharFormatOnSelectionOrCursor(p_textEdit, fmt);
}

void RichTextFormatOps::toggleUnderline(VTextEdit *p_textEdit) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  QTextCharFormat fmt;
  fmt.setFontUnderline(!p_textEdit->textCursor().charFormat().fontUnderline());
  mergeCharFormatOnSelectionOrCursor(p_textEdit, fmt);
}

void RichTextFormatOps::toggleStrikethrough(VTextEdit *p_textEdit) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  QTextCharFormat fmt;
  fmt.setFontStrikeOut(!p_textEdit->textCursor().charFormat().fontStrikeOut());
  mergeCharFormatOnSelectionOrCursor(p_textEdit, fmt);
}

void RichTextFormatOps::toggleInlineCode(VTextEdit *p_textEdit, const Theme *p_theme) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  QTextCursor cursor = p_textEdit->textCursor();
  const bool isCode = cursor.charFormat().boolProperty(c_richTextInlineCodeProperty);

  if (isCode) {
    if (cursor.hasSelection()) {
      const int start = cursor.selectionStart();
      const int end = cursor.selectionEnd();
      QTextCursor walk(p_textEdit->document());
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
        block = block.next();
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
  if (p_color.isValid()) {
    QTextCharFormat fmt;
    fmt.setForeground(p_color);
    fmt.setProperty(c_richTextThemeOwnedFgProperty, false);
    mergeCharFormatOnSelectionOrCursor(p_textEdit, fmt);
  } else {
    QTextCursor cursor = p_textEdit->textCursor();
    if (cursor.hasSelection()) {
      QTextCharFormat fmt;
      fmt.setForeground(QBrush());
      fmt.setProperty(c_richTextThemeOwnedFgProperty, false);
      cursor.beginEditBlock();
      cursor.mergeCharFormat(fmt);
      cursor.endEditBlock();
    } else {
      QTextCharFormat cur = p_textEdit->currentCharFormat();
      cur.clearProperty(QTextFormat::ForegroundBrush);
      cur.clearProperty(c_richTextThemeOwnedFgProperty);
      p_textEdit->setCurrentCharFormat(cur);
    }
  }
}

void RichTextFormatOps::setBackgroundColor(VTextEdit *p_textEdit, const QColor &p_color) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  QTextCursor cursor = p_textEdit->textCursor();
  if (!cursor.hasSelection() && !p_color.isValid()) {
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
    p_textEdit->mergeCurrentCharFormat(fmt);
    return;
  }

  cursor.beginEditBlock();
  cursor.mergeCharFormat(fmt);
  cursor.endEditBlock();
  // Unlike other styles, highlighting finishes the selection in either drag direction.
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
  const int origAnchor = origCursor.anchor();
  const int origPos = origCursor.position();
  auto [first, last] = touchedBlocks(origCursor);

  QTextCharFormat charFmt;
  if (level > 0) {
    charFmt.setFontWeight(QFont::Bold);
    charFmt.setProperty(QTextFormat::FontSizeAdjustment, headingSizeAdjustment(level));
  } else {
    charFmt.setFontWeight(QFont::Normal);
    charFmt.setProperty(QTextFormat::FontSizeAdjustment, 0);
  }

  QTextCursor edit(p_textEdit->document());
  edit.beginEditBlock();
  for (QTextBlock b = first; b.isValid(); b = b.next()) {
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
    if (b == last) {
      break;
    }
  }
  edit.endEditBlock();

  QTextCursor restored(p_textEdit->document());
  restored.setPosition(origAnchor);
  restored.setPosition(origPos, QTextCursor::KeepAnchor);
  p_textEdit->setTextCursor(restored);
  p_textEdit->mergeCurrentCharFormat(charFmt);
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
  const int origAnchor = origCursor.anchor();
  const int origPos = origCursor.position();
  auto [first, last] = touchedBlocks(origCursor);
  const bool turnOff = first.blockFormat().boolProperty(c_richTextCodeBlockProperty);
  const int firstNum = first.blockNumber();
  const int lastNum = last.blockNumber();
  const BlockMargins cm = themedCodeBlockMargins(p_theme);
  const QString codeFont = themedCodeFontFamily(p_theme, Theme::CodeBlock);
  const QColor codeBg = themedCodeBackground(p_textEdit, p_theme, Theme::CodeBlock);

  QTextCursor edit(p_textEdit->document());
  edit.beginEditBlock();
  for (QTextBlock b = first; b.isValid(); b = b.next()) {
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
      edit.mergeBlockCharFormat(cfmt);
      const int textLen = b.length() - 1;
      if (textLen > 0) {
        edit.setPosition(b.position());
        edit.setPosition(b.position() + textLen, QTextCursor::KeepAnchor);
        edit.mergeCharFormat(cfmt);
      }
    }
    if (b == last) {
      break;
    }
  }
  normalizeCodeBlockMarginsInEdit(edit, p_textEdit->document(), firstNum, lastNum, p_theme);
  edit.endEditBlock();

  QTextCursor restored(p_textEdit->document());
  restored.setPosition(origAnchor);
  restored.setPosition(origPos, QTextCursor::KeepAnchor);
  p_textEdit->setTextCursor(restored);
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
      f.setAnchor(false);
      f.clearProperty(QTextFormat::AnchorHref);
      f.clearProperty(QTextFormat::FontUnderline);
      f.clearProperty(QTextFormat::TextUnderlineStyle);
      if (f.boolProperty(c_richTextThemeOwnedFgProperty)) {
        f.clearProperty(QTextFormat::ForegroundBrush);
        f.clearProperty(c_richTextThemeOwnedFgProperty);
      }
      clearThemedCharProperties(f, p_theme, Theme::Link, true);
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
    cur.setAnchor(false);
    cur.clearProperty(QTextFormat::AnchorHref);
    cur.clearProperty(QTextFormat::FontUnderline);
    cur.clearProperty(QTextFormat::TextUnderlineStyle);
    if (cur.boolProperty(c_richTextThemeOwnedFgProperty)) {
      cur.clearProperty(QTextFormat::ForegroundBrush);
      cur.clearProperty(c_richTextThemeOwnedFgProperty);
    }
    clearThemedCharProperties(cur, p_theme, Theme::Link, true);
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
  const QTextCharFormat cfmt = cursor.charFormat();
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

#include "richtextformatops.h"

#include "richtextproperties.h"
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
#include <QTextTableFormat>

using namespace vte;

namespace {
constexpr qreal c_blockquoteMargin = 24.0;
constexpr qreal c_codeBlockMargin = 8.0;

QString monospaceFamily() { return QFontDatabase::systemFont(QFontDatabase::FixedFont).family(); }

QColor subtleCodeBackground(const VTextEdit *p_textEdit) {
  const QColor base = p_textEdit->palette().color(QPalette::Base);
  return (base.value() > 128) ? QColor(0xF2, 0xF3, 0xF5) : QColor(0x2B, 0x2F, 0x36);
}

QColor linkColor(const VTextEdit *p_textEdit) {
  const QColor c = p_textEdit->palette().color(QPalette::Link);
  return c.isValid() ? c : QColor(0x09, 0x69, 0xDA);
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

void RichTextFormatOps::toggleInlineCode(VTextEdit *p_textEdit) {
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
          cfmt.clearProperty(QTextFormat::BackgroundBrush);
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
      curFmt.clearProperty(QTextFormat::BackgroundBrush);
      p_textEdit->setCurrentCharFormat(curFmt);
    }
  } else {
    QTextCharFormat fmt;
    fmt.setProperty(c_richTextInlineCodeProperty, true);
    fmt.setFontFamilies(QStringList{monospaceFamily()});
    fmt.setFontFixedPitch(true);
    fmt.setBackground(subtleCodeBackground(p_textEdit));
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
    mergeCharFormatOnSelectionOrCursor(p_textEdit, fmt);
  } else {
    QTextCursor cursor = p_textEdit->textCursor();
    if (cursor.hasSelection()) {
      QTextCharFormat fmt;
      fmt.setForeground(QBrush());
      cursor.beginEditBlock();
      cursor.mergeCharFormat(fmt);
      cursor.endEditBlock();
    } else {
      QTextCharFormat cur = p_textEdit->currentCharFormat();
      cur.clearProperty(QTextFormat::ForegroundBrush);
      p_textEdit->setCurrentCharFormat(cur);
    }
  }
}

void RichTextFormatOps::setBackgroundColor(VTextEdit *p_textEdit, const QColor &p_color) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  if (p_color.isValid()) {
    QTextCharFormat fmt;
    fmt.setBackground(p_color);
    mergeCharFormatOnSelectionOrCursor(p_textEdit, fmt);
  } else {
    QTextCursor cursor = p_textEdit->textCursor();
    if (cursor.hasSelection()) {
      QTextCharFormat fmt;
      fmt.setBackground(QBrush());
      cursor.beginEditBlock();
      cursor.mergeCharFormat(fmt);
      cursor.endEditBlock();
    } else {
      QTextCharFormat cur = p_textEdit->currentCharFormat();
      cur.clearProperty(QTextFormat::BackgroundBrush);
      p_textEdit->setCurrentCharFormat(cur);
    }
  }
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

void RichTextFormatOps::clearFormatting(VTextEdit *p_textEdit) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  QTextCursor cursor = p_textEdit->textCursor();
  cursor.beginEditBlock();
  const QTextCharFormat cleanChar;
  if (cursor.hasSelection()) {
    cursor.setCharFormat(cleanChar);
  }
  p_textEdit->setCurrentCharFormat(cleanChar);

  // Also reset heading level / blockquote / code block on touched blocks if a block is selected or
  // cursor has no selection.
  auto [first, last] = touchedBlocks(cursor);
  QTextCursor blockCur(p_textEdit->document());
  for (QTextBlock b = first; b.isValid(); b = b.next()) {
    QTextBlockFormat bfmt = b.blockFormat();
    bfmt.setHeadingLevel(0);
    bfmt.setNonBreakableLines(false);
    bfmt.clearProperty(c_richTextBlockquoteProperty);
    bfmt.clearProperty(c_richTextCodeBlockProperty);
    bfmt.clearProperty(c_richTextCodeBlockLanguageProperty);
    bfmt.setLeftMargin(0);
    bfmt.setRightMargin(0);
    bfmt.clearProperty(QTextFormat::BackgroundBrush);
    blockCur.setPosition(b.position());
    blockCur.setBlockFormat(bfmt);
    blockCur.setBlockCharFormat(cleanChar);
    if (b == last) {
      break;
    }
  }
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

void RichTextFormatOps::toggleList(VTextEdit *p_textEdit, QTextListFormat::Style p_style) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  QTextCursor cursor = p_textEdit->textCursor();
  QTextList *currentList = cursor.currentList();

  cursor.beginEditBlock();
  if (currentList && currentList->format().style() == p_style) {
    // Remove touched blocks from the list.
    auto [first, last] = touchedBlocks(cursor);
    QTextCursor edit(p_textEdit->document());
    for (QTextBlock b = first; b.isValid(); b = b.next()) {
      if (auto *lst = b.textList()) {
        lst->remove(b);
      }
      QTextBlockFormat bfmt = b.blockFormat();
      bfmt.setIndent(0);
      edit.setPosition(b.position());
      edit.setBlockFormat(bfmt);
      if (b == last) {
        break;
      }
    }
  } else {
    QTextListFormat listFmt;
    if (currentList) {
      listFmt = currentList->format();
    } else {
      listFmt.setIndent(1);
    }
    listFmt.setStyle(p_style);
    cursor.createList(listFmt);
  }
  cursor.endEditBlock();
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

void RichTextFormatOps::toggleBlockquote(VTextEdit *p_textEdit) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  const QTextCursor cursor = p_textEdit->textCursor();
  auto [first, last] = touchedBlocks(cursor);
  const bool turnOff = first.blockFormat().boolProperty(c_richTextBlockquoteProperty);

  QTextCursor edit(p_textEdit->document());
  edit.beginEditBlock();
  for (QTextBlock b = first; b.isValid(); b = b.next()) {
    QTextBlockFormat bfmt = b.blockFormat();
    if (turnOff) {
      bfmt.clearProperty(c_richTextBlockquoteProperty);
      bfmt.setLeftMargin(0);
      bfmt.setRightMargin(0);
    } else {
      bfmt.setProperty(c_richTextBlockquoteProperty, true);
      bfmt.setLeftMargin(c_blockquoteMargin);
      bfmt.setRightMargin(c_blockquoteMargin);
    }
    edit.setPosition(b.position());
    edit.setBlockFormat(bfmt);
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
  cursor.insertBlock();
  cursor.endEditBlock();
  p_textEdit->setTextCursor(cursor);
}

void RichTextFormatOps::toggleCodeBlock(VTextEdit *p_textEdit, const QString &p_language) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return;
  }
  const QTextCursor origCursor = p_textEdit->textCursor();
  const int origAnchor = origCursor.anchor();
  const int origPos = origCursor.position();
  auto [first, last] = touchedBlocks(origCursor);
  const bool turnOff = first.blockFormat().boolProperty(c_richTextCodeBlockProperty);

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
      bfmt.clearProperty(QTextFormat::BackgroundBrush);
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
      bfmt.setNonBreakableLines(true);
      bfmt.setLeftMargin(c_codeBlockMargin);
      bfmt.setRightMargin(c_codeBlockMargin);
      bfmt.setTopMargin(0);
      bfmt.setBottomMargin(0);
      bfmt.setBackground(subtleCodeBackground(p_textEdit));
      cfmt.setFontFamilies(QStringList{monospaceFamily()});
      cfmt.setFontFixedPitch(true);
    }
    edit.setPosition(b.position());
    edit.setBlockFormat(bfmt);
    if (turnOff) {
      QTextCharFormat blockCf = b.charFormat();
      blockCf.clearProperty(QTextFormat::FontFamilies);
      blockCf.clearProperty(QTextFormat::FontFixedPitch);
      edit.setBlockCharFormat(blockCf);
      // Clear only code-block-owned font properties per fragment, preserving
      // bold/italic/color/link.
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
  edit.endEditBlock();

  QTextCursor restored(p_textEdit->document());
  restored.setPosition(origAnchor);
  restored.setPosition(origPos, QTextCursor::KeepAnchor);
  p_textEdit->setTextCursor(restored);
}

void RichTextFormatOps::setCodeBlockLanguage(VTextEdit *p_textEdit, const QString &p_language) {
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
    const QString firstLang =
        first.blockFormat().stringProperty(c_richTextCodeBlockLanguageProperty);
    while (first.previous().isValid() &&
           first.previous().blockFormat().boolProperty(c_richTextCodeBlockProperty) &&
           first.previous().blockFormat().stringProperty(c_richTextCodeBlockLanguageProperty) ==
               firstLang) {
      first = first.previous();
    }
  }

  QTextBlock last = selLast;
  if (last.blockFormat().boolProperty(c_richTextCodeBlockProperty)) {
    const QString lastLang = last.blockFormat().stringProperty(c_richTextCodeBlockLanguageProperty);
    while (last.next().isValid() &&
           last.next().blockFormat().boolProperty(c_richTextCodeBlockProperty) &&
           last.next().blockFormat().stringProperty(c_richTextCodeBlockLanguageProperty) ==
               lastLang) {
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
  edit.endEditBlock();
}

void RichTextFormatOps::insertOrUpdateLink(VTextEdit *p_textEdit, const QString &p_url,
                                           const QString &p_text) {
  if (!p_textEdit || p_textEdit->isReadOnly() || p_url.isEmpty()) {
    return;
  }
  QTextCursor cursor = p_textEdit->textCursor();
  // Merge ONLY link-owned properties so mixed bold/italic/etc. inside the selection survives.
  QTextCharFormat linkDelta;
  linkDelta.setAnchor(true);
  linkDelta.setAnchorHref(p_url);
  linkDelta.setForeground(linkColor(p_textEdit));
  linkDelta.setFontUnderline(true);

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

void RichTextFormatOps::removeLink(VTextEdit *p_textEdit) {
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

  cursor.beginEditBlock();
  QTextCharFormat fmt;
  fmt.setAnchor(false);
  fmt.setAnchorHref(QString());
  fmt.setFontUnderline(false);
  fmt.setForeground(QBrush());
  cursor.mergeCharFormat(fmt);
  cursor.endEditBlock();

  if (!hadSelection) {
    QTextCharFormat cur = p_textEdit->currentCharFormat();
    cur.setAnchor(false);
    cur.clearProperty(QTextFormat::AnchorHref);
    cur.setFontUnderline(false);
    cur.clearProperty(QTextFormat::ForegroundBrush);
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
  cursor.insertTable(p_rows, p_cols, fmt);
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

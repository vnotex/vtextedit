#include "editorindicatorsborder.h"

#include <vtextedit/vtextedit.h>
#include <vtextedit/vtexteditor.h>

#include <vtextedit/texteditutils.h>

#include "textfolding.h"

#include <QAbstractTextDocumentLayout>
#include <QMouseEvent>
#include <QScrollBar>
#include <QTextDocument>

using namespace vte;

EditorIndicatorsBorder::EditorIndicatorsBorder(VTextEditor *p_editor)
    : IndicatorsBorderInterface(), m_editor(p_editor), m_textEdit(m_editor->m_textEdit) {}

int EditorIndicatorsBorder::blockCount() const { return document()->blockCount(); }

QTextDocument *EditorIndicatorsBorder::document() const { return m_textEdit->document(); }

QTextBlock EditorIndicatorsBorder::firstVisibleBlock() const {
  return TextEditUtils::firstVisibleBlock(m_textEdit);
}

QTextBlock EditorIndicatorsBorder::findBlockByYPosition(int p_y) const {
  return TextEditUtils::findBlockByYPosition(document(), p_y);
}

QAbstractTextDocumentLayout *EditorIndicatorsBorder::documentLayout() const {
  return document()->documentLayout();
}

int EditorIndicatorsBorder::contentOffsetAtTop() const {
  return TextEditUtils::contentOffsetAtTop(m_textEdit);
}

QSize EditorIndicatorsBorder::viewportSize() const { return m_textEdit->viewport()->size(); }

QRectF EditorIndicatorsBorder::blockBoundingRect(const QTextBlock &p_block) const {
  return documentLayout()->blockBoundingRect(p_block);
}

int EditorIndicatorsBorder::cursorBlockNumber() const {
  return m_textEdit->textCursor().block().blockNumber();
}

QTextBlock EditorIndicatorsBorder::cursorBlock() const { return m_textEdit->textCursor().block(); }

bool EditorIndicatorsBorder::hasInvisibleBlocks() const {
  return m_editor->m_folding->hasFoldedFolding();
}

TextFolding &EditorIndicatorsBorder::textFolding() const { return *(m_editor->m_folding); }

QWidget *EditorIndicatorsBorder::viewWidget() const { return m_textEdit; }

void EditorIndicatorsBorder::forwardWheelEvent(QWheelEvent *p_event) {
  return m_textEdit->wheelEvent(p_event);
}

void EditorIndicatorsBorder::forwardMouseEvent(QMouseEvent *p_event) {
  switch (p_event->type()) {
  case QEvent::MouseButtonPress:
    m_textEdit->mousePressEvent(p_event);
    break;

  case QEvent::MouseButtonRelease:
    m_textEdit->mouseReleaseEvent(p_event);
    break;

  default:
    break;
  }
}

QSharedPointer<TextBlockRange>
EditorIndicatorsBorder::fetchSyntaxFoldingRangeStartingOnBlock(int p_blockNumber) {
  return m_editor->fetchSyntaxFoldingRangeStartingOnBlock(p_blockNumber);
}

void EditorIndicatorsBorder::setFocus() { m_textEdit->setFocus(); }

int EditorIndicatorsBorder::selectionAnchorBlockNumber() const {
  const auto cursor = m_textEdit->textCursor();
  if (m_lastLineSelectionAnchorBlock >= 0 &&
      m_lastLineSelectionAnchorBlock < document()->blockCount() &&
      cursor.anchor() == m_lastLineSelectionCursorAnchor &&
      cursor.position() == m_lastLineSelectionCursorPosition) {
    return m_lastLineSelectionAnchorBlock;
  }

  const auto anchorBlock = document()->findBlock(cursor.anchor());
  if (!anchorBlock.isValid()) {
    return cursor.blockNumber();
  }

  if (cursor.hasSelection() && cursor.anchor() > cursor.position() &&
      anchorBlock.position() == cursor.anchor() && anchorBlock.previous().isValid() &&
      (anchorBlock.next().isValid() || anchorBlock.length() > 1)) {
    return anchorBlock.blockNumber() - 1;
  }

  return anchorBlock.blockNumber();
}

bool EditorIndicatorsBorder::selectLines(int p_anchorBlockNumber, int p_endBlockNumber,
                                         bool p_ensureVisible) {
  auto *doc = document();
  const int count = doc->blockCount();
  if (count <= 0) {
    return false;
  }

  const int anchorBlockNum = qBound(0, p_anchorBlockNumber, count - 1);
  const int endBlockNum = qBound(0, p_endBlockNumber, count - 1);
  const int minBlockNum = qMin(anchorBlockNum, endBlockNum);
  const int maxBlockNum = qMax(anchorBlockNum, endBlockNum);

  // Unfold any folded ranges overlapping the selected blocks before selecting.
  const bool unfolded = textFolding().unfoldRangesIntersecting(minBlockNum, maxBlockNum);

  const auto anchorBlock = doc->findBlockByNumber(anchorBlockNum);
  const auto endBlock = doc->findBlockByNumber(endBlockNum);
  if (!anchorBlock.isValid() || !endBlock.isValid()) {
    return unfolded;
  }

  auto lineEndPosition = [](const QTextBlock &p_block) -> int {
    const auto nextBlock = p_block.next();
    if (nextBlock.isValid()) {
      return nextBlock.position();
    }
    return p_block.position() + p_block.length() - 1;
  };

  QTextCursor cursor = m_textEdit->textCursor();
  if (anchorBlockNum <= endBlockNum) {
    cursor.setPosition(anchorBlock.position(), QTextCursor::MoveAnchor);
    cursor.setPosition(lineEndPosition(endBlock), QTextCursor::KeepAnchor);
  } else {
    cursor.setPosition(lineEndPosition(anchorBlock), QTextCursor::MoveAnchor);
    cursor.setPosition(endBlock.position(), QTextCursor::KeepAnchor);
  }

  auto *hbar = m_textEdit->horizontalScrollBar();
  const int savedHValue = hbar ? hbar->value() : 0;
  auto *vbar = m_textEdit->verticalScrollBar();
  const int savedVValue = vbar ? vbar->value() : 0;

  m_textEdit->setTextCursorWithoutProjection(cursor);
  if (p_ensureVisible) {
    m_textEdit->ensureCursorVisible();
  }

  if (hbar) {
    hbar->setValue(savedHValue);
  }
  if (!p_ensureVisible && vbar) {
    vbar->setValue(savedVValue);
  }
  const auto installed = m_textEdit->textCursor();
  m_lastLineSelectionAnchorBlock = anchorBlockNum;
  m_lastLineSelectionCursorAnchor = installed.anchor();
  m_lastLineSelectionCursorPosition = installed.position();

  return unfolded;
}

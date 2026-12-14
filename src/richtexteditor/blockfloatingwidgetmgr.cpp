#include "blockfloatingwidgetmgr.h"

#include "richtextproperties.h"
#include <vtextedit/textblockdata.h>
#include <vtextedit/theme.h>
#include <vtextedit/vtextedit.h>

#include <QAbstractTextDocumentLayout>
#include <QScrollBar>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextTable>
#include <QTextTableCell>

using namespace vte;

namespace {
QSize effectiveWidgetSize(const QWidget *p_widget, int p_maxWidth) {
  QSize sz = p_widget->sizeHint();
  if (!sz.isValid() || sz.width() <= 0 || sz.height() <= 0) {
    sz = p_widget->size();
  }
  if (!sz.isValid() || sz.width() <= 0 || sz.height() <= 0) {
    sz = p_widget->minimumSizeHint();
  }
  if (!sz.isValid() || sz.width() <= 0 || sz.height() <= 0) {
    sz = p_widget->minimumSize();
  }
  if (sz.width() <= 0 || sz.height() <= 0) {
    return QSize();
  }
  if (p_widget->minimumWidth() > 0) {
    sz.setWidth(qMax(sz.width(), p_widget->minimumWidth()));
  }
  if (p_widget->minimumHeight() > 0) {
    sz.setHeight(qMax(sz.height(), p_widget->minimumHeight()));
  }
  if (p_widget->maximumWidth() > 0 && p_widget->maximumWidth() < QWIDGETSIZE_MAX) {
    sz.setWidth(qMin(sz.width(), p_widget->maximumWidth()));
  }
  if (p_widget->maximumHeight() > 0 && p_widget->maximumHeight() < QWIDGETSIZE_MAX) {
    sz.setHeight(qMin(sz.height(), p_widget->maximumHeight()));
  }
  if (p_maxWidth > 0) {
    sz.setWidth(qMin(sz.width(), p_maxWidth));
  }
  return sz;
}
} // namespace

BlockFloatingWidgetMgr::BlockFloatingWidgetMgr(VTextEdit *p_textEdit, QObject *p_parent)
    : QObject(p_parent), m_textEdit(p_textEdit) {
  Q_ASSERT(m_textEdit);
  if (auto *vsb = m_textEdit->verticalScrollBar()) {
    connect(vsb, &QScrollBar::valueChanged, this, &BlockFloatingWidgetMgr::updatePositions);
  }
  if (auto *hsb = m_textEdit->horizontalScrollBar()) {
    connect(hsb, &QScrollBar::valueChanged, this, &BlockFloatingWidgetMgr::updatePositions);
  }
  connect(m_textEdit, &VTextEdit::resized, this, &BlockFloatingWidgetMgr::updatePositions);
  if (auto *doc = m_textEdit->document()) {
    connect(doc, &QTextDocument::contentsChanged, this, &BlockFloatingWidgetMgr::updatePositions);
    if (auto *layout = doc->documentLayout()) {
      connect(layout, &QAbstractTextDocumentLayout::documentSizeChanged, this,
              &BlockFloatingWidgetMgr::updatePositions);
    }
  }
}

BlockFloatingWidgetMgr::~BlockFloatingWidgetMgr() {
  for (int i = 0; i < MaxSlot; ++i) {
    clearSlot(static_cast<Slot>(i), false);
  }
}

void BlockFloatingWidgetMgr::setTheme(const Theme *p_theme) {
  m_theme = p_theme;
  updatePositions();
}

bool BlockFloatingWidgetMgr::isSameContainer(const QTextBlock &p_a, const QTextBlock &p_b) {
  if (!p_a.isValid() || !p_b.isValid()) {
    return false;
  }
  QTextCursor ca(p_a);
  QTextCursor cb(p_b);
  if (ca.currentFrame() != cb.currentFrame()) {
    return false;
  }
  if (QTextTable *t = ca.currentTable()) {
    const auto cellA = t->cellAt(ca);
    const auto cellB = t->cellAt(cb);
    return cellA.row() == cellB.row() && cellA.column() == cellB.column();
  }
  return true;
}

bool BlockFloatingWidgetMgr::isSameCodeGroup(const QTextBlock &p_a, const QTextBlock &p_b) {
  if (!isSameContainer(p_a, p_b)) {
    return false;
  }
  const auto fa = p_a.blockFormat();
  const auto fb = p_b.blockFormat();
  return fa.boolProperty(c_richTextCodeBlockProperty) &&
         fb.boolProperty(c_richTextCodeBlockProperty) &&
         fa.stringProperty(c_richTextCodeBlockLanguageProperty) ==
             fb.stringProperty(c_richTextCodeBlockLanguageProperty);
}

QRectF BlockFloatingWidgetMgr::codeGroupPaintedRect(const VTextEdit *p_textEdit,
                                                    const QTextBlock &p_block, const Theme *p_theme,
                                                    QTextBlock *p_outFirst, QTextBlock *p_outLast) {
  if (!p_textEdit || !p_block.isValid() ||
      !p_block.blockFormat().boolProperty(c_richTextCodeBlockProperty)) {
    return QRectF();
  }
  auto *doc = p_textEdit->document();
  auto *layout = doc ? doc->documentLayout() : nullptr;
  if (!layout) {
    return QRectF();
  }

  QTextBlock first = p_block;
  while (isSameCodeGroup(first.previous(), first)) {
    first = first.previous();
  }
  QTextBlock last = p_block;
  while (isSameCodeGroup(last, last.next())) {
    last = last.next();
  }
  if (p_outFirst) {
    *p_outFirst = first;
  }
  if (p_outLast) {
    *p_outLast = last;
  }

  const auto *hsb = p_textEdit->horizontalScrollBar();
  const qreal xOffset =
      hsb ? (p_textEdit->isRightToLeft() ? (hsb->maximum() - hsb->value()) : hsb->value()) : 0.0;
  const qreal yOffset =
      p_textEdit->verticalScrollBar() ? p_textEdit->verticalScrollBar()->value() : 0.0;

  qreal themePadT = 0.0, themePadB = 0.0, themePadL = 0.0, themePadR = 0.0;
  if (p_theme) {
    const auto &cbStyle = p_theme->richTextStyle(Theme::CodeBlock);
    if (cbStyle.m_hasPaddingTop) {
      themePadT = cbStyle.m_paddingTop;
    }
    if (cbStyle.m_hasPaddingBottom) {
      themePadB = cbStyle.m_paddingBottom;
    }
    if (cbStyle.m_hasPaddingLeft) {
      themePadL = cbStyle.m_paddingLeft;
    }
    if (cbStyle.m_hasPaddingRight) {
      themePadR = cbStyle.m_paddingRight;
    }
  }

  qreal minLeft = 0.0;
  qreal maxRight = 0.0;
  bool hasBox = false;
  QTextBlock firstVisible;
  QTextBlock lastVisible;
  for (QTextBlock cur = first; cur.isValid(); cur = cur.next()) {
    if (cur.isVisible()) {
      const QRectF cr = layout->blockBoundingRect(cur).translated(-xOffset, -yOffset);
      const QTextBlockFormat cf = cur.blockFormat();
      const qreal indentPx = cf.indent() * doc->indentWidth();
      const bool isRtl = (cur.textDirection() == Qt::RightToLeft);
      const qreal bLeft = cr.left() + cf.leftMargin() + (isRtl ? 0.0 : indentPx);
      const qreal bRight = bLeft + cr.width();
      const qreal bPadL = qMin(themePadL, qMax(0.0, cf.leftMargin()));
      const qreal bPadR = qMin(themePadR, qMax(0.0, cf.rightMargin()));
      if (!hasBox) {
        minLeft = bLeft - bPadL;
        maxRight = bRight + bPadR;
        firstVisible = cur;
        hasBox = true;
      } else {
        minLeft = qMin(minLeft, bLeft - bPadL);
        maxRight = qMax(maxRight, bRight + bPadR);
      }
      lastVisible = cur;
    }
    if (cur == last) {
      break;
    }
  }
  if (!hasBox) {
    return QRectF();
  }

  const QRectF firstRect = layout->blockBoundingRect(firstVisible).translated(-xOffset, -yOffset);
  const QRectF lastRect = layout->blockBoundingRect(lastVisible).translated(-xOffset, -yOffset);
  const QTextBlockFormat firstFmt = first.blockFormat();
  const QTextBlockFormat lastFmt = last.blockFormat();
  const bool hasPrev = isSameContainer(first.previous(), first);
  const qreal padT = qMin(themePadT, qMax(0.0, hasPrev ? firstFmt.topMargin() : firstRect.top()));
  const bool isCollapsed = (lastVisible != last);
  qreal availBottom = lastFmt.bottomMargin();
  if (isCollapsed) {
    const QTextBlock nextVis = last.next();
    if (nextVis.isValid() && isSameContainer(last, nextVis)) {
      const QRectF nextRect = layout->blockBoundingRect(nextVis).translated(-xOffset, -yOffset);
      availBottom = qMax(0.0, nextRect.top() - lastRect.bottom());
    }
  }
  const qreal padB = qMin(themePadB, qMax(0.0, availBottom));

  return QRectF(QPointF(minLeft, firstRect.top() - padT),
                QPointF(maxRight, lastRect.bottom() + padB));
}

void BlockFloatingWidgetMgr::setWidget(Slot p_slot, const QTextBlock &p_block, QWidget *p_widget,
                                       VRichTextEditor::BlockWidgetAnchor p_anchor,
                                       const QPoint &p_margin, bool p_useCodeGroupBounds) {
  Q_ASSERT(p_slot >= 0 && p_slot < MaxSlot);
  if (!m_textEdit || !p_widget || !p_block.isValid() ||
      p_block.document() != m_textEdit->document()) {
    clearSlot(p_slot, true);
    return;
  }

  auto &entry = m_slots[p_slot];
  if (entry.m_widget && entry.m_widget != p_widget) {
    entry.m_widget->hide();
  }
  if (entry.m_anchorId != 0) {
    clearAnchorIdOnBlock(entry.m_anchorId, entry.m_hintBlockNumber);
    entry.m_anchorId = 0;
    entry.m_hintBlockNumber = -1;
  }
  if (p_widget->parentWidget() != m_textEdit->viewport()) {
    p_widget->setParent(m_textEdit->viewport());
  }

  const quint64 id = m_nextAnchorId++;
  TextBlockData::get(p_block)->addFloatingAnchorId(id);

  entry.m_widget = p_widget;
  entry.m_anchorId = id;
  entry.m_hintBlockNumber = p_block.blockNumber();
  entry.m_anchor = p_anchor;
  entry.m_margin = p_margin;
  entry.m_useCodeGroupBounds = p_useCodeGroupBounds;

  updateSlotPosition(entry);
}

void BlockFloatingWidgetMgr::clearSlot(Slot p_slot, bool p_hideWidget) {
  Q_ASSERT(p_slot >= 0 && p_slot < MaxSlot);
  auto &entry = m_slots[p_slot];
  if (entry.m_anchorId != 0) {
    clearAnchorIdOnBlock(entry.m_anchorId, entry.m_hintBlockNumber);
    entry.m_anchorId = 0;
    entry.m_hintBlockNumber = -1;
  }
  if (entry.m_widget && p_hideWidget) {
    entry.m_widget->hide();
  }
  entry.m_widget.clear();
}

QWidget *BlockFloatingWidgetMgr::widget(Slot p_slot) const {
  Q_ASSERT(p_slot >= 0 && p_slot < MaxSlot);
  return m_slots[p_slot].m_widget.data();
}

QTextBlock BlockFloatingWidgetMgr::anchoredBlock(Slot p_slot) const {
  Q_ASSERT(p_slot >= 0 && p_slot < MaxSlot);
  const auto &entry = m_slots[p_slot];
  if (entry.m_anchorId == 0) {
    return QTextBlock();
  }
  return findBlockByAnchorId(entry.m_anchorId, entry.m_hintBlockNumber);
}

QTextBlock BlockFloatingWidgetMgr::findBlockByAnchorId(quint64 p_anchorId,
                                                       int p_hintBlockNumber) const {
  auto *doc = m_textEdit ? m_textEdit->document() : nullptr;
  if (!doc || p_anchorId == 0) {
    return QTextBlock();
  }

  auto hasId = [p_anchorId](const QTextBlock &p_b) {
    auto *data = static_cast<TextBlockData *>(p_b.userData());
    return data && data->hasFloatingAnchorId(p_anchorId);
  };

  if (p_hintBlockNumber >= 0 && p_hintBlockNumber < doc->blockCount()) {
    const QTextBlock hint = doc->findBlockByNumber(p_hintBlockNumber);
    if (hint.isValid() && hasId(hint)) {
      return hint;
    }
  }

  for (QTextBlock b = doc->firstBlock(); b.isValid(); b = b.next()) {
    if (hasId(b)) {
      return b;
    }
  }
  return QTextBlock();
}

void BlockFloatingWidgetMgr::clearAnchorIdOnBlock(quint64 p_anchorId, int p_hintBlockNumber) const {
  const QTextBlock b = findBlockByAnchorId(p_anchorId, p_hintBlockNumber);
  if (b.isValid()) {
    auto *data = static_cast<TextBlockData *>(b.userData());
    if (data) {
      data->removeFloatingAnchorId(p_anchorId);
    }
  }
}

void BlockFloatingWidgetMgr::updatePositions() {
  for (int i = 0; i < MaxSlot; ++i) {
    updateSlotPosition(m_slots[i]);
  }
}

void BlockFloatingWidgetMgr::updateSlotPosition(SlotEntry &p_entry) {
  if (!p_entry.m_widget) {
    if (p_entry.m_anchorId != 0) {
      clearAnchorIdOnBlock(p_entry.m_anchorId, p_entry.m_hintBlockNumber);
      p_entry.m_anchorId = 0;
      p_entry.m_hintBlockNumber = -1;
    }
    return;
  }

  const QTextBlock block = findBlockByAnchorId(p_entry.m_anchorId, p_entry.m_hintBlockNumber);
  if (!block.isValid()) {
    // Anchored block was deleted (or document reset via setHtml()): invalidate cleanly.
    p_entry.m_anchorId = 0;
    p_entry.m_hintBlockNumber = -1;
    p_entry.m_widget->hide();
    p_entry.m_widget.clear();
    return;
  }
  p_entry.m_hintBlockNumber = block.blockNumber();

  auto *doc = m_textEdit->document();
  auto *layout = doc ? doc->documentLayout() : nullptr;
  QWidget *vp = m_textEdit->viewport();
  if (!layout || !vp) {
    p_entry.m_widget->hide();
    return;
  }

  QRectF targetRect;
  if (p_entry.m_useCodeGroupBounds &&
      block.blockFormat().boolProperty(c_richTextCodeBlockProperty)) {
    targetRect = codeGroupPaintedRect(m_textEdit, block, m_theme);
  } else {
    const qreal xOffset =
        m_textEdit->horizontalScrollBar() ? m_textEdit->horizontalScrollBar()->value() : 0.0;
    const qreal yOffset =
        m_textEdit->verticalScrollBar() ? m_textEdit->verticalScrollBar()->value() : 0.0;
    const QRectF br = layout->blockBoundingRect(block).translated(-xOffset, -yOffset);
    const QTextBlockFormat bf = block.blockFormat();
    const qreal indentPx = bf.indent() * doc->indentWidth();
    const bool isRtl = (block.textDirection() == Qt::RightToLeft);
    const qreal bLeft = br.left() + bf.leftMargin() + (isRtl ? 0.0 : indentPx);
    targetRect = QRectF(QPointF(bLeft, br.top()), QPointF(bLeft + br.width(), br.bottom()));
  }

  const QRect vpRect = vp->rect();
  if (targetRect.isEmpty() || !targetRect.intersects(QRectF(vpRect))) {
    p_entry.m_widget->hide();
    return;
  }

  const QSize sz = effectiveWidgetSize(p_entry.m_widget, qMax(1, vpRect.width()));
  if (!sz.isValid() || sz.width() <= 0 || sz.height() <= 0) {
    p_entry.m_widget->hide();
    return;
  }

  int x = qRound(targetRect.right()) - sz.width() - p_entry.m_margin.x();
  int y = 0;
  switch (p_entry.m_anchor) {
  case VRichTextEditor::BlockWidgetAnchor::TopRight:
    y = qRound(targetRect.top()) + p_entry.m_margin.y();
    break;
  case VRichTextEditor::BlockWidgetAnchor::BottomRight:
    y = qRound(targetRect.bottom()) - sz.height() - p_entry.m_margin.y();
    break;
  case VRichTextEditor::BlockWidgetAnchor::AboveRight:
  case VRichTextEditor::BlockWidgetAnchor::BelowRight: {
    const int yAbove = qRound(targetRect.top()) - sz.height() - p_entry.m_margin.y();
    const int yBelow = qRound(targetRect.bottom()) + p_entry.m_margin.y();
    const bool aboveFits =
        (yAbove >= vpRect.top()) && (yAbove + sz.height() - 1 <= vpRect.bottom());
    const bool belowFits =
        (yBelow >= vpRect.top()) && (yBelow + sz.height() - 1 <= vpRect.bottom());
    if (p_entry.m_anchor == VRichTextEditor::BlockWidgetAnchor::AboveRight) {
      if (aboveFits) {
        y = yAbove;
      } else if (belowFits) {
        y = yBelow;
      } else {
        // Never fall back inside the block and cover its contents; retain the
        // anchor so scrolling into view shows the widget again automatically.
        p_entry.m_widget->hide();
        return;
      }
    } else {
      if (belowFits) {
        y = yBelow;
      } else if (aboveFits) {
        y = yAbove;
      } else {
        p_entry.m_widget->hide();
        return;
      }
    }
    break;
  }
  }

  // Clamp horizontally so the widget stays accessible within the viewport.
  x = qBound(vpRect.left(), x, qMax(vpRect.left(), vpRect.right() - sz.width() + 1));

  const QRect widgetRect(QPoint(x, y), sz);
  if (!widgetRect.intersects(vpRect)) {
    p_entry.m_widget->hide();
    return;
  }
  p_entry.m_widget->setGeometry(widgetRect);
  if (!p_entry.m_widget->isVisible()) {
    p_entry.m_widget->show();
  }
  p_entry.m_widget->raise();
}

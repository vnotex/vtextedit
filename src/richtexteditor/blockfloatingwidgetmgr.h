#ifndef BLOCKFLOATINGWIDGETMGR_H
#define BLOCKFLOATINGWIDGETMGR_H

#include <QObject>
#include <QPoint>
#include <QPointer>
#include <QRectF>
#include <QTextBlock>
#include <QVector>
#include <QWidget>

#include <vtextedit/vrichtexteditor.h>

class QTextDocument;

namespace vte {
class Theme;
class VTextEdit;

// Manages floating child widgets parented to VTextEdit::viewport() and anchored
// to a specific QTextBlock (or its surrounding code-block group box, including
// Theme::CodeBlock padding) at TopRight, BottomRight, AboveRight, or BelowRight.
//
// Deletion-aware anchor tracking:
//   Each anchored block is tagged with a unique non-zero anchor ID on its
//   document-owned TextBlockData (attached via QTextBlock::setUserData()).
//   When Qt deletes the block (including empty-block deletion, paragraph
//   separator removal, or setHtml() document replacement), Qt destroys its
//   TextBlockData automatically. If the block is split, the original block
//   retains the TextBlockData and anchor ID; if the block is merged into its
//   predecessor, the merged block's TextBlockData is destroyed and the slot
//   invalidates cleanly instead of silently attaching to a surviving block.
class BlockFloatingWidgetMgr : public QObject {
  Q_OBJECT
public:
  enum Slot { CodeBlockSelectorSlot = 0, HostWidgetSlot = 1, MaxSlot };

  explicit BlockFloatingWidgetMgr(VTextEdit *p_textEdit, QObject *p_parent = nullptr);

  ~BlockFloatingWidgetMgr() Q_DECL_OVERRIDE;

  void setTheme(const Theme *p_theme);

  // Anchor @p_widget to @p_block in @p_slot. Reparents @p_widget to
  // m_textEdit->viewport(). Passing nullptr or an invalid block clears @p_slot.
  void setWidget(Slot p_slot, const QTextBlock &p_block, QWidget *p_widget,
                 VRichTextEditor::BlockWidgetAnchor p_anchor, const QPoint &p_margin,
                 bool p_useCodeGroupBounds = false);

  void clearSlot(Slot p_slot, bool p_hideWidget = true);

  QWidget *widget(Slot p_slot) const;

  // Resolve the currently anchored live block for @p_slot, or an invalid
  // QTextBlock if the anchored block was deleted or the slot is empty.
  QTextBlock anchoredBlock(Slot p_slot) const;

  // Recompute and apply geometry for all active slots.
  void updatePositions();

  // Compute the painted viewport-coordinate bounding box of the contiguous
  // same-language, same-container code-block group containing @p_block,
  // expanded by the theme's clamped padding strips.
  static QRectF codeGroupPaintedRect(const VTextEdit *p_textEdit, const QTextBlock &p_block,
                                     const Theme *p_theme, QTextBlock *p_outFirst = nullptr,
                                     QTextBlock *p_outLast = nullptr);

  // Check whether two blocks belong to the same frame and table cell.
  static bool isSameContainer(const QTextBlock &p_a, const QTextBlock &p_b);

  // Check whether two blocks belong to the same contiguous same-language,
  // same-container code-block group.
  static bool isSameCodeGroup(const QTextBlock &p_a, const QTextBlock &p_b);

private:
  struct SlotEntry {
    QPointer<QWidget> m_widget;
    quint64 m_anchorId = 0;
    int m_hintBlockNumber = -1;
    VRichTextEditor::BlockWidgetAnchor m_anchor = VRichTextEditor::BlockWidgetAnchor::TopRight;
    QPoint m_margin;
    bool m_useCodeGroupBounds = false;
  };

  void updateSlotPosition(SlotEntry &p_entry);
  QTextBlock findBlockByAnchorId(quint64 p_anchorId, int p_hintBlockNumber) const;
  void clearAnchorIdOnBlock(quint64 p_anchorId, int p_hintBlockNumber) const;

  QPointer<VTextEdit> m_textEdit;
  const Theme *m_theme = nullptr;

  quint64 m_nextAnchorId = 1;
  SlotEntry m_slots[MaxSlot];
};
} // namespace vte

#endif // BLOCKFLOATINGWIDGETMGR_H

#ifndef VTEXTEDIT_VTEXTEDIT_H
#define VTEXTEDIT_VTEXTEDIT_H

#include "vtextedit_export.h"

#include <QElapsedTimer>
#include <QList>
#include <QPair>
#include <QRegularExpression>
#include <QScopedPointer>
#include <QTextCursor>
#include <QTextEdit>
#include <QVector>

#include <functional>
#include <vtextedit/global.h>

class QTimer;
class QMenu;

namespace vte {
class AbstractInputMode;

// Use getSelections() to get current selection and selectedText() to
// get selected text. QTextCursor may not reflect the real selection if it
// is overridden.
class VTEXTEDIT_EXPORT VTextEdit : public QTextEdit {
  Q_OBJECT
public:
  enum class BlockInsertion { Split, Above, Below };

  class Selection {
  public:
    Selection() = default;

    Selection(int p_start, int p_end)
        : m_start(qMin(p_start, p_end)), m_end(qMax(p_start, p_end)) {}

    bool isValid() const { return m_start >= 0 && m_start < m_end; }

    int start() const { return m_start; }

    int end() const { return m_end; }

    void clear() { m_start = m_end = 0; }

    bool operator==(const Selection &p_other) const {
      return p_other.m_start == m_start && p_other.m_end == m_end;
    }

  private:
    int m_start = 0;
    int m_end = 0;
  };

  class Selections {
  public:
    friend class VTextEdit;

    const Selection &getSelection() const {
      if (m_overriddenSelection.isValid()) {
        return m_overriddenSelection;
      } else {
        return m_selection;
      }
    }

    const Selection &getOverriddenSelection() const { return m_overriddenSelection; }

    const QVector<Selection> &getAdditionalSelections() const { return m_additionalSelections; }

  private:
    // Main selection.
    Selection m_selection;

    // Overridden main selection.
    Selection m_overriddenSelection;

    // For block mode selection.
    // Sorted by start().
    QVector<Selection> m_additionalSelections;
  };

  explicit VTextEdit(QWidget *p_parent = nullptr);

  void setDocument(QTextDocument *p_document);
  quint64 getContentsSeq() const;

  // Must be public.
  void wheelEvent(QWheelEvent *p_event) Q_DECL_OVERRIDE;

  // Must be public.
  void mousePressEvent(QMouseEvent *p_event) Q_DECL_OVERRIDE;

  // Must be public.
  void mouseReleaseEvent(QMouseEvent *p_event) Q_DECL_OVERRIDE;

  // @p_end, -1 indicates the end of doc.
  QList<QTextCursor> findAllText(const QString &p_text, FindFlags p_flags, int p_start = 0,
                                 int p_end = -1,
                                 QList<QRegularExpressionMatch> *p_regExpMatches = nullptr);

  // Will search and wrap.
  QTextCursor findText(const QString &p_text, FindFlags p_flags, int p_start = 0);

  // Half-open document offsets, in search order (ascending, non-overlapping).
  // The current match can precede the full result list; {-1, -1} means none.
  void setViSearchMatches(QPair<int, int> p_current, QList<QPair<int, int>> p_matches);

  void setInputMode(const QSharedPointer<AbstractInputMode> &p_mode);
  QSharedPointer<AbstractInputMode> getInputMode() const;

  void setDrawCursorAsBlock(bool p_enabled, bool p_half);

  // When enabled, defer to Qt's native cursor and the user's blink preference.
  void setCursorBlinkingEnabled(bool p_enabled);

  void repaintBlock(const QTextBlock &p_block);

  const Selections &getSelections() const;

  const Selection &getSelection() const;

  bool hasSelection() const;

  // Get selected text by main selection.
  QString selectedText() const;

  void removeSelectedText();
  void cut();

  QMenu *createStandardContextMenu();
  QMenu *createStandardContextMenu(const QPoint &p_position);

  // Disabled by default; enabling does not immediately normalize the cursor.
  void setCursorProjectionEnabled(bool p_enabled);
  bool isCursorProjectionEnabled() const;

  // Optional synchronous source-coordinate projection. False leaves native handling in charge.
  bool moveCursorInProjection(QTextCursor &p_cursor, QTextCursor::MoveOperation p_operation,
                              QTextCursor::MoveMode p_mode = QTextCursor::MoveAnchor,
                              int p_count = 1);
  bool replaceTextInProjection(QTextCursor &p_cursor, const QString &p_text);
  bool expandSelectionInProjection(int &p_start, int &p_end) const;
  // Prefer inside only after navigation; source edits and explicit formatting
  // actions preserve their chosen side of a collapsed boundary.
  void normalizeCursorInProjection(bool p_preferInside = false);
  // Install @p_cursor verbatim without triggering cursor-projection normalization.
  void setTextCursorWithoutProjection(const QTextCursor &p_cursor);

  // Insert a block above or below the cursor block, preserving its text and
  // ignoring any selection. Split is not accepted. Returns false if read-only.
  // @p_autoIndent enables synchronous completion and fallback indentation.
  bool openLine(BlockInsertion p_placement, bool p_autoIndent = true);

  void setOverriddenSelection(int p_start, int p_end);

  void clearOverriddenSelection();

  // [p_start, p_end).
  QString getTextByRange(int p_start, int p_end) const;

  void updateCursorWidth();

  // Override.
  void setCursorWidth(int p_width);

  // Override to align placeholder text with the first document block.
  void setPlaceholderText(const QString &p_text);
  QString placeholderText() const;

  void checkCenterCursor();

  // Override to skip scrolling the editor to its own caret while focus is
  // inside an embedded viewport preview widget.
  void ensureCursorVisible();

  // Whether the application focus is inside a widget embedded into the
  // viewport (an in-place preview widget is the only such child). When it is,
  // the editor's own caret is not what the user is working on, so automatic
  // scroll-to-caret has to be skipped: an in-place edit rewrites the document
  // and would otherwise drag the viewport to the editor's caret, away from the
  // widget being typed in.
  bool isViewportWidgetFocused() const;

  void setCenterCursor(CenterCursor p_centerCursor);

  void setMaxContentWidth(int p_width);
  int maxContentWidth() const;

  void setExpandTab(bool p_enable);

  bool isTabExpanded() const;

  void setAutoBracketsEnabled(bool p_enable);

  bool isAutoBracketsEnabled() const { return m_autoBracketsEnabled; }

  void setTabStopWidthInSpaces(int p_spaces);

  int getTabStopWidthInSpaces() const;

  void setSpaceWidth(qreal p_width);

  void insertFromMimeDataOfBase(const QMimeData *p_source);

  QVariant inputMethodQuery(Qt::InputMethodQuery p_query) const Q_DECL_OVERRIDE;

  void setInputMethodEnabled(bool p_enabled);

  void setLeaderKeyToSkip(int p_key, Qt::KeyboardModifiers p_modifiers);

  static void forceInputMethodDisabled(bool p_force);

  // Optional overlay paint hook invoked after QTextEdit::paintEvent() and before
  // placeholder text (used e.g. by VRichTextEditor to paint code-block padding
  // strips above native frame/cell backgrounds without disturbing text/selection).
  void setAfterPaintCallback(std::function<void(QPainter &, const QRect &)> p_callback);

signals:
  void cursorLineChanged();

  void cursorWidthChanged();

  void resized();

  void documentAboutToChange();

  void contentsChanged();

  void mouseReleased(QMouseEvent *p_event);

  // Emit when canInsertFromMimeData() is called.
  // @p_allowed: whether we can insert @p_source.
  // @p_handled: whether it is handled.
  void canInsertFromMimeDataRequested(const QMimeData *p_source, bool *p_handled, bool *p_allowed);

  // Emit when insertFromMimeData() is called.
  // @p_handled: whether it is handled.
  void insertFromMimeDataRequested(const QMimeData *p_source, bool *p_handled);

  // Emit when createMimeDataFromSelection() is called.
  // Listeners can augment @p_source with additional MIME data via setData().
  void createMimeDataFromSelectionRequested(QMimeData *p_source);

  // Emit when contextMenuEvent() is called.
  // @p_handled: whether it is handled.
  // @p_menu: the menu to show if handled.
  void contextMenuEventRequested(QContextMenuEvent *p_event, bool *p_handled,
                                 QScopedPointer<QMenu> *p_menu);

  // Emitted before openLine() moves the cursor or mutates text, if auto-indent
  // is enabled. Handlers must run synchronously and set @p_handled after owning
  // the complete insertion and cursor placement, suppressing the fallback.
  void openLineRequested(BlockInsertion p_placement, bool *p_handled);

  // Request handlers must run synchronously. Unhandled requests must leave the cursor unchanged.
  void cursorMoveRequested(QTextCursor *p_cursor, QTextCursor::MoveOperation p_operation,
                           QTextCursor::MoveMode p_mode, int p_count, bool *p_handled);
  void textReplacementRequested(QTextCursor *p_cursor, const QString &p_text, bool *p_handled);
  void cursorNormalizationRequested(QTextCursor *p_cursor, bool p_onCharacter, bool p_preferInside);
  void selectionExpansionRequested(int *p_start, int *p_end);

  void preKeyReturn(int p_modifiers, bool *p_changed, bool *p_handled);

  void postKeyReturn(int p_modifiers);

  void preKeyTab(int p_modifiers, bool *p_handled);

  void preKeyBacktab(int p_modifiers, bool *p_handled);

protected:
  void resizeEvent(QResizeEvent *p_event) Q_DECL_OVERRIDE;

  void paintEvent(QPaintEvent *p_event) Q_DECL_OVERRIDE;

  void scrollContentsBy(int p_dx, int p_dy) Q_DECL_OVERRIDE;

  void keyPressEvent(QKeyEvent *p_event) Q_DECL_OVERRIDE;

  void keyReleaseEvent(QKeyEvent *p_event) Q_DECL_OVERRIDE;

  bool eventFilter(QObject *p_obj, QEvent *p_event) Q_DECL_OVERRIDE;

  bool canInsertFromMimeData(const QMimeData *p_source) const Q_DECL_OVERRIDE;

  void insertFromMimeData(const QMimeData *p_source) Q_DECL_OVERRIDE;

  QMimeData *createMimeDataFromSelection() const Q_DECL_OVERRIDE;

  void contextMenuEvent(QContextMenuEvent *p_event) Q_DECL_OVERRIDE;

private slots:
  void handleCursorPositionChange();

  void updateCursorWidthToNextChar();

  // Handle key press that input mode does not handle.
  virtual void handleDefaultKeyPress(QKeyEvent *p_event);

private slots:
  void handleControlVisibilityRequest(const QRectF &p_rect);

private:
  enum class DrawCursorAsBlock { None, Half, Full };

  void paintViSearchMatches(const QRect &p_clip);

  void updateSteadyCursor();

  struct Key {
    // keyReleaseEvent count for this key after pressed.
    int GetKeyReleaseCount() const;

    int m_key = 0;

    Qt::KeyboardModifiers m_modifiers = Qt::NoModifier;
  };

  QString getSelectedText(const Selection &p_selection) const;

  // Return true if the event is handled.
  bool handleKeyTab(QKeyEvent *p_event);

  // Return true if the event is handled.
  bool handleKeyBacktab(QKeyEvent *p_event);

  // Insert a closing bracket after an opening bracket if needed.
  bool handleOpeningBracket(const QChar &p_open, const QChar &p_close);

  // Skip a closing bracket if needed.
  bool handleClosingBracket(const QChar &p_open, const QChar &p_close);

  bool handleBracketRemoval();

  struct CursorNavigationState {
    int m_sourceRevision = 0;
    int m_position = 0;
    int m_anchor = 0;
    EditorMode m_mode = EditorMode::NormalModeInsert;
    int m_preparedPosition = -1;
    int m_preparedAnchor = -1;
    EditorMode m_preparedMode = EditorMode::NormalModeInsert;
    bool m_installPending = false;
  };

  CursorNavigationState cursorNavigationState() const;
  void finishCursorNavigation(const CursorNavigationState &p_before);
  void normalizeTemporaryCursorInProjection(QTextCursor &p_cursor, bool p_preferInside);

  bool handleKeyInProjection(QKeyEvent *p_event);

  bool handleKeyReturn(QKeyEvent *p_event);

  bool isInputMethodEnabled() const;

  static void resetInputMethod();

  static QChar matchingClosingBracket(const QChar &p_open);

  void updateContentWidthMargins();
  void installVisibilityRequestFilter();

  int m_cursorLine = -1;

  // Input mode.
  QSharedPointer<AbstractInputMode> m_inputMode;

  // Whether draw cursor as block instead of a thin line.
  // QPlaintTextEdit will draw cursor as block in overwrite mode, while
  // QTextEdit will not.
  // Here we will set the cursor width to the width of next char to appear
  // as a block cursor.
  DrawCursorAsBlock m_drawCursorAsBlock = DrawCursorAsBlock::None;

  // A negative width delegates painting to QTextEdit.
  int m_steadyCursorWidth = -1;
  QRect m_steadyCursorRect;

  // Managed by QObject.
  QTimer *m_updateCursorWidthTimer = nullptr;

  VTextEdit::Selections m_selections;

  // To calculate the interval after last cursor position change.
  QElapsedTimer m_cursorPositionChangeTime;

  const int c_updateCursorWidthTimerInterval = 50;

  CenterCursor m_centerCursor = CenterCursor::NeverCenter;

  // Whether expand Tab into spaces.
  bool m_expandTab = true;

  // Translate Tab into spaces.
  int m_tabStopWidthInSpaces = 4;

  // Font point size of the width of space char.
  qreal m_spaceWidth = 0;

  // The document revision that has changes to the contents.
  int m_lastDocumentRevisionWithChanges = 0;
  bool m_hasPendingContentChange = false;

  // Whether enable input method.
  bool m_inputMethodEnabled = true;

  bool m_autoBracketsEnabled = true;

  bool m_selectionChangedByOverride = false;

  bool m_cursorProjectionEnabled = false;

  int m_projectionProtectedRevision = -1;

  int m_projectionProtectedAnchor = -1;

  int m_projectionProtectedPosition = -1;

  bool m_normalizingCursor = false;

  // Points only to the current key-event frame and is restored after nested events.
  CursorNavigationState *m_cursorNavigationState = nullptr;

  // Leader key to skip input method.
  // Like key sequence `Ctrl+G, E`, `Ctrl+G` will trigger ShortcutOverride event
  // but `E` will be swallowed by input method, which stops the triggering of
  // the whole key sequence. We will disable the input method after `Ctrl+G` is
  // pressed to handle this case trickily.
  Key m_leaderKeyToSkip;

  bool m_inputMethodDisabledAfterLeaderKey = false;

  // keyReleaseEvent count needed to release the leader key.
  int m_leaderKeyReleaseCount = 0;

  // Maximum content width in pixels. 0 = disabled.
  int m_maxContentWidth = 0;

  QString m_placeholderText;

  QPair<int, int> m_viCurrentMatch{-1, -1};
  QList<QPair<int, int>> m_viSearchMatches;

  std::function<void(QPainter &, const QRect &)> m_afterPaintCallback;

  static bool s_forceInputMethodDisabled;
};

} // namespace vte
#endif

#ifndef VTE_TABLEPREVIEWSHEET_H
#define VTE_TABLEPREVIEWSHEET_H

#include "tablepreviewdocument.h"
#include <vtextedit/previewwidget.h>
#include <vtextedit/vtextedit.h>

#include <QPointer>
#include <functional>

class QMenu;
class QDialog;
class QTimer;

namespace vte {
class InputModeStatusWidget;
class TablePreviewInputMode;

// Why a sheet is handing the caret back to the editor, and where the caret
// should land when it gets there.
//
// The destination is deliberately not a document position: a sheet only knows
// the snapshot coordinates of its own source, and those go stale on any
// unrelated edit. Only the host holds a live anchor, so it resolves the
// position at delivery time.
enum class FocusEscapeDirection {
  // The editor takes the focus back and the caret stays where it was.
  // Hosts that support cancellation use this in non-Vi modes. In Vi mode
  // Escape always belongs to the input mode.
  Keep,

  // Up out of the first row. The source is rendered above the sheet
  // (PreviewPlacement::BlockAfterSource), so "up" is the end of the source.
  Up,

  // Down out of the last row, i.e. just past the source's own line.
  Down
};

// The text edit the sheet is rendered and edited in.
//
// One caret roams every cell, and wrapping plus height-for-width come from
// TextDocumentLayout in table mode. It never scrolls internally: both bars are
// off, the sheet renders at its full natural height and every wheel movement
// belongs to the editor underneath.
//
// The base is VTextEdit, not QTextEdit, and that is the whole reason the three
// input modes can run in here at all: an AbstractInputMode is installed
// through VTextEdit::setInputMode() and consulted from VTextEdit's own
// keyPressEvent(), and Qt delivers a key event to the FOCUS WIDGET -- being a
// child of the editor's viewport routes nothing through the editor's mode. The
// same inheritance is what answers Qt::ImEnabled from the sheet's own mode, so
// input-method enablement inside a previewed table matches the editor outside
// it.
//
// VTextEdit was written for a plain, whole-document text editor, so several of
// the facilities it brings are either neutral here or actively hostile. The
// classification, in full:
//
//  - USED. The input mode plumbing (setInputMode(), the mode consultation in
//    keyPressEvent(), the ShortcutOverride steal path in its self-installed
//    event filter), inputMethodQuery(Qt::ImEnabled)/setInputMethodEnabled(),
//    the overridden-selection bookkeeping Vi's visual modes drive and the
//    Vi-inclusive createMimeDataFromSelection() built on it, mouseReleased()
//    (which katevi connects to), and the block-caret width timers behind
//    setDrawCursorAsBlock().
//  - NEUTRAL. The custom ScrollBar (both bars are permanently off here), the
//    content-width margins (m_maxContentWidth stays 0, so
//    updateContentWidthMargins() only ever resets the margins to zero),
//    checkCenterCursor() (CenterCursor::NeverCenter is the default and is left
//    alone), the cursor-line tracking (one signal nothing in this file
//    listens to), and resized().
//  - CONFIGURABLE. Auto brackets default to off in the constructor; hosts sync
//    it from the owning VTextEdit's auto-brackets setting.
//  - UNREACHABLE BY CONSTRUCTION. VTextEdit's Tab/Backtab indentation and its
//    Return auto-indent live in handleDefaultKeyPress(), which is only reached
//    for keys keyPressEvent() below has already let through -- and those four
//    keys never are.
//  - HIDDEN. removeSelectedText(), insertFromMimeDataOfBase() and
//    setOverriddenSelection() are newly inherited mutation bypasses; see the
//    refusals further down.
class TablePreviewSheet : public VTextEdit {
  Q_OBJECT
  friend class InteractivePreviewHost;
  friend class AsciiDocPreview;
  friend class TablePreviewInputMode;
  friend class TablePreviewWidget;

public:
  explicit TablePreviewSheet(QWidget *p_parent = nullptr);

  ~TablePreviewSheet() Q_DECL_OVERRIDE;

  // The document this sheet renders. Not owned.
  void setTableDocument(TablePreviewDocument *p_document);

  // The height the sheet needs when its *outer* width is p_outerWidth. The
  // conversion to a document text width is not optional: assigning the outer
  // width straight to QTextDocument::setTextWidth() under-measures, and with
  // the scroll bars off the clipped content would be unreachable.
  int heightForWidth(int p_outerWidth) const Q_DECL_OVERRIDE;

  bool hasHeightForWidth() const Q_DECL_OVERRIDE;

  // Width 0 on purpose: preferredWidthFraction() is 1.0, so the host resolves
  // the band to the full available content width.
  QSize sizeHint() const Q_DECL_OVERRIDE;

  QSize minimumSizeHint() const Q_DECL_OVERRIDE;

  // Row major index of the cell holding the caret, or -1 when it is outside
  // the table.
  int currentCellIndex() const;

  // Commit whatever the input method is still holding in a preedit.
  //
  // A preedit is not in the document yet, so serializing across one would
  // silently drop the characters the user has already typed. A no-op unless
  // this sheet owns the input focus: QInputMethod acts on the application's
  // focus object, and a flush also runs on background sheets.
  void commitPreedit();
  // Apply a supported inline Markdown action inside the caret cell.
  void handleTypeAction(TypeAction p_action, const QVariant &p_data = QVariant());
  void applyCellAction(const std::function<void(VTextEdit *)> &p_action);

  // Cancel an open composition, on the platform and in the text control.
  //
  // Called just before the sheet becomes a viewer, which refuses every input
  // method event outright: a preedit still installed at that point would be
  // left rendered over a sheet which can never accept it, and the platform and
  // the control would start the next composition from different states.
  void cancelComposition();

  // Re-apply everything derived from the palette and the font, including the
  // per-cell formats.
  void refreshFormats();

  // Only the palette-derived parts. Used right after a rebuild, which has
  // already written every per-cell format.
  void refreshPalette();

  // Whether the "Copy as Markdown" payload this sheet's context menu builds is
  // padded and column aligned. Mirrored down from the widget so the copy and
  // the write-back cannot disagree about the shape of the source.
  void setSourceAlignEnabled(bool p_enabled) { m_alignSource = p_enabled; }

  // Put the caret back inside the table when something parked it in the empty
  // block a QTextDocument always keeps after a table.
  void clampCursorIntoTable();

  // Confine an ORDINARY selection to the cell holding the caret.
  //
  // QTextCursor::removeSelectedText() over a range which crosses a frame
  // boundary removes the frame, so a Ctrl+A followed by one keystroke, a
  // Delete, a Cut, a paste or an internal drag would take the whole table out
  // of the document - and TablePreviewDocument would be left holding a
  // dangling QTextTable. This runs from cursorPositionChanged and
  // selectionChanged, so it covers every way a selection can be made,
  // including the ones which come from QTextEdit's own context menu and never
  // pass through keyPressEvent(). The retired QTableView sheet was
  // SingleSelection for the same reason, so no affordance is lost.
  //
  // It is NOT the frame-safety gate on its own: a CELL RECTANGLE is
  // deliberately left alone here so Merge and the copy actions can read it
  // (decision D-f), and collapseComplexSelectionForMutation() below is what
  // every text-mutating path goes through instead.
  void clampSelectionIntoOneCell();

  // Collapse a CELL-RECTANGLE selection onto one cell, then clamp.
  //
  // A rectangle is preserved by clampSelectionIntoOneCell() so Merge and the
  // copy actions can see it (decision D-f). That reopens every path the single
  // clamp used to close, so this is the gate every text-mutating path must go
  // through instead - including the ones which never reach keyPressEvent():
  // the standard context menu's Cut and Delete, the programmatic cut() and
  // paste(), a drop, and the source removal of an internal move-drag.
  //
  // EXTERNAL move-drag is not covered by any of them. On both Qt majors
  // QWidgetTextControlPrivate::startDrag() removes the source selection after a
  // successful Qt::MoveAction whose target is not this text control, AFTER the
  // drag returns and without passing through dropEvent(),
  // insertFromMimeData() or keyPressEvent(). mousePressEvent() therefore
  // collapses a rectangle the press lands inside BEFORE the base handler can
  // arm a drag at all.
  //
  // isIntact() remains the backstop, not the gate.
  void collapseComplexSelectionForMutation();

  // Gated re-spellings of QTextEdit's clipboard slots, which are not virtual
  // and would otherwise mutate through a rectangle selection.
  void cut();
  void paste();

  // Pin the format of the next insertion to the caret cell's baseline.
  //
  // Qt gives an insertion the character format of the text to its left, so
  // typing or pasting right after a highlighted span - '**bold**' - would
  // extend that span's colour and weight over the new characters. Keep the
  // insertion baseline clean before the synchronous live-cell refresh.
  void resetInsertionFormat();

  // Collapse any selection onto the caret, without moving the caret.
  void clearSelection();

  // Highlight all literal occurrences of @p_text across cells using @p_format.
  void setHighlightedText(const QString &p_text, const QTextCharFormat &p_format);

  void updateSelectedTextHighlights();
  void scheduleSelectedTextHighlightsUpdate();

  // Single-cell trimmed single-line selected text for occurrence highlighting,
  // or empty for no selection / multi-cell rectangle / multi-line selection.
  QString selectedTextForHighlight() const;

  // The menu shown for a right click at @p_viewportPos: a Table submenu
  // holding the row, column and alignment operations, then a separator, then
  // QTextEdit's own menu. Never null; the caller owns it.
  //
  // Moves the caret to the cell under @p_viewportPos, so the operations are
  // relative to what the user pointed at. A click which is not in a cell at
  // all - the shrunken block after the table, for one - leaves the caret alone
  // and gets the standard menu unchanged, and so does a click on a selection:
  // that one is aimed at the text, which is what the standard menu acts on.
  //
  // Public because it is the only seam a test can inspect without entering a
  // modal exec() - the action tree, the enabled states and the checked
  // alignment are the whole contract of the menu.
  QMenu *createContextMenu(const QPoint &p_viewportPos);

  // --- The input mode seam (decisions D1, D2, D5, D7). ---

  // Record which of the three modes this sheet should run, WITHOUT creating
  // it (decision D5: one mode per sheet, created lazily on first focus).
  //
  // A note can hold dozens of previewed tables and a mode is not free: Vi
  // builds a KateVi::InputModeManager and a command bar per instance. Only a
  // sheet the user actually interacts with pays for one. A sheet which has
  // already been given a mode replaces it immediately instead, so a
  // configuration change reaches the sheet being typed into at once.
  void setDesiredInputMode(InputMode p_mode);

  // Create the recorded mode if it has not been created yet. Idempotent.
  void ensureInputMode();

  // Install @p_mode, replacing whatever is installed. Idempotent.
  //
  // Created from the same InputModeMgr factory the editor uses, so the shared
  // KateVi::GlobalState - registers, macros, mappings, the command and search
  // histories - is the editor's (decision D5).
  //
  // Decision D7: the mode is installed exactly once, through
  // VTextEdit::setInputMode(), which already deactivates the outgoing mode and
  // activates the incoming one. activate()/deactivate() are never called from
  // here; a second activate() trips ViInputMode's own assertion.
  void installInputMode(InputMode p_mode);

  // Uninstall whatever is installed, back to plain typing. Idempotent, and
  // safe to call during destruction - which is where it is called from.
  void removeInputMode();

  // The installed mode's status widget, or null. The Vi command bar lives in
  // here.
  QSharedPointer<InputModeStatusWidget> inputModeStatusWidget() const;

  // The document the sheet renders, or null before the first binding. The
  // input mode resolves the caret's cell through it.
  TablePreviewDocument *tableDocument() const { return m_document; }

  // The cell holding the caret and its [first, last] character range, which is
  // the WHOLE addressable universe of the input mode: the sheet guarantees one
  // cell is one QTextBlock, so the mode projects it as a one-line document.
  // Returns false when the caret is not in a cell at all.
  bool currentCellRange(int &p_first, int &p_last) const;

  // The one separator policy, exposed so the mode's mutating overrides run
  // their payloads through exactly what a paste and an input method commit go
  // through.
  static QString sanitizeCellPayload(const QString &p_text);

  // Whether a key press in the current mode inserts text.
  //
  // False in Vi normal and the three visual modes, where a printable key is a
  // command. Two things hang off it: the input method is disabled in exactly
  // those modes (which is the whole point of the feature), and
  // resetInsertionFormat() is skipped, because QTextEdit::setCurrentCharFormat()
  // applies to the SELECTION when there is one and visual mode always has one.
  bool isTextInsertingMode() const;

  // Drive the input method from the sheet's OWN mode, using the same rule
  // VTextEditor and VRichTextEditor apply to the editor.
  //
  // Not a plain setInputMethodEnabled(): that calls QInputMethod::reset(),
  // which on Windows re-enters this very widget with a synchronous commit
  // while katevi is still processing the key that caused the transition. The
  // open composition is therefore resolved deliberately - committed on the way
  // OUT of an inserting mode, cancelled otherwise - under the same
  // m_cancellingComposition guard cancelComposition() uses.
  void syncInputMethodToMode();

  // --- The undo ring (decision D2). ---

  // Flush whatever has been typed into the caret's cell since the last
  // checkpoint into the undo ring, so the next mutation becomes a separate
  // step. A no-op when the cell is unchanged.
  //
  // This is what gives the ring vi's granularity without a QTextDocument undo
  // stack: a checkpoint is taken when the caret leaves a cell, before every
  // mutation the mode drives, and before a replay - so one `u` undoes one
  // insert session or one operator.
  void commitUndoCheckpoint();

  // Replay one step. Return false when the ring is empty, which is what makes
  // Ctrl+Z fall through to the editor's own stack.
  bool undoFromRing();

  bool redoFromRing();

  // Ring depth including an uncommitted in-cell edit, which is what the mode's
  // undoCount()/redoCount() report.
  int undoRingDepth() const;

  int redoRingDepth() const;

  // Drop everything. Called on every structural operation, on a rebuild from
  // source, on a successful commit and on a rebind: a ring entry may never
  // outlive the geometry it was recorded against.
  //
  // The BASELINE is re-anchored on the caret's current cell rather than
  // dropped, so the first edit after a clear is still undoable.
  void clearUndoRing();

  // Every wheel movement belongs to the editor underneath: the sheet has no
  // scroll bars and nothing it could scroll.
  //
  // Public because VTextEdit declares it so; narrowing an inherited public
  // member on the derived type only makes the two disagree, since a caller
  // holding a VTextEdit * reaches it either way.
  QVariant inputMethodQuery(Qt::InputMethodQuery p_query) const Q_DECL_OVERRIDE;

  void wheelEvent(QWheelEvent *p_event) Q_DECL_OVERRIDE;

  // Public for the same reason as wheelEvent().
  void mousePressEvent(QMouseEvent *p_event) Q_DECL_OVERRIDE;

  // Drain any eligible deferred persistent-concealment empty-wrapper cleanups
  // synchronously (no-op if none pending, read-only, or preedit is active).
  void flushPendingConcealCleanups();

signals:
  void finishCellRequested(bool p_cancel);

  // The document's laid out size settled on something the host has not been
  // told about yet.
  void preferredGeometryChanged();

  // Synchronous transaction/composition exit; no independent refresh timer.
  void inlinePreviewsReady();

  void focusEscapeRequested(vte::FocusEscapeDirection p_direction);

  void undoRequested();

  void redoRequested();

  // The caret left the cell it was in, which commits that cell.
  void cellLeft();

  void focusLost();

  void deleteTableRequested();

  void contextMenuOpening();

  void contextMenuClosed();

  // Emitted after the sheet builds its context menu for an unselected cell
  // click, before showing it. Listeners may insert context-sensitive actions
  // before @p_before (which may be nullptr).
  void contextMenuCreated(QMenu *p_menu, QAction *p_before, int p_position);

  void selectedTextHighlightChanged(const QString &p_text);

  // The installed mode's status widget was replaced or dropped. Carries
  // nothing: the host asks inputModeStatusWidget() for the current one, and
  // the ORDER matters more than the payload - this is emitted while the
  // outgoing mode is still alive, so the host can unmount its status widget
  // before it dies.
  void inputModeStatusWidgetChanged();

  // Emitted on a genuine Ctrl+Left-Click (no drag past startDragDistance, no
  // double-click, no surviving selection) at document position @p_position.
  void ctrlClickedAt(int p_position);

protected:
  void keyPressEvent(QKeyEvent *p_event) Q_DECL_OVERRIDE;

  void focusInEvent(QFocusEvent *p_event) Q_DECL_OVERRIDE;

  void focusOutEvent(QFocusEvent *p_event) Q_DECL_OVERRIDE;

  void mouseMoveEvent(QMouseEvent *p_event) Q_DECL_OVERRIDE;

  void mouseReleaseEvent(QMouseEvent *p_event) Q_DECL_OVERRIDE;

  void mouseDoubleClickEvent(QMouseEvent *p_event) Q_DECL_OVERRIDE;

  // A drop is a mutation which never reaches keyPressEvent(); it is also where
  // an INTERNAL move-drag removes its source.
  void dropEvent(QDropEvent *p_event) Q_DECL_OVERRIDE;

  // QTextEdit has no hook to extend its standard menu, so the whole handler is
  // replaced: the base one would only ever show the plain menu.
  void contextMenuEvent(QContextMenuEvent *p_event) Q_DECL_OVERRIDE;

  void resizeEvent(QResizeEvent *p_event) Q_DECL_OVERRIDE;

  bool viewportEvent(QEvent *p_event) Q_DECL_OVERRIDE;

  // A committed input method string is an insertion like any other: it can
  // carry a line separator, and both its replacement range and any Selection
  // attribute it carries are resolved by the base handler in an intermediate
  // document state, independently of the selection - so neither is covered by
  // the clamp and both are handled here.
  void inputMethodEvent(QInputMethodEvent *p_event) Q_DECL_OVERRIDE;

  // Hosts may intercept resource MIME payloads (images, file URLs) via
  // canInsertFromMimeDataRequested / insertFromMimeDataRequested. Plain-text
  // fallback strips line separators because the serializer rejects '\n', '\r',
  // U+2028 and U+2029.
  bool canInsertFromMimeData(const QMimeData *p_source) const Q_DECL_OVERRIDE;

  void insertFromMimeData(const QMimeData *p_source) Q_DECL_OVERRIDE;

  QMimeData *createMimeDataFromSelection() const Q_DECL_OVERRIDE;

private slots:
  void handleDocumentSizeChanged();

  void handleCursorPositionChanged();

  // QTextEdit::selectAll() - and therefore Ctrl+A and the context menu's
  // Select All - moves the anchor without moving the caret's *position*, so it
  // emits selectionChanged() and no cursorPositionChanged() at all. The
  // selection clamp has to be reachable from both.
  void handleSelectionChanged();

private slots:
  // Inherited BULK MUTATORS and MUTATION BYPASSES, hidden AND re-registered.
  //
  // The sheet inherits VTextEdit publicly, and every one of these either
  // replaces or empties the whole document - destroying the QTextTable
  // outright, leaving TablePreviewDocument holding a dangling pointer - or
  // reaches past the one gate that keeps a mutation inside a single cell. They
  // are not selection-mediated at all, so the collapse gate above does not
  // cover them: "every text-mutating path is gated" must NOT be read as
  // including these.
  //
  // Declared as SLOTS rather than plain private members on purpose. None of
  // them is virtual, so hiding alone only closes the compile-time route; moc
  // registers these on the most-derived metaobject, which closes the
  // QMetaObject::invokeMethod() and connect()-by-name routes as well. A caller
  // which casts to QTextEdit* or VTextEdit* first still reaches the base
  // implementation; that case is caught after the fact by isIntact(), which
  // rebuilds the sheet from source. Exactly one controlled insertion route
  // stays open, for the already-gated paste/drop path.
  void clear();
  void setText(const QString &p_text);
  void setPlainText(const QString &p_text);
  void setHtml(const QString &p_html);
#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0)
  void setMarkdown(const QString &p_markdown);
#endif
  void append(const QString &p_text);
  void insertPlainText(const QString &p_text);
  void insertHtml(const QString &p_html);
  void setDocument(QTextDocument *p_document);

  // The three newly inherited from VTextEdit.
  //
  // removeSelectedText() removes VTextEdit's *selected range* - the overridden
  // one when Vi has installed one - directly through a fresh QTextCursor,
  // without consulting the clamp, so it can delete across a frame boundary
  // from a preserved cell rectangle and take the table with it.
  //
  // insertFromMimeDataOfBase() calls QTextEdit::insertFromMimeData() straight
  // through, which is precisely the plain-text sanitizer and the separator
  // policy this sheet exists to enforce.
  //
  // setOverriddenSelection() takes arbitrary physical document positions and
  // publishes them as *the* selection, which defeats the one-cell confinement
  // every mutating path is measured against. The input mode reaches the base
  // implementation through its own VTextEdit * for the cell-confined range it
  // has already computed; nothing else may.
  void removeSelectedText();
  void insertFromMimeDataOfBase(const QMimeData *p_source);
  void setOverriddenSelection(int p_start, int p_end);

private:
  bool m_pendingAtMenuOpen = false;
  QPointer<QMenu> m_activeMenu;
  QPointer<QDialog> m_activeDialog;
  std::function<bool()> m_canStartStructuralDialog;

  struct SourceSelection {
    int m_row = -1;
    int m_column = -1;
    int m_anchor = 0;
    int m_caret = 0;
    int m_selectionStart = 0;
    int m_selectionEnd = 0;
    bool m_overridden = false;
  };
  SourceSelection sourceSelection() const;
  void restoreSourceSelection(const SourceSelection &p_selection);

  class SourceEditGuard {
  public:
    explicit SourceEditGuard(TablePreviewSheet *p_sheet);
    ~SourceEditGuard();
    SourceEditGuard(const SourceEditGuard &) = delete;
    SourceEditGuard &operator=(const SourceEditGuard &) = delete;

  private:
    TablePreviewSheet *m_sheet;
  };
  bool inlinePreviewsDeferred() const;
  void finishInlinePreviewTransaction();
  int m_inputMethodEventDepth = 0;
  int m_sourceEditDepth = 0;
  // What the frame and the viewport margins take off the outer width and
  // height. Read from the live geometry once there is one, because a style may
  // inset the viewport by more than the frame width alone.
  int horizontalChrome() const;

  int verticalChrome() const;

  // Move the caret to the next or previous cell.
  //
  // Returns false when there is no adjacent cell - past the last, before the
  // first, or no table at all. Deliberately does NOT wrap (decision D3): the
  // caller answers false by handing the caret back to the editor, which since
  // Escape became the input mode's is the only way out of the sheet other than
  // the edge arrows.
  bool moveToAdjacentCell(bool p_forward);

  // Perform one of the delete shortcuts here, bounded by the caret's cell.
  //
  // QWidgetTextControl answers these by building a selection *and* removing it
  // inside the same call, on its own cursor and without emitting a signal in
  // between - so a clamp before the base handler sees no selection yet and the
  // signal-driven clamps never run at all. Ctrl+Delete at the end of a cell
  // selects into the next one, and at the end of the last cell out of the
  // table entirely, where QTextCursor expands the range to the whole frame.
  // Returns true when @p_event was one of them and has been handled.
  bool deleteWithinCell(const QKeyEvent *p_event);

  // Whether the caret is on the first visual line of the first row, or the
  // last visual line of the last row - the two edges at which an arrow key
  // hands the caret back to the editor.
  bool isAtTopEdge() const;

  bool isAtBottomEdge() const;

  // Grow the table by one row when the caret sits in the last cell of the last
  // row, and put the caret in the first cell of the new row.
  //
  // Returns false when the key does not apply here, in which case *nothing*
  // has been touched: the checks deliberately run before commitPreedit() and
  // clearSelection(), both of which have side effects (the former can insert
  // the composition text synchronously, the latter rewrites the cursor), and a
  // refused Enter has to stay as inert as the plain swallow it replaces.
  bool appendRowFromLastCell();

  // Insert a literal `<br>` at the caret (or replacing the current in-cell
  // selection) when Alt+Enter/Return is pressed in an editable Markdown/HTML
  // cell while in a text-inserting input mode.
  bool insertLineBreakTag();

  // The Table submenu, parented to @p_parent. Returns null when the caret is
  // not in a valid cell, in which case the standard menu is shown unchanged.
  //
  // With @p_offerMutations false only the copy entries are emitted: the row,
  // column and alignment operations are relative to one cell, and the caller
  // suppresses them when a selection survived the click - a mutation would
  // then act on a cell other than the one the selection covers. Copying the
  // whole table is a read, so it stays reachable in that case.
  //
  // @p_slot is the GRID slot the pointer resolved to, which is not derivable
  // from the caret: QTextTableCell::column() reports the ORIGIN column for
  // every covered slot, so it cannot distinguish which half of a colspan was
  // clicked. Merge is offered separately from @p_offerMutations, because the
  // suppression fires precisely when a selection survived the click - which is
  // exactly when a merge is possible.
  QMenu *buildTableMenu(QMenu *p_parent, bool p_offerMutations, const QPoint &p_slot);
  void promptResizeTable(int p_row, int p_column);

  // The grid slot (x = column, y = row) under @p_viewportPos, or (-1, -1).
  //
  // Resolved GEOMETRICALLY inside a spanning cell: the pointer's x is compared
  // against a row in which the candidate column is one slot wide. When every
  // row spans it there is nothing to distinguish, and the origin is returned.
  QPoint gridSlotAt(const QPoint &p_viewportPos) const;

  // Put the caret in @p_row/@p_column, clamped to the table's current bounds,
  // and re-establish both frame invariants. Called after every mutation: Qt
  // can park the caret in the trailing block when the row or column it was in
  // has just been removed.
  void focusCell(int p_row, int p_column);

  // Re-seed the sheet's palette from its parent and hand the derived colours
  // to the document. Returns the effective palette.
  QPalette applyPalette();

  // Unmount the current mode's status widget: tell the host first, then make
  // sure it is unparented. Both halves are required before the mode which owns
  // it is destroyed - ViInputMode's destructor asserts on the parentage.
  void detachInputModeStatusWidget();

  // The body of syncInputMethodToMode(). @p_resolveComposition is false for the
  // callers which have already resolved an open composition themselves and know
  // a reason this function cannot see - a mode replacement or removal.
  void applyInputMethodState(bool p_resolveComposition);

  // The interface the installed mode holds by RAW pointer, so it must outlive
  // the mode. That is why this class has an explicit destructor: VTextEdit
  // owns the mode and destroys it from ~VTextEdit, which runs AFTER this
  // class's members are gone.
  QScopedPointer<TablePreviewInputMode> m_inputModeInterface;

  QSharedPointer<InputModeStatusWidget> m_inputModeStatusWidget;

  // The mode this sheet should run once it is first interacted with, and
  // whether anything has asked for one yet. See setDesiredInputMode().
  InputMode m_desiredInputMode = InputMode::NormalMode;

  bool m_desiredInputModeSet = false;

  // Not owned.
  TablePreviewDocument *m_document = nullptr;

  // heightForWidth() lays the live document out, which synchronously emits
  // documentSizeChanged. Reporting that back to the host is how a measurement
  // loop starts.
  mutable bool m_measuring = false;

  // Set while the sheet is applying a geometry the host chose, for the same
  // reason.
  bool m_applyingGeometry = false;

  // Set while refreshFormats() rewrites the character and block formats, which
  // is a document change the commit machinery must not see as an edit.
  bool m_applyingFormats = false;

  // See setSourceAlignEnabled(). Read only when a copy payload is built.
  bool m_alignSource = false;

  // The last (outer width, height) pair reported to the host. An unchanged
  // pass terminates here instead of looping against the host's own cache.
  int m_notifiedOuterWidth = -1;

  int m_notifiedHeight = -1;

  // Set while a clamp is rewriting the cursor, whose own
  // cursorPositionChanged would otherwise re-enter it.
  bool m_clampingCursor = false;

  // Set across QInputMethod::reset(), which several platforms answer by
  // sending this very widget a synchronous commit or clearing event.
  bool m_cancellingComposition = false;

  // The input method state the sheet's mode calls for, and whether it has been
  // applied to the platform yet.
  //
  // Compared against the DESIRED value rather than against
  // inputMethodQuery(Qt::ImEnabled), which also folds in the process-wide
  // VTextEdit::forceInputMethodDisabled(). "Applied" is false while the sheet
  // does not own the focus: QInputMethod acts on the application's focus
  // object, so a background sheet may only record what it wants.
  bool m_inputMethodDesired = true;

  bool m_inputMethodApplied = false;

  // The cell the caret was last seen in, so cellLeft() fires once per move
  // rather than once per keystroke.
  int m_lastCellIndex = -1;

  // --- The undo ring (decision D2). ---

  // One recorded state of one cell. The GEOMETRY is deliberately not part of
  // it: a ring entry is only ever replayed against a table whose structure has
  // not moved, which is what m_undoRingFingerprint enforces.
  struct CellSnapshot {
    // Row major over the grid, exactly as currentCellIndex() reports it - so
    // for a merged cell it is the ORIGIN's index.
    int m_cell = -1;

    QString m_text;
  };

  // Upper bound on the ring depth. Small on purpose: this is not a document
  // history, it is the last few cell edits, and every entry holds a whole cell
  // of text.
  static const int c_maxUndoDepth;

  // A cheap description of the table's identity for undo purposes: the
  // document's monotonic structure generation, then the row and column counts
  // and every slot's owner.
  //
  // Derived from the live document rather than maintained beside it, so a
  // structural operation added later cannot forget to invalidate the ring -
  // decision D2's failure mode is exactly a replay which reverts a cell of a
  // geometry that no longer exists. The generation is what makes it monotonic;
  // the shape is what still catches a mutator which forgot to bump it.
  //
  // Cheap enough to recompute per use: c_maxCells bounds it at 300 slots.
  QByteArray tableStructureFingerprint() const;

  // Whether the ring still describes the live table. Clears it when it does
  // not, so every caller may simply ask.
  bool isUndoRingLive();

  // Record the caret cell as the state the next checkpoint compares against.
  void captureUndoBaseline();

  // The text of the cell at row-major index @p_cell, or a null string when
  // that slot is not a live origin.
  QString cellTextAt(int p_cell) const;

  // Replace the text of @p_cell, leaving the caret in it. Returns false when
  // the slot is gone.
  bool setCellTextAt(int p_cell, const QString &p_text);

  // Apply one ring entry and record the state it replaced on the other ring.
  bool replaySnapshot(QVector<CellSnapshot> &p_from, QVector<CellSnapshot> &p_to);

  QVector<CellSnapshot> m_undoRing;

  QVector<CellSnapshot> m_redoRing;

  // The state of the caret's cell as of the last checkpoint. m_cell is -1 when
  // there is nothing to compare against.
  CellSnapshot m_undoBaseline;

  // The shape both rings were recorded against.
  QByteArray m_undoRingFingerprint;

  // Set while a replay is rewriting a cell, so the checkpoint machinery does
  // not mistake the replay for a fresh edit.
  bool m_replayingRing = false;

  // Set while applying a persistent-concealment text replacement inside a cell.
  bool m_applyingConcealReplace = false;
  QVector<TextDocumentLayout::ConcealCleanup> m_pendingConcealCleanups;
  bool m_concealCleanupQueued = false;
  bool m_ctrlClickActive = false;
  bool m_ctrlClickDragged = false;
  QPoint m_ctrlClickPressPos;

  bool replaceCellSelection(QTextCursor &p_cursor, const QString &p_text);
  bool replacePersistentConcealSelection(QTextCursor &p_cursor, const QString &p_text);
  void schedulePendingConcealCleanupIfIdle();
  QTimer *m_selectedTextHighlightTimer = nullptr;
  QTimer *m_highlightRefreshTimer = nullptr;
  QString m_highlightText;
  QTextCharFormat m_highlightFormat;
};
} // namespace vte

Q_DECLARE_METATYPE(vte::FocusEscapeDirection)

#endif

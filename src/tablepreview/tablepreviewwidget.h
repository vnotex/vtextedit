#ifndef VTE_TABLEPREVIEWWIDGET_H
#define VTE_TABLEPREVIEWWIDGET_H

#include "tablepreviewsheet.h"
#include <markdowneditor/markdowntableserializer.h>

#include <functional>

namespace vte {
class TablePreviewWidget : public PreviewWidget,
                           public PreviewTypeActionHandler,
                           public PreviewSelectionHighlightHandler {
  Q_OBJECT
  Q_INTERFACES(vte::PreviewTypeActionHandler vte::PreviewSelectionHighlightHandler)
public:
  // Outcome of a write-back attempt.
  enum class FlushOutcome {
    // Nothing is owed anymore: the commit was accepted, there was nothing to
    // commit, or the sheet is not in a state where it may commit at all.
    Settled,

    // The host could not apply the request right now and nothing was touched.
    // The sheet keeps its authority, its edit and its debounce, and the write
    // back is retried later.
    Deferred,

    // The request was answered with a rejection.
    Rejected
  };

  // Share of the available content width a sheet spans. The whole band: the
  // column widths are owned by Qt's table layout now, which distributes
  // whatever width it is given, so there is no natural width to fall back to.
  static const qreal c_widthFraction;

  // Idle time after the last keystroke before the sheet writes itself back.
  static const int c_commitDebounceMs;

  TablePreviewWidget(PreviewWidgetContext *p_context, QWidget *p_parent);

  ~TablePreviewWidget() Q_DECL_OVERRIDE;

  QVector<PreviewElementType> supportedTypes() const Q_DECL_OVERRIDE;

  bool setPreview(const QSharedPointer<const Preview> &p_preview) Q_DECL_OVERRIDE;

  // Non-Markdown hosts bind a validated grid and publish source changes synchronously.
  bool setAdapter(const QSharedPointer<TablePreviewAdapter> &p_adapter);
  void updateAdapter(const QSharedPointer<TablePreviewAdapter> &p_adapter);
  QSharedPointer<TablePreviewAdapter> adapter() const {
    return m_adapterSuspended ? nullptr : cachedAdapter();
  }
  QSharedPointer<TablePreviewAdapter> cachedAdapter() const {
    return m_authoritative && !m_suppressed ? m_adapter : nullptr;
  }
  TablePreviewSheet *sheet() const { return m_sheet; }
  TablePreviewDocument *tableDocument() const { return m_document.data(); }
  bool hasPendingCommit() const { return m_editGeneration != m_committedGeneration; }
  bool hasPendingEdits() const;
  void applyCellAction(const std::function<void(VTextEdit *)> &p_action);
  std::function<PreviewReplacementResult::Status(const QString &)> m_replaceSource;

  void setSyntaxStyles(const QVector<QTextCharFormat> &p_styles, int p_parseOptions = 0);
  void setHeaderFormat(const QTextCharFormat &p_format);
  void setConcealRules(const MarkdownConcealRules &p_rules,
                       const QTextCharFormat &p_compactFormat = QTextCharFormat());
  void setInlinePreviews(PreviewData::Source p_source,
                         const QVector<TableCellInlinePreview> &p_previews);
  void revalidateInlinePreviews();

  qreal preferredWidthFraction() const Q_DECL_OVERRIDE;

  void clearSelection() Q_DECL_OVERRIDE;
  void handleTypeAction(TypeAction p_action, const QVariant &p_data) Q_DECL_OVERRIDE;
  QString focusedCellSelectedText() const;
  void setHighlightedSelectedText(const QString &p_text,
                                  const QTextCharFormat &p_format) Q_DECL_OVERRIDE;
  QString selectedTextForHighlight() const Q_DECL_OVERRIDE;

  // Mirror the editor's read-only state so the sheet cannot swallow edits the
  // host is going to reject anyway.
  void setReadOnly(bool p_readOnly);
  // Unlike terminal revokeAuthority(), suspension keeps uncommitted edits
  // until the host can verify the rebased binding or the user cancels.
  void suspendAdapter();
  void resumeAdapter();

  // Mirror the editor's configured input mode onto the sheet (decision D6).
  //
  // Unlike setReadOnly() this changes nothing about editability: an input mode
  // is orthogonal to the four ANDed inputs applyEditability() folds together.
  void setInputMode(InputMode p_mode);

  // The sheet's mode's status widget, or null. Published into the editor's
  // single status slot while this sheet holds the focus (decision D4).
  QSharedPointer<InputModeStatusWidget> inputModeStatusWidget() const;

  // Give the sheet the keyboard focus. Used to send it back after the Vi
  // command bar closes: the bar is not a descendant of this widget, so the
  // editor's own "the status widget lost the focus -> focus me" fallback would
  // drop the user out of the cell they were editing.
  void focusSheet();

  // Whether this sheet writes back a padded, column-aligned pipe table instead
  // of the compact one.
  //
  // Unlike setReadOnly() nothing about the sheet itself changes: no relayout
  // and no editability recompute, because only the shape of a FUTURE commit is
  // affected. Existing source is never reformatted on its own, and neither is
  // it by an edit which cancels out: the commit path asks whether anything
  // really changed in the shape its baseline was recorded in.
  void setSourceAlignEnabled(bool p_enabled);

  // Write back anything the debounce still owes, while this sheet's context
  // and anchor are still authoritative. The host calls it immediately before
  // it drops the identity, and again before it snapshots the live anchors for
  // a rebuild - an accepted flush retargets the anchor, and a copy taken
  // beforehand would have been collapsed by the very edit it applies.
  FlushOutcome flushNow();

  // The host has revoked this sheet's authority: the identity is about to be
  // erased, so every remaining commit path has to become a no-op. A late
  // timeout, a hide, a focus-out and the deferred deletion all pass through
  // here.
  void revokeAuthority();

  QSize sizeHint() const Q_DECL_OVERRIDE;

  bool hasHeightForWidth() const Q_DECL_OVERRIDE;

  int heightForWidth(int p_width) const Q_DECL_OVERRIDE;

  // The host's event filter watches this widget rather than the sheet inside
  // it, so the sheet's own layout request has to be posted here.
  bool event(QEvent *p_event) Q_DECL_OVERRIDE;

signals:
  void adapterPendingChanged();
  void adapterCommitAccepted();
  void adapterReset();

  void focusEscapeRequested(vte::FocusEscapeDirection p_direction);

  void undoRequested();

  void redoRequested();

  void deleteTableRequested();

  // Relayed from the sheet. See TablePreviewSheet::inputModeStatusWidgetChanged.
  void inputModeStatusWidgetChanged();

  void selectedTextHighlightChanged(const QString &p_text);

protected:
  void changeEvent(QEvent *p_event) Q_DECL_OVERRIDE;

private slots:
  void handleContentsChanged();

  void handleCellLeft();

  void handleFocusLost();

  void handleEscapeRequested(vte::FocusEscapeDirection p_direction);

  void handleUndoRequested();

  void handleRedoRequested();

  void handleDeleteTableRequested();

  void handleContextMenuOpening();

  void handleContextMenuClosed();

  void handleReplacementFinished(const vte::PreviewReplacementResult &p_result);

  // The sheet settled on a geometry the host has not measured yet.
  void handlePreferredGeometryChanged();

  void handleCommitTimeout();

private:
  friend class InteractivePreviewHost;

  void resetFromSource();

  // Take the bound snapshot from the context, which is the authoritative
  // binding: an accepted replacement rebases it onto the text now in the
  // document, and the cached one still describes the pre-commit source.
  void rebindFromContext();

  // Restart the idle debounce.
  void armCommit();

  bool observeSourceChanges(int p_start = -1, int p_end = -1);
  void publishAdapterPending();
  void applyDeferredInlinePreviews();
  void invalidateInlinePreviews(PreviewData::Source p_source);
  QHash<int, QVector<TableCellInlinePreview>> m_pendingInlinePreviews;
  int m_pendingInlinePreviewClears = 0;
  bool m_inlinePreviewRevalidationPending = false;
  bool m_applyingCellPreviews = false;
  quint64 m_pendingInlinePreviewStructure = 0;

  // Write the sheet back now. "Nothing to commit" is Settled; a request the
  // host postponed is Deferred, which the caller must not treat as a loss.
  FlushOutcome flushPendingCommit();

  // A sheet only offers editing when the host would accept the commit.
  void applyEditability();

  // Managed by QObject.
  TablePreviewSheet *m_sheet = nullptr;

  // Destroyed after m_sheet, which renders it. See the destructor.
  QScopedPointer<TablePreviewDocument> m_document;

  // Managed by QObject.
  QTimer *m_commitTimer = nullptr;

  QSharedPointer<const TablePreview> m_table;
  QSharedPointer<TablePreviewAdapter> m_adapter;
  // The accepted grid survives until the host publishes its parse echo. An Escape
  // or failed edit during that gap must not restore the preceding source version.
  TableGrid m_acceptedGrid;
  quint64 m_acceptedStructure = 0;

  // Set while the sheet is being rewritten from the bound snapshot, so the
  // resulting document changes are not mistaken for user edits.
  bool m_applyingSource = false;

  // Notification classifier only; serialization always reads the live document.
  bool m_sourceChangePending = false;
  QHash<int, QString> m_observedCells;
  QVector<PreviewTableAlignment> m_observedAlignments;
  quint64 m_observedStructure = 0;
  int m_changedCells = 0;
  bool m_adapterPending = false;

  int m_pendingHighlightStart = -1;
  int m_pendingHighlightEnd = -1;
  bool m_pendingHighlightAll = false;

  bool m_readOnly = false;

  // The input mode currently mirrored onto the sheet (decision D6).
  InputMode m_inputMode = InputMode::NormalMode;

  // Whether an input mode has ever been mirrored down. Without it the very
  // first setInputMode(NormalMode) would be swallowed as "unchanged" and the
  // sheet would be left with no mode at all - which is a different thing from
  // the Normal mode.
  bool m_inputModeApplied = false;

  // Whether a commit writes the padded, column-aligned form. Read at
  // serialization time only; flipping it never rewrites existing source.
  bool m_alignSource = false;

  // Whether the bound snapshot still describes the document. Cleared by a
  // rejection the sheet cannot recover from, restored by the next snapshot.
  bool m_authoritative = true;
  bool m_adapterSuspended = false;

  // Set by revokeAuthority(). Terminal: nothing clears it.
  bool m_suppressed = false;

  bool m_contextMenuOpen = false;
  bool m_contextMenuDeferredFlush = false;
  bool m_contextMenuDeferredFocusFlush = false;
  bool m_contextMenuDeferredArm = false;

  // One posted layout request at a time, so a burst of settlements cannot
  // queue a burst of host measurements.
  bool m_layoutRequestPending = false;

  // Monotonic counter of accepted document changes. The commit machinery
  // compares generations rather than text, because the document can move on
  // while a replacement is in flight.
  quint64 m_editGeneration = 0;

  // The generation the last accepted commit carried.
  quint64 m_committedGeneration = 0;

  quint64 m_inFlightGeneration = 0;

  bool m_commitInFlight = false;

  // The outcome the last completion recorded, written synchronously by
  // handleReplacementFinished() so flushPendingCommit() can tell a postponed
  // request from a rejected one - the committed generation alone collapses
  // both into "not settled".
  FlushOutcome m_lastFlushOutcome = FlushOutcome::Settled;

  QString m_inFlightSource;

  // The shape m_inFlightSource was serialized in, captured when the request
  // was issued: a callback the replacement runs can flip the option before the
  // completion arrives.
  bool m_inFlightAligned = false;

  // The source this sheet last knew the document to hold: the canonical form
  // of the bound source at bind time, and the accepted replacement after every
  // successful commit. It is both the "nothing changed" baseline a flush
  // compares against and the echo baseline setPreview() needs, so a parse
  // generation which merely replays this sheet's own commit is not mistaken
  // for an authoritative external change.
  //
  // It always describes text the document really holds, never a synthetic
  // other-shape rendering of it - which is what m_committedAligned
  // records, so a flushed sheet can still ask "did anything really change"
  // after the aligned option moved underneath it.
  QString m_committedSource;

  // Whether m_committedSource was serialized in the aligned shape. Compared
  // against m_alignSource at commit time: when the two disagree the option was
  // flipped since, and the divergence test has to be run in the shape recorded
  // here before it can mean anything.
  bool m_committedAligned = false;
};

class TablePreviewWidgetFactory : public PreviewWidgetFactory, public PreviewSizeEstimator {
  Q_OBJECT
  Q_INTERFACES(vte::PreviewSizeEstimator)
public:
  explicit TablePreviewWidgetFactory(QObject *p_parent = nullptr);

  QVector<PreviewElementType> supportedTypes() const Q_DECL_OVERRIDE;

  PreviewWidget *createWidget(PreviewWidgetContext *p_context,
                              const QSharedPointer<const Preview> &p_preview,
                              QWidget *p_parent) Q_DECL_OVERRIDE;

  // How tall the sheet for @p_preview would be, computed from the grid shape
  // and the font alone - no QTextDocument, no QTextTable, no cell matrix.
  //
  // This is what lets the host reserve a band for a table it has not built
  // yet. It is intentionally an over- rather than an under-estimate where it
  // has to guess, because a band that is slightly too tall shrinks when the
  // real widget arrives, whereas one that is too short makes the following
  // text jump DOWN, which is the more disorienting of the two.
  //
  // Returns an invalid QSizeF - i.e. "build me and measure properly" - for a
  // preview whose shape it cannot read: a non-table snapshot, an empty grid,
  // or a grid whose cell text is long enough that the wrap estimate below
  // would be guesswork rather than an approximation.
  QSizeF estimatedSize(const QSharedPointer<const Preview> &p_preview, qreal p_widthBasis,
                       const QFont &p_font) const Q_DECL_OVERRIDE;

  // Mirror the editor's read-only state onto every live sheet.
  void setReadOnly(bool p_readOnly);

  // Mirror the editor's configured input mode onto every live sheet, and onto
  // every sheet created afterwards (decision D6).
  void setInputMode(InputMode p_mode);

  // Mirror the aligned-source option onto every live sheet, and onto every
  // sheet created afterwards.
  void setSourceAlignEnabled(bool p_enabled);

  bool setSyntaxStyles(const QVector<QTextCharFormat> &p_styles, int p_parseOptions = 0);
  bool setHeaderFormat(const QTextCharFormat &p_format);
  bool setConcealRules(const MarkdownConcealRules &p_rules,
                       const QTextCharFormat &p_compactFormat = QTextCharFormat());

signals:
  // Relayed from a live sheet, carrying the widget so the host can resolve the
  // identity - and therefore the live anchor - it belongs to.
  void focusEscapeRequested(vte::TablePreviewWidget *p_widget,
                            vte::FocusEscapeDirection p_direction);

  void undoRequested(vte::TablePreviewWidget *p_widget);

  void redoRequested(vte::TablePreviewWidget *p_widget);

  void deleteTableRequested(vte::TablePreviewWidget *p_widget);

  // A live sheet's input mode status widget was replaced or dropped. Emitted
  // while the outgoing mode is still alive, so the host can unmount the widget
  // before it dies.
  void inputModeStatusWidgetChanged(vte::TablePreviewWidget *p_widget);

private:
  // Drop the entries whose sheet has been destroyed.
  void pruneWidgets();

  bool m_readOnly = false;

  InputMode m_inputMode = InputMode::NormalMode;

  bool m_inputModeApplied = false;

  bool m_alignSource = false;

  QVector<QTextCharFormat> m_syntaxStyles;
  int m_parseOptions = 0;
  QTextCharFormat m_headerFormat;
  MarkdownConcealRules m_concealRules;
  QTextCharFormat m_concealedFormat;

  QVector<QPointer<TablePreviewWidget>> m_widgets;
};
} // namespace vte

#endif

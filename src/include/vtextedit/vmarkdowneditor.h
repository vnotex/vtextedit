#ifndef VTEXTEDIT_VMARKDOWNEDITOR_H
#define VTEXTEDIT_VMARKDOWNEDITOR_H

#include <vtextedit/markdownhighlighterdata.h>
#include <vtextedit/preview.h>
#include <vtextedit/vtexteditor.h>

#include <QColor>
#include <QHash>
#include <QPixmap>
#include <QRect>
#include <QVariant>

#include <functional>

class QAction;
class QMenu;

namespace vte {
class MarkdownHighlighter;
class EditorMarkdownHighlighter;
class DocumentResourceMgr;
class TextDocumentLayout;
class EditorPreviewMgr;
class PreviewMgr;
struct PreviewImageData;
class MarkdownEditorConfig;
class KSyntaxCodeBlockHighlighter;
class MathBlockHighlighter;
class MarkdownFoldingProvider;
class PreviewWidgetFactory;
class InteractivePreviewHost;
class HeadingSourceNumberer;
enum class TypeAction {
  TypeHeading,
  TypeBold,
  TypeItalic,
  TypeStrikethrough,
  TypeMark,
  TypeUnorderedList,
  TypeOrderedList,
  TypeTodoList,
  TypeCode,
  TypeCodeBlock,
  TypeMath,
  TypeMathBlock,
  TypeQuote,
  TypeLink,
  TypeImage,
  TypeTable
};

// One visible, realized preview in text-viewport logical coordinates.
struct PreviewWidgetLocation {
  quint64 m_identity = 0;
  QRect m_rect;
};

// Context for an image inside an interactive table preview cell when a context
// menu is being populated.
struct TableImageContext {
  md::ImageLinkInfo m_link;
  QString m_cellSource;
  QPixmap m_previewImage;
  QSize m_previewImageSize;
  QRgb m_previewBackgroundColor = 0;
  bool m_allowMarkdownSyntax = true;
  bool m_readOnly = false;
  quint64 m_previewIdentity = 0;
  quint64 m_editToken = 0;
};

class VTEXTEDIT_EXPORT VMarkdownEditor : public VTextEditor {
  Q_OBJECT

  friend class EditorPreviewMgr;
  friend class InteractivePreviewHost;
  friend class HeadingSourceNumberer;

public:
  using HeadingSectionNumberProvider =
      std::function<QVector<QString>(const QVector<md::HeadingInfo> &)>;
  enum class HeadingSectionNumberRemovalResult { Unchanged, Removed, Unavailable };
  enum class SourceEditState { Settled, Pending, ApplyingJoined, ApplyingSeparate };

  VMarkdownEditor(const QSharedPointer<MarkdownEditorConfig> &p_config,
                  const QSharedPointer<TextEditorParameters> &p_paras, QWidget *p_parent = nullptr);

  virtual ~VMarkdownEditor();

  void setSyntax(const QString &p_syntax) Q_DECL_OVERRIDE;
  QString getSyntax() const Q_DECL_OVERRIDE;

  DocumentResourceMgr *getDocumentResourceMgr() const;

  const QPixmap *findImageFromDocumentResourceMgr(const QString &p_name) const;

  TextDocumentLayout *documentLayout() const;

  MarkdownHighlighter *getHighlighter() const;

  // Supply one number per actual parsed heading, without following whitespace.
  // Empty entries leave those headings untouched; an empty provider disables
  // rewriting without removing numbers already in the source.
  void setHeadingSectionNumberProvider(HeadingSectionNumberProvider p_provider);

  // Initially inactive. Activation queues owed normalization after source
  // inactivity; it never rewrites synchronously during loading or mode changes.
  void setHeadingSectionNumberingActive(bool p_active);

  // Restore only unchanged number prefixes written in this editing session.
  // Clear the provider first. Works while inactive; Removed is one standalone
  // undo step, Unchanged does not edit, and Unavailable must be reported by hosts.
  HeadingSectionNumberRemovalResult removeHeadingSectionNumbers();

  // Authoritative during contentsChange, including automatic source writes.
  // Settled requires idle source normalizers AND acknowledgement of a current
  // headingsUpdated publication after its synchronous receivers return.
  SourceEditState sourceEditState() const;

  PreviewMgr *getPreviewMgr() const;

  // Resolve the displayed painted in-place preview image at @p_cursorPos in
  // @p_block, honoring pointer coordinates in viewport space when provided.
  const PreviewImageData *previewImageAt(const QTextBlock &p_block, int p_cursorPos,
                                         const QPoint &p_viewportPos = QPoint(-1, -1)) const;

  void setConfig(const QSharedPointer<MarkdownEditorConfig> &p_config);

  void zoom(int p_delta) Q_DECL_OVERRIDE;

  // Temporarily enable/disable in-place preview without affecting the preview
  // sources.
  void setInplacePreviewEnabled(bool p_enabled);

  // Register an interactive preview renderer.
  //
  // Factories are tried by descending explicit priority, then by registration
  // order. The built-in renderers use priority 0, so an application can
  // override them with any higher priority.
  //
  // Rejects null, duplicate and reentrant registration without taking
  // ownership. On success the factory is reparented to an internal host and is
  // destroyed together with this editor.
  bool registerPreviewWidgetFactory(PreviewWidgetFactory *p_factory, int p_priority = 0);

  // Deactivate and destroy a previously registered factory. Ownership never
  // returns to the caller: the pointer is invalid once this returns true.
  bool unregisterPreviewWidgetFactory(PreviewWidgetFactory *p_factory);

  // Only visible realized widgets, clipped to getTextEdit()->viewport().
  // Collection never realizes previews or changes source, layout or focus.
  QVector<PreviewWidgetLocation> getVisiblePreviewWidgetLocations() const;

  // Revalidate a current identity and focus its sheet or renderer focus proxy.
  // Hidden, disabled, deleted or otherwise stale previews cannot take focus.
  bool focusPreviewWidget(quint64 p_identity);

  // Route one Markdown typing action to the focused interactive preview, or
  // apply it to the source editor when no preview owns focus. TypeHeading
  // requires an int in [0, 6], TypeTodoList requires a bool, and a completed
  // TypeLink requires a two-item QStringList containing text then URL. An
  // initial TypeLink probe and every other action use an invalid QVariant.
  //
  // On a writable source path, returns false only when the caller must continue
  // the link, image or table workflow, or when a payload is invalid.
  bool handleTypeAction(TypeAction p_action, const QVariant &p_data = QVariant());

  // Complete a captured table-cell image request once, even after focus moves.
  // Accepts exactly one complete, single-line image reference with a destination.
  // Rejection never falls back to the source cursor. Source-editor workflows
  // continue to use handleTypeAction(TypeImage)'s historical false return.
  bool completeImageInsertion(quint64 p_requestId, const QString &p_imageSource);
  void cancelImageInsertion(quint64 p_requestId);
  quint64 beginTableCellInsertion(QString *p_selectedText = nullptr);
  bool completeTableCellInsertion(quint64 p_requestId, const QString &p_text);
  void cancelTableCellInsertion(quint64 p_requestId);
  bool hasActiveTableMimeTarget() const;
  bool replaceTableCellImage(quint64 p_editToken, const QString &p_replacement);
  quint64 beginTableImageReplacement(quint64 p_editToken);
  bool isHtmlOnlyTableImageRequest(quint64 p_requestId) const;

signals:
  // Original full-parse heading data. The guarantee is true only when there
  // is at least one eligible heading and every requested source prefix matches.
  void headingsUpdated(const QVector<md::HeadingInfo> &p_headings, bool p_hasSectionNumber);

  // Coalesced wake-up; consult sourceEditState() rather than caching this signal.
  void sourceEditStateChanged();

  // The application supplies image-reference source through completeImageInsertion(),
  // or cancels the token. A newer request invalidates the previous request.
  void imageInsertionRequested(quint64 p_requestId, const QString &p_selectedText);

  // Emitted when the user Ctrl+Clicks a Markdown link or image inside an
  // interactive table preview cell.
  void tableLinkActivated(const QString &p_url);

  // Emitted when a context menu is being built for an image inside an
  // interactive table preview cell. Receivers may insert image actions before
  // @p_before (which may be nullptr).
  void tableImageContextMenuRequested(QMenu *p_menu, QAction *p_before,
                                      const vte::TableImageContext &p_context);

protected:
  bool eventFilter(QObject *p_obj, QEvent *p_event) Q_DECL_OVERRIDE;

private:
  void setupDocumentLayout();

  void setupSyntaxHighlighter();

  void setupPreviewMgr();

  // Locate the internal interactive preview host. Returns nullptr before it
  // has been created.
  InteractivePreviewHost *interactivePreviewHost() const;

  void updateFromConfig();

  void applyConcealRanges(const md::ConcealRanges &p_ranges);

  // Re-evaluate the preview driven fold state of every foldable region and
  // write the outcome back onto the interactive preview items. Always called
  // through InteractivePreviewHost::scheduleFoldRefresh(): the highlighter
  // emits foldingRegionsUpdated *before* previewElementsUpdated, so a
  // synchronous evaluation would read the previous generation's previews.
  void applyPreviewFolding();

  // Re-create, already folded, the range an accepted in-place rewrite just
  // destroyed. Called by the host from inside the rewrite's contentsChange
  // emission, so the source never visibly expands. Returns whether a range was
  // really created: the caller falls back to a post-edit attempt when it was
  // not, which costs an extra layout pass but never leaves the source open.
  bool restoreFoldAfterPreviewRewrite(PreviewElementType p_type, int p_startBlock, int p_endBlock);

  // Whether the region [p_startBlock, p_endBlock] of type @p_type has a live
  // folding range, and if so whether it is folded right now. False means there
  // is no such range, which is not the same as unfolded.
  bool tryPreviewSourceFolded(PreviewElementType p_type, int p_startBlock, int p_endBlock,
                              bool *p_folded) const;

  // Return true if @p_event is handled.
  bool handleKeyPressEvent(QKeyEvent *p_event);

  void preKeyReturn(int p_modifiers, bool *p_changed, bool *p_handled);

  void postKeyReturn(int p_modifiers);

  void preKeyTab(int p_modifiers, bool *p_handled);

  void preKeyBacktab(int p_modifiers, bool *p_handled);

  void updateInplacePreviewSources();

  void applyLineSpacing();

  void updateSpaceWidth();

  QScopedPointer<EditorMarkdownHighlighter> m_highlighterInterface;

  QScopedPointer<DocumentResourceMgr> m_resourceMgr;

  QScopedPointer<EditorPreviewMgr> m_previewMgrInterface;

  // Managed by QObject.
  PreviewMgr *m_previewMgr = nullptr;

  QSharedPointer<MarkdownEditorConfig> m_config;

  bool m_inplacePreviewEnabled = true;

  QScopedPointer<MarkdownFoldingProvider> m_foldingProvider;

  // Managed by QObject.
  KSyntaxCodeBlockHighlighter *m_ksyntaxCodeBlockHighlighter = nullptr;

  // Managed by QObject.
  MathBlockHighlighter *m_mathBlockHighlighter = nullptr;

  // AST context of the block holding the cursor, probed in preKeyReturn
  // (before the block insert) and consumed in postKeyReturn.
  md::BlockContext m_returnBlockContext;

  // Re-entrancy guard for the viewport anchor in applyPreviewFolding(): its
  // setValue() fires a scroll, which can drive preview realization and schedule
  // more owed work.
  bool m_inFoldScrollAnchor = false;
};
} // namespace vte

#endif

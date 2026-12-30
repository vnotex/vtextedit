#ifndef VTEXTEDIT_VRICHTEXTEDITOR_H
#define VTEXTEDIT_VRICHTEXTEDITOR_H

#include "vtextedit_export.h"

#include <functional>

#include <QColor>
#include <QFont>
#include <QIcon>
#include <QImage>
#include <QMap>
#include <QPair>
#include <QPalette>
#include <QScopedPointer>
#include <QSharedPointer>
#include <QString>
#include <QStringList>
#include <QTextListFormat>
#include <QUrl>
#include <QVariant>
#include <QWidget>

#include <vtextedit/global.h>
#include <vtextedit/richtexteditorconfig.h>
#include <vtextedit/texteditorconfig.h>

class QComboBox;
class QToolButton;
class QTextBlock;
class QContextMenuEvent;
class QMenu;
class QMimeData;
class QPagedPaintDevice;
class QTextDocument;
class QTimer;

namespace vte {
class BlockFloatingWidgetMgr;
class AbstractInputMode;
class ExtraSelectionMgr;
class FindReplaceHelper;
class InputModeStatusWidget;
class RichTextDocument;
class RichTextHighlighter;
class RichTextImageHandler;
class TextEditExtraSelection;
class TextEditInputMode;
class Theme;
class VTextEdit;

// Snapshot of the formatting state at the current cursor/selection.
struct VTEXTEDIT_EXPORT RichTextFormatState {
  bool m_bold = false;
  bool m_italic = false;
  bool m_underline = false;
  bool m_strikethrough = false;
  bool m_inlineCode = false;

  QColor m_textColor;
  QColor m_backgroundColor;
  QString m_fontFamily;
  qreal m_fontPointSize = 0;

  // 0 = normal paragraph, 1..6 = H1..H6.
  int m_headingLevel = 0;
  Qt::Alignment m_alignment = Qt::AlignLeft;
  QTextListFormat::Style m_listStyle = QTextListFormat::ListStyleUndefined;
  bool m_taskList = false;
  bool m_checkedTaskList = false;

  bool m_inBlockquote = false;
  bool m_inCodeBlock = false;
  QString m_codeBlockLanguage;

  QString m_linkHref;

  bool m_inTable = false;
  bool m_canMergeTableCells = false;
  bool m_canSplitTableCell = false;

  bool operator==(const RichTextFormatState &p_other) const;
  bool operator!=(const RichTextFormatState &p_other) const { return !(*this == p_other); }
};

// Metadata of an image at the current cursor position.
struct VTEXTEDIT_EXPORT RichTextImageInfo {
  QString m_src;
  int m_width = 0;
  int m_height = 0;

  bool isValid() const { return !m_src.isEmpty(); }
};

// A headless rich text editor supporting the Normal/Vi/VSCode input modes,
// host-integration parity with VTextEditor, and rich formatting operations.
class VTEXTEDIT_EXPORT VRichTextEditor : public QWidget {
  Q_OBJECT
public:
  using FindResult = vte::FindResult;
  using ResourceLoader = std::function<QVariant(int p_type, const QUrl &p_name)>;

  // Opaque base URL used when a custom ResourceLoader is installed so relative
  // image sources arrive at the loader as "vxnote://note/<relative-path>".
  static QUrl opaqueResourceBaseUrl();

  // Import a snapshot with the editor's semantic markers but without a widget,
  // theme brushes or external resource loading. Requires a QGuiApplication.
  static QSharedPointer<QTextDocument> documentFromHtml(const QString &p_html);
  static bool isInlineCodeFormat(const QTextCharFormat &p_format);
  static bool isBlockquoteFormat(const QTextBlockFormat &p_format);
  static QString codeBlockLanguage(const QTextBlockFormat &p_format);

  // Whether a QTextBlockFormat carries VRichTextEditor's semantic code-block property.
  static bool isCodeBlockFormat(const QTextBlockFormat &p_format);

  // Anchor position for block-attached floating widgets.
  // TopRight / BottomRight place the widget inside the block's right corners.
  // AboveRight / BelowRight place the widget outside the block's top/bottom edge,
  // auto-flipping to the opposite outside edge when clipped by the viewport and
  // hiding (without clearing the anchor) if neither outside edge fits, so the
  // anchored block's own contents are never obscured.
  enum class BlockWidgetAnchor { TopRight, BottomRight, AboveRight, BelowRight };

  explicit VRichTextEditor(const QSharedPointer<RichTextEditorConfig> &p_config = nullptr,
                           QWidget *p_parent = nullptr);

  VRichTextEditor(const QSharedPointer<RichTextEditorConfig> &p_config,
                  const QSharedPointer<TextEditorParameters> &p_paras, QWidget *p_parent = nullptr);

  ~VRichTextEditor();

  VTextEdit *getTextEdit() const;

  QTextDocument *document() const;

  QSharedPointer<Theme> theme() const;

  const RichTextEditorConfig &getConfig() const;
  void setConfig(const QSharedPointer<RichTextEditorConfig> &p_config);

  void setInputMode(InputMode p_mode);

  QSharedPointer<AbstractInputMode> getInputMode() const;

  // Status widget published by the current input mode. Could be null.
  QSharedPointer<QWidget> inputModeStatusWidget() const;

  EditorMode getEditorMode() const;

  bool isReadOnly() const;
  void setReadOnly(bool p_enabled);

  void setHtml(const QString &p_html);
  QString toHtml() const;

  bool isModified() const;
  void setModified(bool p_modified);
  // Authoritative fail-closed resource loading.
  // When installed, relative URLs resolve against opaqueResourceBaseUrl() and
  // neither QTextDocument nor RichTextImageHandler falls back to local filesystem paths.
  void setResourceLoader(ResourceLoader p_loader);
  void clearResourceCache();

  // Print through a fail-closed document that preserves the active ResourceLoader.
  void print(QPagedPaintDevice *p_printer) const;

  // Host integration helpers (VTextEditor parity).
  const QString &getBasePath() const;
  void setBasePath(const QString &p_basePath);

  QPair<int, int> getCursorPosition() const;
  int getTopLine() const;
  void scrollToLine(int p_lineNumber, bool p_forceCursor);

  void enterInsertModeIfApplicable();
  void insertText(const QString &p_text);
  void setLeaderKeyToSkip(int p_key, Qt::KeyboardModifiers p_modifiers);

  // Zoom (adjusts base document font size; explicit authored sizes stay pinned).
  int zoomDelta() const;
  int editorFontPointSize() const;
  int baseEditorFontPointSize() const;
  void zoom(int p_delta);

  // Find & replace.
  void peekText(const QString &p_text, FindFlags p_flags);
  FindResult findText(const QStringList &p_texts, FindFlags p_flags, int p_start = 0,
                      int p_end = -1, int p_currentMatchLine = -1);
  FindResult replaceText(const QString &p_text, FindFlags p_flags, const QString &p_replaceText,
                         int p_start = 0, int p_end = -1);
  FindResult replaceAll(const QString &p_text, FindFlags p_flags, const QString &p_replaceText,
                        int p_start = 0, int p_end = -1);
  void clearIncrementalSearchHighlight();
  void clearSearchHighlight();

  // Spell-check state API (VTextEditor parity).
  bool isSpellCheckEnabled() const;
  bool isAutoDetectLanguageEnabled() const;
  QString currentSpellCheckLanguage() const;
  QMap<QString, QString> availableSpellCheckDictionaries() const;

  void setSpellCheckEnabled(bool p_enabled);
  void setAutoDetectLanguageEnabled(bool p_enabled);
  void setSpellCheckLanguage(const QString &p_language);

  // Enable internal context menu with spell-check suggestions.
  void enableInternalContextMenu();

  // Rich-text inline formatting.
  void toggleBold();
  void toggleItalic();
  void toggleUnderline();
  void toggleStrikethrough();
  void toggleInlineCode();
  void setTextColor(const QColor &p_color);
  void setBackgroundColor(const QColor &p_color);
  void setFontFamily(const QString &p_family);
  void setFontPointSize(qreal p_pointSize);
  void mergeCharFormat(const QTextCharFormat &p_format);
  void clearFormatting();

  // Rich-text block formatting.
  void setHeadingLevel(int p_level);
  void setAlignment(Qt::Alignment p_alignment);
  void toggleBulletList();
  void toggleNumberedList();
  void toggleTaskList();
  void toggleCheckedTaskList();
  void indentBlock();
  void outdentBlock();
  void toggleBlockquote();
  void insertHorizontalRule();

  // Code blocks.
  void toggleCodeBlock(const QString &p_language = QString());
  void setCodeBlockLanguage(const QString &p_language);

  // Links.
  void insertOrUpdateLink(const QString &p_url, const QString &p_text = QString());
  void removeLink();
  QString linkAtCursor() const;

  // Images.
  void insertImage(const QString &p_src, const QString &p_alt = QString(), int p_width = 0,
                   int p_height = 0);
  bool resizeImageAtCursor(int p_width, int p_height);
  RichTextImageInfo imageAtCursor() const;

  // Tables.
  void insertTable(int p_rows, int p_cols);
  void insertTableRow(bool p_after = true);
  void removeTableRow();
  void moveTableRow(int p_delta);
  void insertTableColumn(bool p_after = true);
  void removeTableColumn();
  void moveTableColumn(int p_delta);
  void copyTableRows();
  void cutTableRows();
  void pasteTableRows(bool p_after = true);
  bool canPasteTableRows() const;
  void copyTableColumns();
  void cutTableColumns();
  void pasteTableColumns(bool p_after = true);
  bool canPasteTableColumns() const;
  void resizeTable(int p_rows, int p_cols);
  void mergeTableCells();
  void splitTableCell();
  void deleteTable();
  bool isInTable() const;
  // Query current formatting state at cursor.
  RichTextFormatState formatState() const;

  // Floating block-end widget API (reparents @p_widget to viewport()).
  // Passing nullptr or an invalid block clears the current host floating widget.
  void setBlockFloatingWidget(const QTextBlock &p_block, QWidget *p_widget,
                              BlockWidgetAnchor p_anchor = BlockWidgetAnchor::TopRight,
                              const QPoint &p_margin = QPoint(4, 2));
  void clearBlockFloatingWidget();
  QWidget *blockFloatingWidget() const;

signals:
  void modeChanged();

  void focusIn();

  void focusOut();

  // Emitted when the input mode publishes or withdraws its status widget.
  void inputModeStatusWidgetChanged(QSharedPointer<QWidget> p_widget);

  void topLineChanged();

  void spellCheckStateChanged();

  // Coalesced notification when formatting state at the cursor changes.
  void formatStateChanged();

  // Link interaction signals.
  void linkHovered(const QString &p_url);
  void linkActivated(const QString &p_url);
  void imageActivated(const QImage &p_image, const QString &p_src);

  // Forwarded MIME hooks from VTextEdit for host asset/paste customization.
  void canInsertFromMimeDataRequested(const QMimeData *p_source, bool *p_handled, bool *p_allowed);
  void insertFromMimeDataRequested(const QMimeData *p_source, bool *p_handled);
  void createMimeDataFromSelectionRequested(QMimeData *p_source);

protected:
  bool eventFilter(QObject *p_obj, QEvent *p_event) Q_DECL_OVERRIDE;
  // Prepare cursor/selection for a right-click inside a table before creating the
  // standard context menu so standard Cut/Copy/Delete enablement matches the final selection.
  void prepareTableContextMenuCursor(QContextMenuEvent *p_event);

  bool prependTableMenu(QContextMenuEvent *p_event, QMenu *p_menu);

  bool prependLinkMenu(QContextMenuEvent *p_event, QMenu *p_menu);

  // Empty virtual hook invoked when the user opens a link (via Ctrl+click,
  // click in read-only mode, or the "Open Link" context menu action).
  // Subclasses may override this to handle link navigation.
  virtual void openLink(const QString &p_url);
  bool prependImageMenu(QContextMenuEvent *p_event, QMenu *p_menu);
  QTextCursor findImageCursorAtContextMenuEvent(QContextMenuEvent *p_event) const;
  QTextCursor revalidateTrackedImage(const QTextCursor &p_span, const QString &p_expectedSrc) const;
  QImage resolveImageForFormat(const QTextImageFormat &p_fmt) const;
  bool applyTrackedImageSize(const QTextCursor &p_span, const QString &p_expectedSrc, int p_width,
                             int p_height);
  bool deleteTrackedImage(const QTextCursor &p_span, const QString &p_expectedSrc);

  bool appendSpellCheckMenu(QContextMenuEvent *p_event, QMenu *p_menu);
  void updateSpellCheck();

private slots:
  void updateInputMethodEnabled();

  void clearFindResultCache();

  void scheduleFormatStateUpdate();

  void emitFormatStateIfChanged();

private:
  void handleContentsChange(int p_position, int p_charsRemoved, int p_charsAdded);
  void handleUndoCommandAdded();

  void init();

  void setupUI();

  void setupExtraSelection();

  void setupHighlighter();

  void updateFromConfig();

  void updateExtraSelectionMgrFromConfig();

  void applyThemeAndFont();

  void applyLineSpacingOnLoad();

  void applyCodeBlockLineWrapOnLoad();
  void normalizeSelectionMimeData(QMimeData *p_mimeData) const;
  bool handleCodeBlockMimeInsertion(const QMimeData *p_source);
  bool handleCodeBlockHtmlMimeInsertion(const QString &p_normalizedHtml);

  void updateSpaceWidth();

  void updateInputModeStatusWidget();

  void paintCodeBlockPadding(QPainter &p_painter, const QRect &p_clipRect) const;
  void updateCodeBlockBackgroundSelections();
  void paintBlockquoteBorders(QPainter &p_painter, const QRect &p_clipRect) const;
  void paintImageResizeOverlay(QPainter &p_painter, const QRect &p_clipRect) const;
  void setupCodeBlockLanguageSelector();
  void updateCodeBlockLanguageSelector();
  void updateHoveredCodeBlock(const QPoint &p_viewportPos);
  void refreshCodeBlockToolbarIcons();
  void applySelectedCodeBlockLanguage(const QString &p_language);
  void copyAnchoredCodeBlock();
  void toggleAnchoredCodeBlockCollapse();
  void expandCodeGroupContaining(const QTextBlock &p_block);
  void expandAllCollapsedCodeBlocks();
  void ensureHiddenBlocksConsistent();
  bool isCodeBlockSelectorInteracting() const;
  void relayoutImages();
  void promptResizeTable(int p_clickedRow, int p_clickedCol);
  QRectF imageViewportRect(int p_docPos, const QTextCharFormat &p_fmt) const;
  QTextCursor findImageAtViewportPos(const QPoint &p_vpPos, QRectF *p_outRect = nullptr) const;
  void updateHoveredImage(const QPoint &p_vpPos);
  void cancelImageResize();

  // Unmount the currently published input mode status widget, if any.
  void detachInputModeStatusWidget();

  void updateHoveredLink(const QPoint &p_viewportPos);

  QSharedPointer<RichTextEditorConfig> m_config;

  QSharedPointer<TextEditorParameters> m_parameters;

  // Managed by QObject.
  VTextEdit *m_textEdit = nullptr;
  RichTextDocument *m_document = nullptr;
  ResourceLoader m_resourceLoader;

  // Managed by QObject.
  ExtraSelectionMgr *m_extraSelectionMgr = nullptr;

  QScopedPointer<TextEditExtraSelection> m_extraSelectionInterface;

  QScopedPointer<FindReplaceHelper> m_findReplaceHelper;

  int m_codeBlockBgExtraSelection = -1;
  QColor m_baseCodeBlockBg;
  int m_incrementalSearchExtraSelection = -1;
  int m_searchExtraSelection = -1;
  int m_searchUnderCursorExtraSelection = -1;

  // Managed by QObject (parented to document/this).
  RichTextHighlighter *m_highlighter = nullptr;

  QScopedPointer<TextEditInputMode> m_inputModeInterface;

  // The status widget currently published to the host.
  QSharedPointer<InputModeStatusWidget> m_inputModeStatusWidget;

  QMetaObject::Connection m_inputModeFocusConnection;

  QString m_basePath;

  int m_zoomDelta = 0;
  int m_editorFontPointSize = 0;
  QFont m_themeFont;
  QPalette m_themePalette;

  QTimer *m_topLineChangedTimer = nullptr;
  QTimer *m_formatStateTimer = nullptr;
  RichTextFormatState m_lastFormatState;

  QString m_hoveredLink;
  QPoint m_linkPressPos;
  QString m_linkPressUrl;
  bool m_normalizingCodeBlockMargins = false;
  // Managed by QObject.
  RichTextImageHandler *m_imageHandler = nullptr;
  BlockFloatingWidgetMgr *m_floatingWidgetMgr = nullptr;
  QWidget *m_codeBlockToolbar = nullptr;
  QComboBox *m_codeBlockLangCombo = nullptr;
  QToolButton *m_codeBlockCopyBtn = nullptr;
  QToolButton *m_codeBlockCollapseBtn = nullptr;
  QTimer *m_codeBlockCopyResetTimer = nullptr;
  QIcon m_codeBlockCopyIcon;
  QIcon m_codeBlockCopiedIcon;
  QIcon m_codeBlockCollapseIcon;
  QIcon m_codeBlockExpandIcon;
  bool m_codeBlockCopiedFeedback = false;
  bool m_codeBlockShowingExpanded = true;
  bool m_codeBlockLangsPopulated = false;
  QPoint m_lastHoverViewportPos = QPoint(-1, -1);
  bool m_pointerInsideViewport = false;
  bool m_pointerInsideLangCombo = false;
  bool m_hasHoveredCodeBlock = false;
  bool m_hasCollapsedCodeBlocks = false;
  int m_hoveredCodeBlockNum = -1;
  QTextCursor m_hoveredImageSpan;
  QString m_hoveredImageSrc;
  bool m_resizingImage = false;
  QTextCursor m_resizeImageSpan;
  QString m_resizeImageSrc;
  QPoint m_resizeStartVpPos;
  QSizeF m_resizeStartSize;
  QSizeF m_resizePreviewSize;
  qreal m_resizeAspect = 1.0;
  QTextCursor m_imagePressSpan;
  QString m_imagePressSrc;
  QPoint m_imagePressPos;
  bool m_undoCommandJustAdded = false;
};
} // namespace vte

#endif // VTEXTEDIT_VRICHTEXTEDITOR_H

#ifndef MARKDOWNHIGHLIGHTER_H
#define MARKDOWNHIGHLIGHTER_H

#include <QElapsedTimer>
#include <QTextCharFormat>

#include <vtextedit/codeblockhighlighter.h>
#include <vtextedit/markdowndocument.h>
#include <vtextedit/markdownhighlighterdata.h>
#include <vtextedit/preview.h>
#include <vtextedit/vsyntaxhighlighter.h>

class QScrollBar;

namespace vte {
namespace md {
class MarkdownParser;
struct MarkdownParseResult;
} // namespace md

class MarkdownHighlighterResult;
class MarkdownHighlighterFastResult;
class Theme;
class MarkdownHighlightBlockData;
class MathBlockHighlighter;
class MarkdownSourceFormatter;
class HeadingSourceNumberer;

class MarkdownHighlighterInterface {
public:
  virtual ~MarkdownHighlighterInterface() {}

  virtual QTextCursor textCursor() const = 0;

  virtual QPair<int, int> visibleBlockRange() const = 0;

  virtual void ensureCursorVisible() = 0;

  virtual QScrollBar *verticalScrollBar() const = 0;
};

struct ContentsChange {
  int m_position = 0;
  int m_charsRemoved = 0;
  int m_charsAdded = 0;
};

// Markdown syntax highlighter.
class VTEXTEDIT_EXPORT MarkdownHighlighter : public VSyntaxHighlighter {
  Q_OBJECT
  friend class MarkdownSourceFormatter;
  friend class HeadingSourceNumberer;

public:
  MarkdownHighlighter(MarkdownHighlighterInterface *p_interface, QTextDocument *p_doc,
                      const QSharedPointer<Theme> &p_theme,
                      CodeBlockHighlighter *p_codeBlockHighlighter,
                      const QSharedPointer<md::HighlighterConfig> &p_config,
                      MathBlockHighlighter *p_mathBlockHighlighter = nullptr);

  void setTheme(const QSharedPointer<Theme> &p_theme);

  void setDocumentParseOptions(int p_options);
  int documentParseOptions() const;
  // Editor projection demand, independent of the host grammar profile.
  void setSyntaxConcealmentEnabled(bool p_enabled);
  void setDocumentRetentionEnabled(bool p_enabled);
  MarkdownDocumentPtr currentDocument() const;
  // A full parse of this source/profile is scheduled or in flight.
  bool hasCurrentDocumentParse() const;
  void requestDocument();
  quint64 documentGeneration() const;

  // Refresh code and math formats without reparsing or editing the document.
  void invalidateHighlightCaches();

  const QVector<QTextCharFormat> &getSyntaxStyles() const;

  const QSet<int> &getPossiblePreviewBlocks() const;

  void clearPossiblePreviewBlocks(const QVector<int> &p_blocksToClear);

  void addPossiblePreviewBlock(int p_blockNumber);

  const QVector<md::ElementRegion> &getHeaderRegions() const;

  // The image links found by the parse behind the current highlighting,
  // carrying each link's region, resolved destination and declared `=WxH` size.
  const QVector<md::ImageLinkInfo> &getImageLinks() const;

  // Empty unless the full parse matches the current source and grammar profile.
  const QVector<md::LinkInfo> &getLinks() const;

  // Current inline tag up to the caret, including '#'. Empty outside a tag or
  // while the full parse is stale. Also recognizes an unfinished name or path.
  QString hashtagPrefix(const QTextCursor &p_cursor) const;
  static bool isHashtagName(QStringView p_name);

  // Empty unless the complete parse result matches the current document.
  const md::ConcealRanges &getConcealRanges() const;

  const QVector<md::FencedCodeBlock> &getCodeBlocks() const;

  void updateStylesFontSize(int p_delta);

  // Get code block style (may not contain the font size value).
  const QTextCharFormat &codeBlockStyle() const;

  // Best-effort AST context of block @p_blockNumber.
  // m_fresh distinguishes data matching the current timestamp from stale data.
  md::BlockContext getBlockContext(int p_blockNumber) const;

public slots:
  // Rehighlight sensitive blocks using current parse result, mainly
  // visible blocks.
  void rehighlightSensitiveBlocks();

  // Parse and rehighlight immediately.
  void updateHighlight();

signals:
  void syntaxStylesChanged();

  void documentParseOptionsChanged(int p_options);

  // Full, exact-current source/profile only; null reports a parse failure.
  void documentReady(quint64 p_generation, const vte::MarkdownDocumentPtr &p_document);

  void highlightCompleted();

  // QVector is implicitly shared.
  void codeBlocksUpdated(TimeStamp p_timeStamp, const QVector<md::FencedCodeBlock> &p_codeBlocks);

  // Emitted when image links have been fetched from a new parsing result.
  void imageLinksUpdated(const QVector<md::ImageLinkInfo> &p_imageLinks);

  // Emitted when header regions have been fetched from a new parsing result.
  void headersUpdated(const QVector<md::ElementRegion> &p_headerRegions);

  // Emitted when typed heading data (level, AST-derived title and anchor text)
  // has been fetched from a new parsing result. Complements headersUpdated(),
  // which carries only the regions.
  void headingsUpdated(const QVector<md::HeadingInfo> &p_headings);

  // Emitted when table blocks updated.
  void tableBlocksUpdated(const QVector<md::TableBlock> &p_tableBlocks);

  // Emitted when math blocks updated.
  void mathBlocksUpdated(const QVector<md::MathBlock> &p_mathBlocks);

  // Emitted when folding regions have been computed from a new parsing result.
  void foldingRegionsUpdated(const QVector<md::FoldingRegion> &p_foldingRegions);

  // Published only from matched full results. Consumers may retain the last
  // ownership snapshot during edits until a new result replaces it.
  void listItemRangesUpdated(TimeStamp p_timeStamp, const QVector<md::ListItemRange> &p_ranges);

  // Includes empty snapshots so a fresh parse clears old concealment.
  void concealRangesUpdated(TimeStamp p_timeStamp, const md::ConcealRanges &p_ranges);

  // Emitted when immutable typed preview snapshots have been produced from an
  // accepted parse result. @p_revision is the parse generation of the result.
  void previewElementsUpdated(quint64 p_revision,
                              const QVector<QSharedPointer<const Preview>> &p_previews);

protected:
  void highlightBlock(const QString &p_text) Q_DECL_OVERRIDE;

private slots:
  void handleParseResult(const QSharedPointer<md::MarkdownParseResult> &p_result);

  void startParse();

  void handleContentsChange(int p_position, int p_charsRemoved, int p_charsAdded);

  void handleCodeBlockHighlightResult(const CodeBlockHighlighter::HighlightResult &p_result);

private:
  // To avoid line height jitter and code block mess.
  bool preHighlightSingleFormatBlock(const QVector<QVector<md::HLUnit>> &p_highlights,
                                     int p_blockNum, const QString &p_text, bool p_forced);

  void highlightBlockOne(const QVector<QVector<md::HLUnit>> &p_highlights, int p_blockNum,
                         QVector<md::HLUnit> &p_cache, const QVector<md::HLUnitStyle> &p_overlays);

  void highlightBlockOne(const QVector<md::HLUnit> &p_units,
                         const QVector<md::HLUnitStyle> &p_overlays);

  bool isFastParseBlock(int p_blockNum) const;

  void clearFastParseResult();

  TimeStamp nextCodeBlockTimeStamp();

  void appendSingleFormatBlocks(const QVector<QVector<md::HLUnit>> &p_highlights);

  void clearAllBlocksUserDataAndState(const QSharedPointer<MarkdownHighlighterResult> &p_result);

  void clearBlockUserData(const QSharedPointer<MarkdownHighlighterResult> &p_result,
                          QTextBlock &p_block);

  void updateAllBlocksUserDataAndState(const QSharedPointer<MarkdownHighlighterResult> &p_result);

  void updateCodeBlocks(const QSharedPointer<MarkdownHighlighterResult> &p_result);

  // Request display math ($$...$$) source highlight for the parse result.
  void updateMathBlocks(const QSharedPointer<MarkdownHighlighterResult> &p_result);

  // Store a display math highlight result into the current parse result.
  void applyMathHighlightResult(TimeStamp p_timeStamp, int p_startBlock,
                                const QVector<QVector<md::HLUnitStyle>> &p_highlights);

  void rehighlightBlocks();

  void rehighlightBlocksLater();

  bool rehighlightBlockRange(int p_first, int p_last);

  void completeHighlight(QSharedPointer<MarkdownHighlighterResult> p_result);

  bool isMathEnabled() const;

  void startFastParse(int p_position, int p_charsRemoved, int p_charsAdded);

  void getFastParseBlockRange(int p_position, int p_charsRemoved, int p_charsAdded,
                              int &p_firstBlock, int &p_lastBlock) const;

  void processFastParseResult(const QSharedPointer<md::MarkdownParseResult> &p_result);

  // Highlight fenced code block according to CodeBlockHighlighter result.
  void highlightCodeBlock(const QSharedPointer<MarkdownHighlighterResult> &p_result, int p_blockNum,
                          QVector<md::HLUnitStyle> &p_cache);

  void highlightCodeBlock(const QVector<md::HLUnitStyle> &p_units);

  // Overlay display math LaTeX token styles onto the current block, merging over
  // the existing markdown formatting.
  void highlightMathBlock(const QVector<md::HLUnitStyle> &p_units);

  void formatCodeBlockLeadingSpaces(const QString &p_text);

  static bool isEmptyCodeBlockHighlights(const QVector<QVector<md::HLUnitStyle>> &p_highlights);

  MarkdownHighlighterInterface *m_interface = nullptr;

  QSharedPointer<md::HighlighterConfig> m_config;

  // Managed by QObject.
  CodeBlockHighlighter *m_codeBlockHighlighter = nullptr;

  // Managed by QObject. Nullable.
  MathBlockHighlighter *m_mathBlockHighlighter = nullptr;

  // Increased sequence on contents change.
  TimeStamp m_timeStamp = 0;

  TimeStamp m_codeBlockTimeStamp = 0;

  // Effective native grammar options; standalone defaults remain unchanged.
  int m_parseOptions = 0;

  // Timer interval to trigger a new parse.
  int m_parseInterval = 150;

  // Timer to trigger a new parse.
  // Managed by QObject.
  QTimer *m_parseTimer = nullptr;

  // Timer interval to trigger a new fast parse.
  int m_fastParseInterval = 50;

  // Managed by QObject.
  QTimer *m_fastParseTimer = nullptr;

  // Managed by QObject.
  md::MarkdownParser *m_parser = nullptr;

  QSharedPointer<MarkdownHighlighterResult> m_result;

  QSharedPointer<MarkdownHighlighterFastResult> m_fastResult;

  // Block range of fast parse, inclusive.
  QPair<int, int> m_fastParseBlocks = {-1, -1};

  // Blocks have only one format set which occupies the whole block.
  QSet<int> m_singleFormatBlocks;

  QSharedPointer<Theme> m_theme;

  // Highlight styles of size pmh_NUM_LANG_TYPES.
  // Index by pmh_element_type.
  QVector<QTextCharFormat> m_styles;

  // Time since last content change.
  QElapsedTimer m_contentChangeTime;

  bool m_notifyHighlightComplete = false;
  bool m_syntaxConcealmentEnabled = false;

  // Managed by QObject.
  QTimer *m_rehighlightTimer = nullptr;

  // Managed by QObject.
  QTimer *m_scrollRehighlightTimer = nullptr;

  // Block number of those blocks which possible contains previewed image.
  QSet<int> m_possiblePreviewBlocks;

  ContentsChange m_lastContentsChange;
};
} // namespace vte

#endif // MARKDOWNHIGHLIGHTER_H

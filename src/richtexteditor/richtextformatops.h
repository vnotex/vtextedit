#ifndef RICHTEXTFORMATOPS_H
#define RICHTEXTFORMATOPS_H

#include <QColor>
#include <QPair>
#include <QString>
#include <Qt>

#include <QTextTable>
#include <vtextedit/vrichtexteditor.h>

namespace vte {
class Theme;
class VTextEdit;
// Stateless QTextCursor-based rich-text editing operations.
// All mutating operations are no-ops when p_textEdit is read-only and wrap
// multi-step edits in a single beginEditBlock()/endEditBlock() for Undo/Redo.
class RichTextFormatOps {
public:
  RichTextFormatOps() = delete;

  // Inline formatting.
  static void toggleBold(VTextEdit *p_textEdit);
  static void toggleItalic(VTextEdit *p_textEdit);
  static void toggleUnderline(VTextEdit *p_textEdit);
  static void toggleStrikethrough(VTextEdit *p_textEdit);
  static void toggleInlineCode(VTextEdit *p_textEdit, const Theme *p_theme = nullptr);
  static void setTextColor(VTextEdit *p_textEdit, const QColor &p_color);
  static void setBackgroundColor(VTextEdit *p_textEdit, const QColor &p_color);
  static void setFontFamily(VTextEdit *p_textEdit, const QString &p_family);
  static void setFontPointSize(VTextEdit *p_textEdit, qreal p_pointSize);
  static void mergeCharFormat(VTextEdit *p_textEdit, const QTextCharFormat &p_format);
  static void clearFormatting(VTextEdit *p_textEdit, const Theme *p_theme = nullptr);

  // Block formatting.
  static void setHeadingLevel(VTextEdit *p_textEdit, int p_level);
  static void setAlignment(VTextEdit *p_textEdit, Qt::Alignment p_alignment);
  static void toggleList(VTextEdit *p_textEdit, QTextListFormat::Style p_style);
  static void toggleTaskList(VTextEdit *p_textEdit, bool p_checked);
  static void indentBlock(VTextEdit *p_textEdit);
  static void outdentBlock(VTextEdit *p_textEdit);
  static void toggleBlockquote(VTextEdit *p_textEdit, const Theme *p_theme = nullptr);
  static void insertHorizontalRule(VTextEdit *p_textEdit);

  // Code blocks.
  static void toggleCodeBlock(VTextEdit *p_textEdit, const QString &p_language,
                              const Theme *p_theme = nullptr, bool p_lineWrap = false);
  static void setCodeBlockLanguage(VTextEdit *p_textEdit, const QString &p_language,
                                   const Theme *p_theme = nullptr);
  static bool setCodeBlockLanguageAtBlock(VTextEdit *p_textEdit, const QTextBlock &p_block,
                                          const QString &p_language,
                                          const Theme *p_theme = nullptr);
  // Normalize top/bottom outer margins of contiguous same-language code-block
  // groups in [p_firstBlock, p_lastBlock] (expanded to full groups + immediate
  // adjacent code-block neighbors). Pass p_joinPreviousEditBlock=true when
  // running inside a contentsChange handler after a user edit so normalization
  // joins the originating undo step instead of creating a separate one.
  static void normalizeCodeBlockMargins(QTextDocument *p_doc, int p_firstBlock, int p_lastBlock,
                                        const Theme *p_theme = nullptr,
                                        bool p_joinPreviousEditBlock = false);
  // Links.
  static void insertOrUpdateLink(VTextEdit *p_textEdit, const QString &p_url, const QString &p_text,
                                 const Theme *p_theme = nullptr);
  static void removeLink(VTextEdit *p_textEdit, const Theme *p_theme = nullptr);
  static void stripLinkFormatting(QTextCharFormat &p_format, const Theme *p_theme = nullptr);
  static QString linkAtCursor(const VTextEdit *p_textEdit);

  // Images.
  static void insertImage(VTextEdit *p_textEdit, const QString &p_src, const QString &p_alt,
                          int p_width, int p_height);
  static bool resizeImageAtCursor(VTextEdit *p_textEdit, int p_width, int p_height);
  static RichTextImageInfo imageAtCursor(const VTextEdit *p_textEdit);

  // Tables.
  static void insertTable(VTextEdit *p_textEdit, int p_rows, int p_cols);
  static void insertTableRow(VTextEdit *p_textEdit, bool p_after);
  static void removeTableRow(VTextEdit *p_textEdit);
  static bool canMoveTableRow(const QTextTable *p_table, int p_row, int p_delta);
  static void moveTableRow(VTextEdit *p_textEdit, int p_delta);
  static void insertTableColumn(VTextEdit *p_textEdit, bool p_after);
  static void removeTableColumn(VTextEdit *p_textEdit);
  static bool canMoveTableColumn(const QTextTable *p_table, int p_column, int p_delta);
  static void moveTableColumn(VTextEdit *p_textEdit, int p_delta);
  static QPair<int, int> selectedTableRowRange(const QTextTable *p_table,
                                               const QTextCursor &p_cursor);
  static QPair<int, int> selectedTableColumnRange(const QTextTable *p_table,
                                                  const QTextCursor &p_cursor);
  static bool canCopyTableRows(const QTextTable *p_table, int p_startRow, int p_rowCount);
  static bool canCutTableRows(const QTextTable *p_table, int p_startRow, int p_rowCount);
  static bool canPasteTableRowsAt(const QTextTable *p_table, int p_insertRow);
  static int clipboardTableRowCount();
  static bool copyTableRows(const VTextEdit *p_textEdit);
  static void cutTableRows(VTextEdit *p_textEdit);
  static void pasteTableRows(VTextEdit *p_textEdit, bool p_after, const Theme *p_theme = nullptr);
  static bool canCopyTableColumns(const QTextTable *p_table, int p_startCol, int p_colCount);
  static bool canCutTableColumns(const QTextTable *p_table, int p_startCol, int p_colCount);
  static bool canPasteTableColumnsAt(const QTextTable *p_table, int p_insertCol);
  static int clipboardTableColumnCount();
  static bool copyTableColumns(const VTextEdit *p_textEdit);
  static void cutTableColumns(VTextEdit *p_textEdit);
  static void pasteTableColumns(VTextEdit *p_textEdit, bool p_after,
                                const Theme *p_theme = nullptr);
  static void resizeTable(VTextEdit *p_textEdit, int p_rows, int p_cols);
  static void mergeTableCells(VTextEdit *p_textEdit);
  static void splitTableCell(VTextEdit *p_textEdit);
  static void deleteTable(VTextEdit *p_textEdit);
  static bool isInTable(const VTextEdit *p_textEdit);
  static bool isTableColumnSpanned(const QTextTable *p_table, int p_column);
  static Qt::Alignment tableColumnAlignment(const QTextTable *p_table, int p_column);
  static void setTableColumnAlignment(VTextEdit *p_textEdit, int p_column,
                                      Qt::Alignment p_alignment);
  static QString tableToHtml(const QTextTable *p_table);
  // State query.
  static RichTextFormatState formatState(const VTextEdit *p_textEdit);
};
} // namespace vte

#endif // RICHTEXTFORMATOPS_H

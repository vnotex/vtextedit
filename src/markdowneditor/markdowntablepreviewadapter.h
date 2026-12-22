#ifndef VTE_MARKDOWNTABLEPREVIEWADAPTER_H
#define VTE_MARKDOWNTABLEPREVIEWADAPTER_H

#include "markdowntableserializer.h"
#include <tablepreview/tablepreviewmodel.h>
#include <vtextedit/markdownhighlighterdata.h>

namespace vte {
class TablePreviewDocument;
class VTextEdit;
enum class TypeAction;

// The Markdown binding additionally tracks container prefixes and the one-way
// transition from a pipe table to HTML. The document owns the live grid.
class MarkdownTablePreviewAdapter {
public:
  static int normalizedColumnCount(const TablePreview &p_table);
  TableGrid bind(const QSharedPointer<const TablePreview> &p_table);

  PreviewTableSyntax syntax() const { return m_syntax; }
  bool isMarkdownBacked() const { return m_markdownBacked; }
  bool canChangeSpans() const;
  bool isRoundTrippable(const TablePreviewDocument &p_document) const;
  void insertRow(int p_row, const QString &p_rowTag = QString());
  void removeRow(int p_row);
  void swapRows(int p_rowA, int p_rowB);
  void setColumnCount(int p_count) { m_declaredColumnCount = p_count; }
  void merged();
  const QVector<QString> &rowTags() const { return m_rowTags; }

  QString serialize(const TablePreviewDocument &p_document, bool p_align, int p_parseOptions) const;
  QString copySource(const TablePreviewDocument &p_document, bool p_align,
                     int p_parseOptions) const;
  bool canSerializeHtmlGrid(const TableGrid &p_grid, int p_parseOptions,
                            const QVector<QString> &p_prospectiveRowTags = {}) const;
  QString copyHtml(const TablePreviewDocument &p_document, int p_parseOptions) const;

  // Keep parser results alongside the resolved syntax so theme changes can
  // recolour live cells without re-parsing, including foreground overlays.
  struct Highlights {
    QVector<md::HLUnit> m_units;
    QVector<md::HLUnitStyle> m_overlays;
    TableCellSyntax parse(const QString &p_source, int p_parseOptions,
                          const QVector<QTextCharFormat> &p_styles,
                          bool p_collectConcealSyntax = false);
    QVector<PreviewFormatRun> resolve(const QVector<QTextCharFormat> &p_styles) const;
  };
  static void format(VTextEdit *p_edit, TypeAction p_action);

private:
  QString serializeHtml(const TableGrid &p_grid, int p_parseOptions) const;

  PreviewTableSyntax m_syntax = PreviewTableSyntax::Markdown;
  bool m_markdownBacked = true;
  int m_declaredColumnCount = 0;
  QVector<QString> m_rowPrefixes;
  QString m_delimiterPrefix;
  QString m_openTag;
  QVector<QString> m_rowTags;
};
} // namespace vte

#endif

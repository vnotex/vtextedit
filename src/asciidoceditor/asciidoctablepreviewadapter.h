#ifndef VTE_ASCIIDOCTABLEPREVIEWADAPTER_H
#define VTE_ASCIIDOCTABLEPREVIEWADAPTER_H

#include "asciidoctableserializer.h"

#include <tablepreview/tablepreviewadapter.h>
#include <vtextedit/vasciidoceditor.h>

namespace vte {
class SyntaxHighlighting;
class TablePreviewWidget;

class AsciiDocTablePreviewAdapter final : public TablePreviewAdapter {
public:
  AsciiDocTablePreviewAdapter(const AsciiDocDocumentPtr &p_document, const adoc::Block &p_block,
                              const AsciiDocEditorConfig &p_config);

  const TableGrid &grid() const override { return m_serializer.grid(); }
  int start() const { return m_serializer.start(); }
  int end() const { return m_serializer.end(); }
  QString expectedSource() const override { return m_serializer.source(); }
  QString serialize(const TableGrid &p_grid) const override {
    return m_serializer.serialize(p_grid);
  }
  QString copySource(const TableGrid &p_grid) const override {
    return m_serializer.copySource(p_grid);
  }
  QString copyHtml(const TableGrid &p_grid) const override { return m_serializer.copyHtml(p_grid); }
  TableCellSyntax syntax(const QString &p_text) const override;

  void refreshPreviews(TablePreviewWidget *p_widget) const;
  bool handleAction(TablePreviewWidget *p_widget, AsciiDocAction p_action,
                    const QVariant &p_data) const;

private:
  void scanResources(const QString &p_text, TableCellSyntax &p_syntax) const;

  AsciiDocTableSerializer m_serializer;
  QSharedPointer<const AsciiDocDocument::Data> m_data;
  QSharedPointer<SyntaxHighlighting> m_highlighter;
  decltype(AsciiDocEditorConfig::m_imageReader) m_imageReader;
  decltype(AsciiDocEditorConfig::m_stemRenderer) m_stemRenderer;
  mutable bool m_refreshing = false;
};
} // namespace vte

#endif

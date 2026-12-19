#ifndef VTE_ASCIIDOCTABLEPREVIEWADAPTER_H
#define VTE_ASCIIDOCTABLEPREVIEWADAPTER_H

#include "asciidoctableserializer.h"

#include <tablepreview/tablepreviewadapter.h>
#include <vtextedit/vasciidoceditor.h>

namespace vte {
namespace adoc {
void appendInlineConcealment(QStringView p_source, const InlineSpan &p_span, bool p_hideSyntax,
                             bool p_includePassiveLinkUrl, md::ConcealRanges &p_ranges);
} // namespace adoc

class TablePreviewWidget;

class AsciiDocTablePreviewAdapter final : public TablePreviewAdapter {
public:
  AsciiDocTablePreviewAdapter(const AsciiDocDocumentPtr &p_document, const adoc::Block &p_block,
                              const AsciiDocEditorConfig &p_config, int p_zoom);

  const TableGrid &grid() const override { return m_serializer.grid(); }
  int start() const { return m_serializer.start(); }
  int end() const { return m_serializer.end(); }
  QString expectedSource() const override { return m_serializer.source(); }
  bool matches(const AsciiDocDocumentPtr &p_document, const adoc::Block &p_block) const {
    return sameAttributes(p_document) && m_serializer.matches(*p_document, p_block);
  }
  bool sameAttributes(const AsciiDocDocumentPtr &p_document) const;
  QString serialize(const TableGrid &p_grid) const override {
    return m_serializer.serialize(p_grid);
  }
  QString copySource(const TableGrid &p_grid) const override {
    return m_serializer.copySource(p_grid);
  }
  QString copyHtml(const TableGrid &p_grid) const override { return m_serializer.copyHtml(p_grid); }
  TableCellSyntax syntax(const QString &p_text) const override;
  std::optional<adoc::InlineSpan> referenceAt(const QString &p_text, int p_offset) const;

  void reuseResources(const AsciiDocTablePreviewAdapter &p_previous);
  bool hasMissingPreviews() const { return m_missingPreviews; }
  void refreshPreviews(TablePreviewWidget *p_widget) const;
  bool handleAction(TablePreviewWidget *p_widget, AsciiDocAction p_action,
                    const QVariant &p_data) const;

private:
  void bindAttributes(const AsciiDocDocumentPtr &p_document);

  AsciiDocTableSerializer m_serializer;
  QSharedPointer<const AsciiDocDocument::TableAttributes> m_attributes;
  QSharedPointer<const Theme> m_theme;
  int m_zoom;
  decltype(AsciiDocEditorConfig::m_imageReader) m_imageReader;
  decltype(AsciiDocEditorConfig::m_stemRenderer) m_stemRenderer;
  decltype(AsciiDocEditorConfig::m_typedStemRenderer) m_typedStemRenderer;
  // Only successful results referenced by the last live grid. The host never
  // transfers this cache across renderer configuration changes or document loads.
  enum class ResourceKind { Image, Tex, AsciiMath };
  using Resources = QHash<QPair<ResourceKind, QString>, QPixmap>;
  mutable Resources m_resources;
  mutable bool m_missingPreviews = false;
  mutable bool m_refreshing = false;
};
} // namespace vte

#endif

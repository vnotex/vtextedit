#ifndef VTE_ASCIIDOCTABLESERIALIZER_H
#define VTE_ASCIIDOCTABLESERIALIZER_H

#include <tablepreview/tablepreviewmodel.h>
#include <vtextedit/asciidocdocument.h>

namespace vte {
class AsciiDocTableSerializer {
public:
  explicit AsciiDocTableSerializer(const AsciiDocDocumentPtr &p_document,
                                   const adoc::Block &p_block);

  const TableGrid &grid() const { return m_grid; }
  int start() const { return m_start; }
  int end() const { return m_start + int(m_source.size()); }
  QString source() const { return m_source; }
  bool matches(const AsciiDocDocument &p_document, const adoc::Block &p_block) const;
  QString serialize(const TableGrid &p_grid) const;
  QString copySource(const TableGrid &p_grid) const;
  QString copyHtml(const TableGrid &p_grid) const;

private:
  // Each origin's opaque tag indexes its original field. Offsets are relative
  // to m_source and stay valid across any number of unacknowledged edits.
  struct Field {
    int m_spec;
    int m_pipe;
    int m_start;
    int m_end;
    int m_limit;
    QPoint m_span;
  };

  bool mapFields();
  QString editedSource(const TableGrid &p_grid) const;
  QString reshapedSource(const TableGrid &p_grid) const;
  void writeColumns(QString &p_source, const TableGrid &p_grid) const;

  TableGrid m_grid;
  QVector<Field> m_fields;
  QString m_source;
  // Attributes needed to validate a standalone fragment but outside the edit.
  QString m_context;
  int m_start = 0;
  int m_bodyStart = 0;
  int m_bodyEnd = 0;
  int m_colsStart = -1;
  int m_colsLength = 0;
  bool m_quotedColumns = false;
  bool m_headerSeparator = false;
  bool m_standalone = false;
  bool m_decorated = false;
};
} // namespace vte

#endif

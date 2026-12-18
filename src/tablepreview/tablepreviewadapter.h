#ifndef VTE_TABLEPREVIEWADAPTER_H
#define VTE_TABLEPREVIEWADAPTER_H

#include "tablepreviewmodel.h"

namespace vte {
class TablePreviewAdapter {
public:
  virtual ~TablePreviewAdapter() = default;
  virtual QString expectedSource() const = 0;
  virtual const TableGrid &grid() const = 0;
  // Empty output refuses a source change. Clipboard serialization may still be
  // supported when the authored table cannot be rewritten.
  virtual QString serialize(const TableGrid &p_grid) const = 0;
  virtual QString copySource(const TableGrid &p_grid) const = 0;
  virtual QString copyHtml(const TableGrid &p_grid) const = 0;
  virtual TableCellSyntax syntax(const QString &p_text) const = 0;
};
} // namespace vte

#endif

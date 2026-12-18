#ifndef VTEXTEDIT_ASCIIDOCDOCUMENT_H
#define VTEXTEDIT_ASCIIDOCDOCUMENT_H

#include "vtextedit_export.h"

#include <QMetaType>
#include <QSharedPointer>
#include <QStringList>
#include <QVector>

namespace vte {
namespace adoc {
// Positions are half-open UTF-16 offsets in source(). Lines are zero-based and inclusive.
struct HeadingInfo {
  QString m_title;
  QString m_id;
  int m_level = 0;
  int m_line = 0;
  int m_start = 0;
  int m_end = 0;
  bool m_documentTitle = false;
};

enum class BlockKind {
  Section,
  List,
  Source,
  Literal,
  Example,
  Sidebar,
  Quote,
  Admonition,
  Table,
  Image,
  Stem,
  Passthrough,
  Paragraph,
  Open,
  Comment
};

struct TableCell {
  QString m_text;
  int m_colSpan = 1;
  int m_rowSpan = 1;
};

struct Block {
  BlockKind m_kind = BlockKind::Paragraph;
  int m_firstLine = 0;
  int m_lastLine = 0;
  int m_start = 0;
  int m_end = 0;
  int m_level = 0;
  QString m_language;
  QString m_target;
  // For delimited blocks these exclude both delimiter lines.
  int m_bodyStart = 0;
  int m_bodyEnd = 0;
  QVector<QVector<TableCell>> m_rows;
  int m_headerRows = 0;
};

enum class InlineKind { Link, Image, Xref, Attribute, Markup, Stem, Anchor };

struct InlineSpan {
  InlineKind m_kind = InlineKind::Markup;
  int m_start = 0;
  int m_end = 0;
  int m_bodyStart = 0;
  int m_bodyEnd = 0;
  // Resolved destination or reference name. Use the body range for the authored spelling.
  QString m_target;
};
} // namespace adoc

class AsciiDocDocument;
class AsciiDocEditorPrivate;
using AsciiDocDocumentPtr = QSharedPointer<const AsciiDocDocument>;

class VTEXTEDIT_EXPORT AsciiDocDocument {
public:
  // In-memory secure mode. No includes or external resources are read.
  static AsciiDocDocumentPtr parse(QString p_source);
  ~AsciiDocDocument();

  const QString &source() const;
  const QVector<adoc::HeadingInfo> &headings() const;
  const QVector<adoc::Block> &blocks() const;
  const QVector<adoc::InlineSpan> &inlines() const;
  const QStringList &diagnostics() const;
  bool isVerbatim(int p_line) const;
  // An anchor/section ID or an attribute name enclosed in braces. -1 if unresolved.
  int targetPosition(const QString &p_id) const;

  // Embedded HTML, not sanitized. A null string means failure. Metadata-only editor
  // snapshots reparse on demand; requestDocument() supplies a tree-backed snapshot.
  QString renderHtml() const;

private:
  friend class AsciiDocEditorPrivate;
  friend class AsciiDocTablePreviewAdapter;
  friend class AsciiDocParser;
  struct TableAttributes;
  static AsciiDocDocumentPtr parseWithCache(QString p_source,
                                            const AsciiDocDocumentPtr &p_previous);
  struct Data;
  struct Tree;
  AsciiDocDocument(QSharedPointer<const Data> p_data, QSharedPointer<const Tree> p_tree);
  AsciiDocDocumentPtr metadataOnly() const;
  Q_DISABLE_COPY(AsciiDocDocument)

  const QSharedPointer<const Data> m_data;
  const QSharedPointer<const Tree> m_tree;
};
} // namespace vte

Q_DECLARE_METATYPE(vte::AsciiDocDocumentPtr)
Q_DECLARE_METATYPE(vte::adoc::HeadingInfo)

#endif

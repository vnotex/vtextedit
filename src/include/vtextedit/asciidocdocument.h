#ifndef VTEXTEDIT_ASCIIDOCDOCUMENT_H
#define VTEXTEDIT_ASCIIDOCDOCUMENT_H

#include "syntaxhighlighting.h"
#include "vtextedit_export.h"

#include <QJsonArray>
#include <QMetaType>
#include <QSharedPointer>
#include <QStringList>
#include <QVector>

namespace vte {
namespace adoc {
struct Highlight;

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
  // Explicit listing language, or the style for a style-only listing such as [mermaid].
  QString m_language;
  QString m_target;
  // For delimited blocks these exclude both delimiter lines.
  int m_bodyStart = 0;
  int m_bodyEnd = 0;
  QVector<QVector<TableCell>> m_rows;
  int m_headerRows = 0;
  bool m_asciiMath = false; // STEM dialect after resolving the document default.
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
  bool m_asciiMath = false;
};

// One emitted AsciiDoc link, cross-reference or image (not authored raw HTML).
struct HtmlResource {
  InlineKind m_kind = InlineKind::Link;
  QString m_target; // Same attribute/imagesdir resolution as the editor.
  QString m_url;    // DOM destination after local heading-ID remapping.
  int m_line = -1;  // Zero-based source line of the owning block, or -1 if unmapped.
};
} // namespace adoc

struct AsciiDocHtmlOptions {
  bool m_includeDocumentTitle = true;
  bool m_headingAnchors = true;
  bool m_sourcePositions = true;
  bool m_mathEnabled = true;

  // Empty or one entry per headings() record, including an omitted title.
  // Empty entries use the native ID. Nonempty IDs must not contain whitespace or NUL.
  QStringList m_headingIds;

  // Resolve on the host before dispatch. An invalid snapshot leaves highlighting
  // to the viewer. Diagrams always keep their literal source for the host renderer.
  SyntaxHighlighting::ThemeSnapshot m_syntaxTheme;
  QStringList m_diagramLanguages = {
      QStringLiteral("plantuml"), QStringLiteral("puml"),     QStringLiteral("pu"),
      QStringLiteral("mermaid"),  QStringLiteral("mmd"),      QStringLiteral("flowchart"),
      QStringLiteral("flow"),     QStringLiteral("graphviz"), QStringLiteral("dot"),
      QStringLiteral("gv"),       QStringLiteral("latex"),    QStringLiteral("tex"),
      QStringLiteral("ltx"),      QStringLiteral("typst"),    QStringLiteral("typ"),
      QStringLiteral("wavedrom"), QStringLiteral("wavejson")};
};

struct AsciiDocHtmlResult {
  QString m_html; // Null on failure. An empty fragment is valid.
  QString m_styleSheet;
  QStringList m_headingIds; // Effective IDs in headings() order; omitted title has an empty ID.
  QVector<adoc::HtmlResource> m_resources;
  QJsonArray m_commentRuns;
};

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
  // Same order and disambiguation as renderHtml(AsciiDocHtmlOptions{}), without rendering.
  QStringList effectiveHeadingIds() const;
  // Expanded imagesdir, without adding a separator or resolving against a filesystem base.
  QString imagesDir() const;
  const QVector<adoc::Block> &blocks() const;
  const QVector<adoc::InlineSpan> &inlines() const;
  const QStringList &diagnostics() const;
  bool isVerbatim(int p_line) const;
  // An anchor/section ID or an attribute name enclosed in braces. -1 if unresolved.
  int targetPosition(const QString &p_id) const;
  QJsonArray commentRuns() const;

  // Embedded HTML, not sanitized. A null string means failure. Metadata-only editor
  // snapshots reparse on demand; requestDocument() supplies a tree-backed snapshot.
  QString renderHtml() const;

  // Viewer fragment and sidecars, independent of the editor and other render calls.
  // Sanitize the fragment and authorize URLs before inserting it into a live view.
  AsciiDocHtmlResult renderHtml(const AsciiDocHtmlOptions &p_options) const;

private:
  friend class AsciiDocEditorPrivate;
  friend class AsciiDocHighlighter;
  const QVector<adoc::Highlight> &highlights() const;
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

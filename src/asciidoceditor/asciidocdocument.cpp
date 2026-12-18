#include <vtextedit/asciidocdocument.h>

#include "asciidoctablepreviewadapter.h"

#include <html5.hpp>
#include <parser.hpp>

#include <QBitArray>
#include <QHash>
#include <QUrl>

#include <algorithm>
#include <limits>

using namespace vte;
namespace aq = asciiquack;

namespace {
std::shared_ptr<const aq::Document> parseNative(const std::string &p_source) {
  aq::ParseOptions options;
  options.safe_mode = aq::SafeMode::Secure;
  options.sourcemap = true;
  auto doc = aq::Parser::parse_string(p_source, options);
  // Output mode is host policy, not an attribute the note can unset.
  doc->set_attr("embedded", "");
  return doc;
}

QString destination(const aq::Document::AttrMap &p_attributes, const std::string &p_target,
                    bool p_image) {
  const auto expand = [&p_attributes](const std::string &p_value) {
    return QString::fromStdString(aq::sub_attributes(p_value, p_attributes, false));
  };
  auto target = expand(p_target);
  if (p_image && !target.isEmpty() && !target.startsWith('/') && !target.startsWith(":/") &&
      QUrl(target).isRelative()) {
    const auto it = p_attributes.find("imagesdir");
    if (it == p_attributes.end() || it->second.empty()) {
      return target;
    }
    auto dir = expand(it->second);
    if (!dir.isEmpty() && !dir.endsWith('/')) {
      dir += '/';
    }
    target.prepend(dir);
  }
  return target;
}

void appendRows(adoc::Block &p_block, const std::vector<aq::TableRow> &p_rows) {
  for (const auto &row : p_rows) {
    auto &cells = p_block.m_rows.emplaceBack();
    cells.reserve(row.cells().size());
    for (const auto &cell : row.cells()) {
      cells.append({QString::fromStdString(cell->source()), cell->colspan(), cell->rowspan()});
    }
  }
}

adoc::InlineKind inlineKind(aq::InlineKind p_kind) {
  switch (p_kind) {
  case aq::InlineKind::Link:
    return adoc::InlineKind::Link;
  case aq::InlineKind::Image:
    return adoc::InlineKind::Image;
  case aq::InlineKind::Xref:
    return adoc::InlineKind::Xref;
  case aq::InlineKind::Attribute:
    return adoc::InlineKind::Attribute;
  case aq::InlineKind::Markup:
    return adoc::InlineKind::Markup;
  case aq::InlineKind::Stem:
    return adoc::InlineKind::Stem;
  case aq::InlineKind::Anchor:
    return adoc::InlineKind::Anchor;
  }
  Q_UNREACHABLE();
}
} // namespace

struct AsciiDocDocument::Tree {
  std::shared_ptr<const aq::Document> m_document;
};

struct AsciiDocDocument::TableAttributes {
  aq::Document::AttrMap m_values;
};

struct AsciiDocDocument::Data {
  QString m_source;
  QVector<adoc::HeadingInfo> m_headings;
  QVector<adoc::Block> m_blocks;
  QVector<adoc::InlineSpan> m_inlines;
  QHash<QString, int> m_targets;
  QBitArray m_verbatim;
  QStringList m_diagnostics;
  // A line without spans can also be a cache hit, but only if it was scanned.
  QBitArray m_scanned;
  QSharedPointer<const TableAttributes> m_attributes;

  void addTarget(const QString &p_id, int p_position) {
    if (!p_id.isEmpty()) {
      auto result = m_targets.tryEmplace(p_id, p_position);
      if (!result.inserted && result.iterator.value() != p_position) {
        result.iterator.value() = -1;
      }
    }
  }

  template <typename Consumer>
  static void scanLine(std::string_view p_line, int p_offset, Consumer p_consume) {
    // The scanner emits ordered, disjoint byte spans. Convert each gap/run once,
    // including non-BMP characters before and inside the reference.
    size_t byte = 0;
    auto position = [&](size_t p_end) {
      while (byte < p_end) {
        const auto c = static_cast<unsigned char>(p_line[byte++]);
        if ((c & 0xc0) != 0x80) {
          p_offset += c >= 0xf0 ? 2 : 1;
        }
      }
      return p_offset;
    };
    for (const auto &token : aq::scan_inline_spans(p_line)) {
      if (token.start < byte || token.start > token.body_start ||
          token.body_start > token.body_end || token.body_end > token.end ||
          token.end > p_line.size()) {
        continue;
      }
      adoc::InlineSpan span;
      span.m_kind = inlineKind(token.kind);
      span.m_start = position(token.start);
      span.m_bodyStart = position(token.body_start);
      span.m_bodyEnd = position(token.body_end);
      span.m_end = position(token.end);
      p_consume(span, p_line.substr(token.body_start, token.body_end - token.body_start));
    }
  }

  void project(const aq::Document &p_doc, const std::string &p_utf8, const Data *p_previous) {
    using Kind = adoc::BlockKind;
    using Context = aq::BlockContext;
    QVector<int> starts{0};
    for (int i = 0; i < m_source.size(); ++i) {
      if (m_source.at(i) == '\n') {
        starts.append(i + 1);
      }
    }
    const int count = static_cast<int>(starts.size());
    starts.append(static_cast<int>(m_source.size()) + 1);
    auto end = [&](int p_line) { return starts[p_line + 1] - 1; };
    auto line = [&](int p_line) {
      return QStringView(m_source).sliced(starts[p_line], end(p_line) - starts[p_line]);
    };
    auto valid = [count](aq::SourceRange p_range) {
      return p_range.first > 0 && p_range.first <= p_range.last && p_range.last <= count;
    };
    m_verbatim.resize(count);
    m_scanned.resize(count);
    auto &prose = m_scanned;
    const auto title = p_doc.source_range();
    if (valid(title)) {
      m_headings.append({QString::fromStdString(p_doc.doctitle()),
                         {},
                         0,
                         title.first - 1,
                         starts[title.first - 1],
                         end(title.last - 1),
                         true});
      prose.setBit(title.first - 1);
    }
    for (const auto &attr : p_doc.attribute_lines()) {
      if (attr.second > 0 && attr.second <= count) {
        addTarget('{' + QString::fromStdString(attr.first) + '}', starts[attr.second - 1]);
      }
    }
    for (const auto &warning : p_doc.diagnostics()) {
      m_diagnostics.append(QString::fromStdString(warning));
    }
    auto append = [&](aq::SourceRange p_range) -> adoc::Block & {
      auto &b = m_blocks.emplaceBack();
      b.m_firstLine = p_range.first - 1;
      b.m_lastLine = p_range.last - 1;
      b.m_start = b.m_bodyStart = starts[b.m_firstLine];
      b.m_end = b.m_bodyEnd = end(b.m_lastLine);
      return b;
    };
    for (const auto range : p_doc.comments()) {
      if (valid(range)) {
        append(range).m_kind = Kind::Comment;
        m_verbatim.fill(true, range.first - 1, range.last);
      }
    }

    QVector<const aq::Block *> pending;
    auto enqueue = [&pending](const auto &p_children) {
      for (auto it = p_children.rbegin(); it != p_children.rend(); ++it) {
        pending.append(it->get());
      }
    };
    enqueue(p_doc.blocks());
    while (!pending.isEmpty()) {
      const auto *node = pending.takeLast();
      enqueue(node->blocks());
      if (const auto *list = dynamic_cast<const aq::List *>(node)) {
        enqueue(list->items());
      }
      const auto range = node->source_range();
      if (!valid(range)) {
        continue;
      }
      const int first = range.first - 1;
      const int last = range.last - 1;
      addTarget(QString::fromStdString(node->id()), starts[first]);
      auto &b = append(range);
      bool delimited = false;
      switch (node->context()) {
      case Context::Section: {
        b.m_kind = Kind::Section;
        b.m_level = static_cast<const aq::Section *>(node)->level();
        m_headings.append({QString::fromStdString(node->title()),
                           QString::fromStdString(node->id()), b.m_level, first, b.m_start,
                           end(first), false});
        prose.setBit(first);
        break;
      }
      case Context::Listing:
        b.m_kind = Kind::Source;
        b.m_language = QString::fromStdString(node->has_attr("language") ? node->attr("language")
                                                                         : node->attr("2"));
        delimited = true;
        break;
      case Context::Literal:
        b.m_kind = Kind::Literal;
        delimited = line(first).startsWith(u"....");
        break;
      case Context::Pass:
        b.m_kind =
            node->style() == "stem" || node->style() == "latexmath" || node->style() == "asciimath"
                ? Kind::Stem
                : Kind::Passthrough;
        delimited = true;
        break;
      case Context::Image:
        b.m_kind = Kind::Image;
        b.m_target = destination(p_doc.attributes(), node->attr("target"), true);
        break;
      case Context::Table: {
        b.m_kind = Kind::Table;
        delimited = true;
        const auto *table = static_cast<const aq::Table *>(node);
        appendRows(b, table->head_rows());
        b.m_headerRows = static_cast<int>(b.m_rows.size());
        appendRows(b, table->body_rows());
        appendRows(b, table->foot_rows());
        break;
      }
      case Context::Admonition:
        b.m_kind = Kind::Admonition;
        b.m_target = QString::fromStdString(node->attr("name"));
        delimited = node->content_model() == aq::ContentModel::Compound;
        if (!delimited) {
          prose.fill(true, first, last + 1);
          // [NOTE] on the previous line contributes no prefix to this paragraph.
          const auto text = line(first);
          const auto length = b.m_target.size();
          if (length > 0 && text.size() > length && text[length] == ':' &&
              text.startsWith(b.m_target, Qt::CaseInsensitive)) {
            b.m_bodyStart += static_cast<int>(length) + 1;
          }
        }
        break;
      case Context::Ulist:
      case Context::Olist:
      case Context::Dlist:
      case Context::Colist:
        b.m_kind = Kind::List;
        break;
      case Context::Paragraph:
        // Native ListItem also uses Paragraph, mapped only through its own text.
        b.m_kind = Kind::Paragraph;
        prose.fill(true, first, last + 1);
        break;
      case Context::Open:
        b.m_kind = Kind::Open;
        delimited = true;
        break;
      case Context::Example:
        b.m_kind = Kind::Example;
        delimited = true;
        break;
      case Context::Sidebar:
        b.m_kind = Kind::Sidebar;
        delimited = true;
        break;
      case Context::Verse:
      case Context::Quote:
        b.m_kind = Kind::Quote;
        delimited = true;
        break;
      default:
        m_blocks.removeLast();
        continue;
      }
      if (delimited) {
        b.m_bodyStart = first == last ? b.m_end : starts[first + 1];
        if (last > first && line(first) == line(last)) {
          b.m_bodyEnd = qMax(b.m_bodyStart, end(last - 1));
        }
      }
      if (b.m_kind == Kind::Literal || b.m_kind == Kind::Source || b.m_kind == Kind::Passthrough ||
          b.m_kind == Kind::Stem || b.m_kind == Kind::Table || node->context() == Context::Verse) {
        m_verbatim.fill(true, first, last + 1);
      }
    }
    // Both listing-token reconciliation and table context lookup walk source
    // order. The AST usually supplies it already, except for detached comments.
    const auto byStart = [](const auto &p_a, const auto &p_b) { return p_a.m_start < p_b.m_start; };
    if (!std::is_sorted(m_blocks.cbegin(), m_blocks.cend(), byStart)) {
      std::stable_sort(m_blocks.begin(), m_blocks.end(), byStart);
    }
    // The block parser always runs: an earlier directive or delimiter can change
    // the interpretation of every following line. Only reuse inline work when
    // both the physical line and its substitution environment are unchanged.
    if (p_previous && p_previous->m_attributes->m_values == p_doc.attributes()) {
      m_attributes = p_previous->m_attributes;
    } else {
      auto attributes = QSharedPointer<TableAttributes>::create();
      attributes->m_values = p_doc.attributes();
      m_attributes = std::move(attributes);
      p_previous = nullptr;
    }
    int prefix = 0;
    int suffix = count;
    int charDelta = 0;
    int lineDelta = 0;
    if (p_previous) {
      const QStringView old(p_previous->m_source);
      const QStringView text(m_source);
      charDelta = int(text.size() - old.size());
      lineDelta = count - int(p_previous->m_scanned.size());
      // Prefix slices include the newline. The final sentinel is one past
      // the new string, even when the old document was longer.
      while (prefix + 1 < count && starts[prefix + 1] <= old.size() &&
             text.sliced(starts[prefix], starts[prefix + 1] - starts[prefix]) ==
                 old.sliced(starts[prefix], starts[prefix + 1] - starts[prefix])) {
        ++prefix;
      }
      // Do not match a repeated line twice when a copy was inserted or deleted.
      while (suffix > prefix && suffix - lineDelta > prefix) {
        const int start = starts[suffix - 1] - charDelta;
        if (start < 0 || (start > 0 && old[start - 1] != '\n') ||
            old.sliced(start, line(suffix - 1).size()) != line(suffix - 1)) {
          break;
        }
        --suffix;
      }
    }
    qsizetype previousSpan = 0;
    const std::string_view bytes(p_utf8);
    size_t offset = 0;
    for (int i = 0; i < count; ++i) {
      const auto next = bytes.find('\n', offset);
      if (m_verbatim.testBit(i)) {
        prose.clearBit(i);
      }
      if (p_previous && prose.testBit(i) && (i < prefix || i >= suffix) &&
          p_previous->m_scanned.testBit(i < prefix ? i : i - lineDelta)) {
        const auto &spans = p_previous->m_inlines;
        const int delta = i < prefix ? 0 : charDelta;
        while (previousSpan < spans.size() && spans[previousSpan].m_start < starts[i] - delta) {
          ++previousSpan;
        }
        while (previousSpan < spans.size() && spans[previousSpan].m_start < end(i) - delta) {
          auto span = spans[previousSpan++];
          span.m_start += delta;
          span.m_end += delta;
          span.m_bodyStart += delta;
          span.m_bodyEnd += delta;
          if (span.m_kind == adoc::InlineKind::Anchor) {
            addTarget(span.m_target, span.m_start);
          }
          m_inlines.append(std::move(span));
        }
      } else if (prose.testBit(i)) {
        scanLine(bytes.substr(offset, next - offset), starts[i],
                 [&](adoc::InlineSpan &p_span, std::string_view p_body) {
                   using Inline = adoc::InlineKind;
                   if (p_span.m_kind != Inline::Markup && p_span.m_kind != Inline::Stem) {
                     p_span.m_target = destination(p_doc.attributes(), std::string(p_body),
                                                   p_span.m_kind == Inline::Image);
                     if (p_span.m_kind == Inline::Anchor) {
                       addTarget(p_span.m_target, p_span.m_start);
                     }
                   }
                   m_inlines.append(std::move(p_span));
                 });
      }
      offset = next + 1;
    }
  }
};

void AsciiDocTablePreviewAdapter::bindAttributes(const AsciiDocDocumentPtr &p_document) {
  m_attributes = p_document->m_data->m_attributes;
}

bool AsciiDocTablePreviewAdapter::sameAttributes(const AsciiDocDocumentPtr &p_document) const {
  return m_attributes == p_document->m_data->m_attributes;
}

void AsciiDocTablePreviewAdapter::scanResources(const QString &p_text,
                                                TableCellSyntax &p_syntax) const {
  if (!p_text.contains(u':')) {
    return;
  }
  const auto bytes = p_text.toUtf8();
  AsciiDocDocument::Data::scanLine(
      std::string_view(bytes.constData(), size_t(bytes.size())), 0,
      [&](const adoc::InlineSpan &p_span, std::string_view p_body) {
        if (p_span.m_kind == adoc::InlineKind::Image) {
          p_syntax.imageElements.append(
              {p_span.m_start, p_span.m_end,
               destination(m_attributes->m_values, std::string(p_body), true)});
        } else if (p_span.m_kind == adoc::InlineKind::Stem) {
          p_syntax.mathElements.append(
              {p_span.m_start, p_span.m_end,
               p_text.mid(p_span.m_bodyStart, p_span.m_bodyEnd - p_span.m_bodyStart)});
        }
      });
}

AsciiDocDocument::AsciiDocDocument(QSharedPointer<const Data> p_data,
                                   QSharedPointer<const Tree> p_tree)
    : m_data(std::move(p_data)), m_tree(std::move(p_tree)) {}

AsciiDocDocument::~AsciiDocDocument() = default;

AsciiDocDocumentPtr AsciiDocDocument::parse(QString p_source) {
  return parseWithCache(std::move(p_source), {});
}

AsciiDocDocumentPtr AsciiDocDocument::parseWithCache(QString p_source,
                                                     const AsciiDocDocumentPtr &p_previous) {
  if (p_source.size() >= std::numeric_limits<int>::max()) {
    return {};
  }
  if (p_source.contains('\r')) {
    p_source.replace(QStringLiteral("\r\n"), QStringLiteral("\n")).replace('\r', '\n');
  }
  try {
    auto data = QSharedPointer<Data>::create();
    data->m_source = std::move(p_source);
    const auto bytes = data->m_source.toStdString();
    auto tree = QSharedPointer<Tree>::create();
    tree->m_document = parseNative(bytes);
    if (p_previous && p_previous->source() == data->m_source) {
      return AsciiDocDocumentPtr(new AsciiDocDocument(p_previous->m_data, std::move(tree)));
    }
    data->project(*tree->m_document, bytes, p_previous ? p_previous->m_data.data() : nullptr);
    return AsciiDocDocumentPtr(new AsciiDocDocument(std::move(data), std::move(tree)));
  } catch (const std::exception &) {
    return {};
  }
}

AsciiDocDocumentPtr AsciiDocDocument::metadataOnly() const {
  return AsciiDocDocumentPtr(new AsciiDocDocument(m_data, {}));
}

const QString &AsciiDocDocument::source() const { return m_data->m_source; }
const QVector<adoc::HeadingInfo> &AsciiDocDocument::headings() const { return m_data->m_headings; }
const QVector<adoc::Block> &AsciiDocDocument::blocks() const { return m_data->m_blocks; }
const QVector<adoc::InlineSpan> &AsciiDocDocument::inlines() const { return m_data->m_inlines; }
const QStringList &AsciiDocDocument::diagnostics() const { return m_data->m_diagnostics; }
int AsciiDocDocument::targetPosition(const QString &p_id) const {
  return m_data->m_targets.value(p_id, -1);
}

bool AsciiDocDocument::isVerbatim(int p_line) const {
  return p_line >= 0 && p_line < m_data->m_verbatim.size() && m_data->m_verbatim.testBit(p_line);
}

QString AsciiDocDocument::renderHtml() const {
  try {
    const auto &doc = m_tree ? m_tree->m_document : parseNative(source().toStdString());
    const auto html = aq::Html5Converter().convert(*doc);
    return html.empty() ? QStringLiteral("") : QString::fromStdString(html);
  } catch (const std::exception &) {
    return {};
  }
}

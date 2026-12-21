#include <vtextedit/markdowndocument.h>

#include "cmarkadapter.h"

#include <QMutexLocker>
#include <QStringDecoder>
#include <QStringTokenizer>

#include <cmark_ctype.h>
#include <houdini.h>
#include <node.h>

#include <memory>
#include <utility>

namespace vte {
class MarkdownDocumentPrivate {
public:
  MarkdownDocumentPrivate(cmark_node *p_root, const QByteArray &p_source, int p_parseOptions,
                          const QVector<md::HeadingInfo> &p_headings)
      : m_root(p_root, cmark_node_free), m_source(p_source), m_parseOptions(p_parseOptions),
        m_headings(p_headings) {}

  const std::unique_ptr<cmark_node, decltype(&cmark_node_free)> m_root;
  const QByteArray m_source;
  const int m_parseOptions;
  const QVector<md::HeadingInfo> m_headings;
};

MarkdownDocument::MarkdownDocument(MarkdownDocumentPrivate *p_data) : d(p_data) {}
MarkdownDocument::~MarkdownDocument() = default;

MarkdownDocumentPtr MarkdownDocument::parse(const QByteArray &p_source, int p_parseOptions) {
  std::unique_ptr<cmark_node, decltype(&cmark_node_free)> root(
      cmark_parse_document(p_source.constData(), p_source.size(), p_parseOptions), cmark_node_free);
  if (!root) {
    return {};
  }
  std::unique_ptr<cmark_iter, decltype(&cmark_iter_free)> iter(cmark_iter_new(root.get()),
                                                               cmark_iter_free);
  if (!iter) {
    return {};
  }

  // Only headings need a source map at parse time.
  std::unique_ptr<LineOffsetTable> offsets;
  QVector<md::HeadingInfo> headings;
  md::HeadingRenderOrder headingOrder;
  cmark_event_type event;
  while ((event = cmark_iter_next(iter.get())) != CMARK_EVENT_DONE) {
    cmark_node *node = cmark_iter_get_node(iter.get());
    if (event != CMARK_EVENT_ENTER) {
      continue;
    }
    headingOrder.observe(node);
    if (cmark_node_get_type(node) != CMARK_NODE_HEADING) {
      continue;
    }
    if (!offsets) {
      offsets.reset(new LineOffsetTable(p_source));
    }
    int start = 0;
    int end = 0;
    if (cmarkNodeSpan(node, *offsets, start, end)) {
      headings.append(md::headingInfo(node, start, end, 0));
    }
  }
  headingOrder.finish(headings);
  return MarkdownDocumentPtr(new MarkdownDocument(
      new MarkdownDocumentPrivate(root.release(), p_source, p_parseOptions, headings)));
}

int MarkdownDocument::viewerParseOptions(bool p_htmlEnabled, bool p_linkifyEnabled) {
  return CMARK_OPT_VIEWER | CMARK_OPT_HASHTAGS | (p_htmlEnabled ? 0 : CMARK_OPT_HTML_AS_TEXT) |
         (p_linkifyEnabled ? CMARK_OPT_LINKIFY : 0);
}

const QByteArray &MarkdownDocument::source() const { return d->m_source; }
int MarkdownDocument::parseOptions() const { return d->m_parseOptions; }
const QVector<md::HeadingInfo> &MarkdownDocument::headings() const { return d->m_headings; }

QString MarkdownDocument::renderHtml(const QStringList &p_headingIds, bool p_autoBreaks,
                                     bool p_htmlEnabled) const {
  QVector<QByteArray> ids;
  ids.reserve(p_headingIds.size());
  QVector<const char *> pointers;
  pointers.reserve(p_headingIds.size());
  for (const auto &id : p_headingIds) {
    ids.append(id.toUtf8());
    pointers.append(ids.constLast().constData());
  }
  cmark_html_options options = {};
  options.options = p_autoBreaks ? CMARK_OPT_HARDBREAKS : 0;
  options.viewer = 1;
  options.render_raw_html = p_htmlEnabled;
  options.allow_file_links = 1;
  options.allow_svg_data_images = 1;
  options.heading_ids = pointers.constData();
  options.heading_count = static_cast<size_t>(pointers.size());
  char *html = cmark_render_html_with_options(d->m_root.get(), &options);
  if (!html) {
    return QString();
  }
  const QString result = *html ? QString::fromUtf8(html) : QStringLiteral("");
  cmark_get_default_mem_allocator()->free(html);
  return result;
}

namespace {
// Only the file's initial BOM is metadata. A U+FEFF at the beginning of an
// inline literal (including a decoded character reference) is content.
QString decodeUtf8(QByteArrayView p_bytes) {
  QStringDecoder decoder(QStringDecoder::Utf8,
                         QStringDecoder::Flag::ConvertInitialBom | QStringDecoder::Flag::Stateless);
  return decoder(p_bytes);
}

// A backslash escape consumes the LF without advancing cmark's inline
// subject line/column. Track these joined lines per paragraph. Apply any
// correction to a local copy only, never to the published tree.
struct EscapedBreaks {
  const cmark_node *block = nullptr;
  int line = 0;
  int omittedLines = 0;
  int joinedColumns = 0;

  void observe(const cmark_node *p_node, const LineOffsetTable &p_offsets, QStringView p_text) {
    if (p_node->type < CMARK_NODE_FIRST_INLINE) {
      block = p_node;
      line = p_node->content_start_line ? p_node->content_start_line : p_node->start_line;
      omittedLines = joinedColumns = 0;
    } else if (p_node->type == CMARK_NODE_LINEBREAK || p_node->type == CMARK_NODE_SOFTBREAK) {
      const int end = p_offsets.lineEndQCharOffset(line - 1);
      if (p_node->type == CMARK_NODE_LINEBREAK && end > 0 && end <= p_text.size() &&
          p_text.at(end - 1) == u'\\') {
        int offset = 0, length = 0;
        p_offsets.lineByteRange(line - 1, offset, length);
        int prefix = block->start_column - 1;
        if (line > block->start_line)
          prefix = p_offsets.lineStrippedPrefixWidth(line - 1, prefix);
        joinedColumns += length - prefix + 1;
        ++omittedLines;
      } else {
        joinedColumns = 0;
      }
      ++line;
    } else if ((p_node->type == CMARK_NODE_TEXT || p_node->type == CMARK_NODE_CODE) &&
               p_node->start_line + omittedLines > line) {
      line = p_node->start_line + omittedLines;
      joinedColumns = 0;
    }
  }

  void correct(cmark_node &p_node) const {
    p_node.start_line += omittedLines;
    p_node.end_line += omittedLines;
    p_node.start_column -= joinedColumns;
    if (p_node.start_line == p_node.end_line)
      p_node.end_column -= joinedColumns;
  }
};

// cmark consolidates text nodes, losing the individual entity spans. Use
// the parser's own HTML5 entity table and numeric-reference rules to replay
// a single token, never a second round of decoding on its replacement.
QString decodeEntity(QStringView p_source, int &p_position) {
  int end = p_position;
  while (end < p_source.size()) {
    const char c = p_source.at(end).toLatin1();
    if (c != '#' && !cmark_isalpha(c) && !cmark_isdigit(c))
      break;
    ++end;
  }
  if (end == p_source.size() || p_source.at(end) != u';')
    return {};
  const auto token = p_source.sliced(p_position, end + 1 - p_position).toLatin1();
  cmark_strbuf buffer = CMARK_BUF_INIT(cmark_get_default_mem_allocator());
  const int consumed = houdini_unescape_ent(
      &buffer, reinterpret_cast<const uint8_t *>(token.constData()), token.size());
  QString value;
  if (consumed) {
    p_position += consumed;
    value = decodeUtf8({reinterpret_cast<const char *>(buffer.ptr), buffer.size});
  }
  cmark_strbuf_free(&buffer);
  return value;
}

// The common case is an exact source slice. For transformed text, replay
// only the syntax appropriate to this leaf and verify the entire result.
// Never guess by searching elsewhere for a repeated word or link label.
void appendInlineRun(QJsonArray &p_runs, cmark_node *p_node, const QString &p_literal,
                     QStringView p_source, const LineOffsetTable &p_offsets) {
  int start = 0, end = 0;
  if (!cmarkNodeSpan(p_node, p_offsets, start, end) || start < 0 || end <= start ||
      end > p_source.size() || end > p_offsets.lineEndQCharOffset(p_node->end_line - 1))
    return;

  const int line = p_node->start_line - 1;
  const bool code = p_node->type == CMARK_NODE_CODE;
  const auto parent = p_node->parent->type;
  const auto span = p_source.sliced(start, end - start);
  if (code) {
    int ticks = 0;
    while (ticks < span.size() && span.at(ticks) == u'`')
      ++ticks;
    if (!ticks || ticks * 2 >= span.size() || !span.endsWith(span.first(ticks)))
      return;
    start += ticks;
    end -= ticks;
  } else if (parent == CMARK_NODE_WIKILINK) {
    // Its text child spans target|label, but renders only the part after '|'.
    start += span.indexOf(u'|') + 1;
  } else if (p_node->next && (p_node->next->type == CMARK_NODE_LINEBREAK ||
                              p_node->next->type == CMARK_NODE_SOFTBREAK)) {
    // Without linkification, the reported end can include trimmed spaces.
    while (end > start && cmark_isspace(p_source.at(end - 1).toLatin1()))
      --end;
  }
  const auto raw = p_source.sliced(start, end - start);
  if (raw == p_literal) {
    p_runs.append(QJsonArray{line, start, end, p_literal});
    return;
  }
  if (parent == CMARK_NODE_WIKILINK)
    return;

  const bool script = parent == CMARK_NODE_SUBSCRIPT || parent == CMARK_NODE_SUPERSCRIPT;
  const bool autolink = parent == CMARK_NODE_LINK && start > 0 && p_source.at(start - 1) == u'<' &&
                        end < p_source.size() && p_source.at(end) == u'>';
  auto block = p_node->parent;
  while (block->type >= CMARK_NODE_FIRST_INLINE)
    block = block->parent;

  QString decoded;
  decoded.reserve(p_literal.size());
  QJsonArray boundaries{start};
  int currentLine = line;
  for (int i = 0; i < raw.size();) {
    QChar c = raw.at(i++);
    if (c == u'&' && !code && !script) {
      const auto entity = decodeEntity(raw, i);
      if (!entity.isEmpty()) {
        decoded += entity;
        for (int j = 1; j < entity.size(); ++j)
          boundaries.append(-1);
        boundaries.append(start + i);
        continue;
      }
    } else if (c == u'\\' && i < raw.size() && !autolink) {
      const auto next = raw.at(i);
      if (code ? (block->type == CMARK_NODE_TABLE_CELL && next == u'|')
               : (cmark_ispunct(next.toLatin1()) || (script && next == u' ')))
        c = raw.at(i++);
    } else if (code && c == u'\n') {
      c = u' ';
      i += p_offsets.lineStrippedPrefixWidth(++currentLine, block->start_column - 1);
      if (i > raw.size())
        return;
    }
    decoded += c;
    boundaries.append(c.isHighSurrogate() ? -1 : start + i);
  }

  QStringView displayed(decoded);
  if (code && displayed.size() == p_literal.size() + 2 && displayed.startsWith(u' ') &&
      displayed.endsWith(u' ')) {
    // A matching pair of padding spaces is not part of the code literal.
    displayed = displayed.sliced(1, p_literal.size());
    boundaries.removeFirst();
    boundaries.removeLast();
    start = boundaries.first().toInt();
    end = boundaries.last().toInt();
  }
  if (displayed != p_literal)
    return;
  QJsonArray run{line, start, end, p_literal};
  if (end - start != p_literal.size())
    run.append(boundaries);
  p_runs.append(run);
}

void appendCodeLines(QJsonArray &p_runs, const cmark_node *p_node, QStringView p_literal,
                     QStringView p_source, const LineOffsetTable &p_offsets) {
  // The literal omits both fences, loses only container/indent prefixes on
  // each content line, and may have a synthetic final newline at EOF.
  int line = p_node->start_line - 1 + (p_node->as.code.fenced ? 1 : 0);
  for (auto part : p_literal.tokenize(u'\n')) {
    if (line >= p_node->end_line || line >= p_offsets.lineCount())
      break;
    const int end = p_offsets.lineEndQCharOffset(line);
    const int start = end - part.size();
    if (!part.isEmpty() && start >= p_offsets.lineStartQCharOffset(line) &&
        p_source.sliced(start, part.size()) == part)
      p_runs.append(QJsonArray{line, start, end, part.toString()});
    ++line;
  }
}
} // namespace

QJsonArray MarkdownDocument::commentRuns() const {
  QByteArray source = d->m_source;
  if (source.startsWith("\xef\xbb\xbf"))
    source.remove(0, 3);
  if (source.contains('\r')) {
    source.replace("\r\n", "\n");
    source.replace('\r', '\n');
  }
  const auto text = decodeUtf8(source);
  const LineOffsetTable offsets(source);
  QJsonArray runs;
  std::unique_ptr<cmark_iter, decltype(&cmark_iter_free)> iter(cmark_iter_new(d->m_root.get()),
                                                               cmark_iter_free);
  if (!iter)
    return {};
  EscapedBreaks breaks;
  cmark_event_type event;
  while ((event = cmark_iter_next(iter.get())) != CMARK_EVENT_DONE) {
    if (event != CMARK_EVENT_ENTER)
      continue;
    auto node = cmark_iter_get_node(iter.get());
    // Hashtag leaves have original source coordinates, not the legacy inline
    // cursor. Never advance or apply the escaped-break correction for them.
    const bool exact = cmark_node_is_hashtag(node);
    if (!exact) {
      breaks.observe(node, offsets, text);
    }
    if (node->type == CMARK_NODE_IMAGE || node->type == CMARK_NODE_FOOTNOTE_DEFINITION ||
        node->type == CMARK_NODE_INLINE_FOOTNOTE) {
      // Alt text and relocated/generated content are not in the source-line DOM.
      cmark_iter_reset(iter.get(), node, CMARK_EVENT_EXIT);
      continue;
    }
    if (!node->len || (node->type != CMARK_NODE_TEXT && node->type != CMARK_NODE_CODE &&
                       node->type != CMARK_NODE_CODE_BLOCK))
      continue;
    const auto literal = decodeUtf8({reinterpret_cast<const char *>(node->data), node->len});
    if (node->type == CMARK_NODE_CODE_BLOCK) {
      appendCodeLines(runs, node, literal, text, offsets);
    } else if (!exact && breaks.omittedLines) {
      auto corrected = *node;
      breaks.correct(corrected);
      appendInlineRun(runs, &corrected, literal, text, offsets);
    } else {
      appendInlineRun(runs, node, literal, text, offsets);
    }
    if (node->end_line > node->start_line) {
      breaks.line = node->end_line + breaks.omittedLines;
      breaks.joinedColumns = 0;
    }
  }
  return runs;
}

bool md::MarkdownDocumentRequest::request() {
  QMutexLocker lock(&m_mutex);
  if (m_finished && !m_document) {
    return false;
  }
  m_discarded = false;
  return true;
}

void md::MarkdownDocumentRequest::clear() {
  MarkdownDocumentPtr released;
  {
    QMutexLocker lock(&m_mutex);
    m_discarded = true;
    released.swap(m_document);
  }
}

MarkdownDocumentPtr md::MarkdownDocumentRequest::takeDocument() {
  QMutexLocker lock(&m_mutex);
  return std::move(m_document);
}

void md::MarkdownDocumentRequest::finish(cmark_node *p_root, const QByteArray &p_source,
                                         int p_parseOptions,
                                         const QVector<HeadingInfo> &p_headings) {
  {
    QMutexLocker lock(&m_mutex);
    m_finished = true;
    // Keep only the bounded worker-to-GUI handoff until demand is known at
    // acceptance. Explicit eviction wins even when it races the parser boundary.
    if (p_root && !m_discarded) {
      m_document.reset(new MarkdownDocument(
          new MarkdownDocumentPrivate(p_root, p_source, p_parseOptions, p_headings)));
      return;
    }
  }
  // A discarded large tree must not hold up GUI demand/eviction on this mutex.
  cmark_node_free(p_root);
}
} // namespace vte

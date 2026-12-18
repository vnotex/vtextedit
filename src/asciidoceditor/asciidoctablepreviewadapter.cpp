#include "asciidoctablepreviewadapter.h"

#include "asciidocediting.h"

#include <QPointer>
#include <QScopedValueRollback>
#include <QTextDocument>

#include <utility>

#include <tablepreview/tablepreviewwidget.h>
#include <vtextedit/syntaxhighlighting.h>

using namespace vte;

namespace {
QSharedPointer<SyntaxHighlighting> cellHighlighter(const QString &p_selector) {
  // Each highlight starts with fresh grammar state. Share only the native
  // context, and only on its owner thread. The identity includes file changes.
  static thread_local QWeakPointer<SyntaxHighlighting> cached;
  static thread_local QString themeId;
  const auto theme = SyntaxHighlighting::resolveTheme(p_selector);
  auto context = cached.toStrongRef();
  if (!context || themeId != theme.className) {
    context = QSharedPointer<SyntaxHighlighting>::create(theme);
    themeId = theme.className;
    cached = context;
  }
  return context;
}
} // namespace

AsciiDocTablePreviewAdapter::AsciiDocTablePreviewAdapter(const AsciiDocDocumentPtr &p_document,
                                                         const adoc::Block &p_block,
                                                         const AsciiDocEditorConfig &p_config)
    : m_serializer(p_document, p_block) {
  bindAttributes(p_document);
  if (!grid().m_cells.isEmpty()) {
    m_highlighter = cellHighlighter(p_config.m_textEditorConfig->m_syntaxTheme);
  }
  if (p_config.m_inplacePreviewSources.testFlag(AsciiDocEditorConfig::Image)) {
    m_imageReader = p_config.m_imageReader;
  }
  if (p_config.m_inplacePreviewSources.testFlag(AsciiDocEditorConfig::Stem)) {
    m_typedStemRenderer = p_config.m_typedStemRenderer;
    if (!m_typedStemRenderer) {
      m_stemRenderer = p_config.m_stemRenderer;
    }
  }
}

TableCellSyntax AsciiDocTablePreviewAdapter::syntax(const QString &p_text) const {
  TableCellSyntax result;
  if (p_text.isEmpty() || !m_highlighter) {
    return result;
  }
  auto highlighted = m_highlighter->highlight(p_text, QStringLiteral("AsciiDoc"));
  // Merge over the sheet's structural formatting: normal text in a header
  // should not undo its bold weight.
  for (auto &style : highlighted.styles) {
    if (style.format.fontWeight() == QFont::Normal) {
      style.format.clearProperty(QTextFormat::FontWeight);
    }
  }
  result.m_formats.reserve(highlighted.tokens.size());
  for (const auto &token : std::as_const(highlighted.tokens)) {
    result.m_formats.append(
        {int(token.offset), int(token.length), highlighted.styles.at(token.styleIndex).format});
  }
  scanResources(p_text, result);
  return result;
}

void AsciiDocTablePreviewAdapter::reuseResources(const AsciiDocTablePreviewAdapter &p_previous) {
  if (m_attributes == p_previous.m_attributes) {
    m_resources = p_previous.m_resources;
  }
}

void AsciiDocTablePreviewAdapter::refreshPreviews(TablePreviewWidget *p_widget) const {
  if (!p_widget || m_refreshing) {
    return;
  }
  // A host callback may synchronously replace the document/config or close
  // the editor. Keep this adapter alive, but never publish into a new binding.
  const auto self = p_widget->adapter();
  if (self.data() != this) {
    return;
  }
  QScopedValueRollback<bool> refreshing(m_refreshing, true);
  QPointer<TablePreviewWidget> widget(p_widget);
  auto *doc = widget->tableDocument();
  const int revision = doc->document()->revision();
  QVector<TableCellInlinePreview> images, formulas;
  Resources resources;
  bool missing = false;
  if (m_imageReader || m_stemRenderer || m_typedStemRenderer) {
    const auto live = doc->grid();
    const int maxHeight = widget->fontMetrics().height() * 6;
    for (int row = 0; row < live.m_cells.size(); ++row) {
      const auto &cells = live.m_cells.at(row);
      for (int column = 0; column < cells.size(); ++column) {
        const auto &text = cells.at(column);
        if (!text.contains(u':')) {
          continue;
        }
        // Shallow copy: callbacks can invalidate the document's syntax cache.
        const auto parsed = doc->cellInlineData(text);
        const auto trimmed = QStringView(text).trimmed();
        const int offset = int(trimmed.data() - text.constData());
        const auto append = [&](const TableInlineRange &p_element, PreviewData::Source p_kind) {
          const auto kind = p_kind == PreviewData::ImageLink ? ResourceKind::Image
                            : p_element.m_asciiMath          ? ResourceKind::AsciiMath
                                                             : ResourceKind::Tex;
          const auto key = qMakePair(kind, p_element.m_destination);
          auto pixmap = resources.value(key);
          if (pixmap.isNull()) {
            pixmap = m_resources.value(key);
          }
          if (pixmap.isNull()) {
            QImage image;
            if (kind == ResourceKind::Image) {
              image = m_imageReader(p_element.m_destination);
            } else if (m_typedStemRenderer) {
              image = m_typedStemRenderer(p_element.m_destination, false, p_element.m_asciiMath);
            } else {
              image = m_stemRenderer(p_element.m_destination, false);
            }
            pixmap = QPixmap::fromImage(std::move(image));
            missing |= pixmap.isNull();
          }
          if (!widget || widget->adapter() != self || doc->document()->revision() != revision) {
            return false;
          }
          if (!pixmap.isNull()) {
            resources.insert(key, pixmap);
            auto &list = p_kind == PreviewData::ImageLink ? images : formulas;
            auto &entry = list.emplaceBack();
            entry.m_row = row;
            entry.m_column = column;
            entry.m_start = p_element.m_startPos - offset;
            entry.m_end = p_element.m_endPos - offset;
            entry.m_sourceCell = text.trimmed();
            entry.m_elementSource =
                entry.m_sourceCell.mid(entry.m_start, entry.m_end - entry.m_start);
            entry.m_source = p_kind;
            auto size = pixmap.deviceIndependentSize().toSize();
            if (size.height() > maxHeight) {
              size.scale(size.width(), maxHeight, Qt::KeepAspectRatio);
            }
            entry.m_logicalSize = size.expandedTo(QSize(1, 1));
            entry.m_image = std::move(pixmap);
          }
          return true;
        };
        if (m_imageReader) {
          for (const auto &image : parsed.imageElements) {
            if (!image.m_destination.isEmpty() && !append(image, PreviewData::ImageLink)) {
              return;
            }
          }
        }
        if (m_stemRenderer || m_typedStemRenderer) {
          for (const auto &formula : parsed.mathElements) {
            if (!append(formula, PreviewData::MathBlock)) {
              return;
            }
          }
        }
      }
    }
  }
  m_resources.swap(resources);
  m_missingPreviews = missing;
  widget->setInlinePreviews(PreviewData::ImageLink, images);
  if (widget && widget->adapter() == self) {
    widget->setInlinePreviews(PreviewData::MathBlock, formulas);
  }
}

bool AsciiDocTablePreviewAdapter::handleAction(TablePreviewWidget *p_widget,
                                               AsciiDocAction p_action,
                                               const QVariant &p_data) const {
  if (!p_widget || p_widget->adapter().data() != this || !adoc::validCellAction(p_action, p_data)) {
    return false;
  }
  bool applied = false;
  p_widget->applyCellAction([&](VTextEdit *p_edit) {
    adoc::applyCellAction(p_edit, p_action, p_data);
    applied = true;
  });
  return applied;
}

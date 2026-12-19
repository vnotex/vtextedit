#ifndef VTEXTEDIT_ASCIIDOCEDITORCONFIG_H
#define VTEXTEDIT_ASCIIDOCEDITORCONFIG_H

#include "asciidocdocument.h"
#include "markdowneditorconfig.h"
#include "texteditorconfig.h"

#include <QImage>

#include <functional>
#include <optional>

namespace vte {
class VTEXTEDIT_EXPORT AsciiDocEditorConfig {
public:
  explicit AsciiDocEditorConfig(const QSharedPointer<TextEditorConfig> &p_config)
      : m_textEditorConfig(p_config) {}

  enum PreviewSource { Image = 1, Source = 2, Stem = 4, Table = 8, Admonition = 16 };
  Q_DECLARE_FLAGS(PreviewSources, PreviewSource)

  QSharedPointer<TextEditorConfig> m_textEditorConfig;
  // No preset shows the entire authored source.
  std::optional<MarkdownConcealPreset> m_concealPreset;
  // Fold on the first successful preview unless the caret is inside the block.
  // Manually opened blocks stay open across preview refreshes.
  bool m_autoFoldPreviewedBlocks = true;
  bool m_tableEditingEnabled = false;
  PreviewSources m_inplacePreviewSources;

  // GUI-thread callbacks. No filesystem or network fallback. A null image declines a preview.
  std::function<QImage(const QString &p_target)> m_imageReader;
  std::function<QImage(const QString &p_formula, bool p_block)> m_stemRenderer;
  // Takes precedence over m_stemRenderer, including when it declines a formula.
  std::function<QImage(const QString &p_formula, bool p_block, bool p_ascii)> m_typedStemRenderer;
  // Return a new child of p_parent, or nullptr to use the built-in preview if available.
  // Source is factory-only: return nullptr for ordinary code and a widget for diagrams.
  std::function<QWidget *(const adoc::Block &p_block, const QString &p_source, QWidget *p_parent)>
      m_previewFactory;
};
Q_DECLARE_OPERATORS_FOR_FLAGS(AsciiDocEditorConfig::PreviewSources)
} // namespace vte

#endif

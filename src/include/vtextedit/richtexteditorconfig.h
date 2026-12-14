#ifndef VTEXTEDIT_RICHTEXTEDITORCONFIG_H
#define VTEXTEDIT_RICHTEXTEDITORCONFIG_H

#include <QSharedPointer>
#include <QString>

#include "global.h"
#include "theme.h"
#include "vtextedit_export.h"

namespace vte {
class ViConfig;

// Configuration of VRichTextEditor.
class VTEXTEDIT_EXPORT RichTextEditorConfig {
public:
  RichTextEditorConfig() = default;

  QSharedPointer<Theme> m_theme;

  // Theme for code-block syntax highlighting.
  // Could be a theme name or a file path to the theme file.
  QString m_syntaxTheme;

  InputMode m_inputMode = InputMode::NormalMode;

  QSharedPointer<ViConfig> m_viConfig;

  // Screen scale factor.
  qreal m_scaleFactor = 1.0;

  // How many spaces with a Tab be translated into.
  int m_tabStopWidth = 4;

  // Whether center the cursor.
  CenterCursor m_centerCursor = CenterCursor::NeverCenter;

  // Word wrap mode.
  WrapMode m_wrapMode = WrapMode::WordWrap;

  // Line spacing multiplier. 1.0 = default. Must be >= 1.0.
  // Applied on document load (setHtml()) and on setConfig() only when the
  // document has no undo or redo history, so live configuration changes never
  // corrupt or clear existing undo/redo stacks.
  qreal m_lineSpacing = 1.0;

  // Maximum content width in pixels. 0 = disabled (content fills full width).
  int m_maxContentWidth = 0;

  // Whether wide images are proportionally clamped to fit within the available
  // editor content width (non-destructive display clamping).
  bool m_constrainImageWidthToViewport = true;

  // Optional maximum displayed image width in pixels. 0 = no fixed pixel cap.
  int m_maxImageWidth = 0;

  // Whether to show a floating syntax-selector toolbar on the active or hovered code block.
  bool m_codeBlockLanguageSelectorEnabled = true;

  // Whether long lines in code blocks wrap according to m_wrapMode instead of
  // forcing non-breakable lines. Applied on document load (setHtml()), on newly
  // toggled code blocks, and on setConfig() only when the document has no undo
  // or redo history so live configuration changes never corrupt undo/redo.
  bool m_codeBlockLineWrapEnabled = false;

  // Whether to highlight the current cursor line.
  bool m_highlightCursorLine = false;
};
} // namespace vte

#endif // VTEXTEDIT_RICHTEXTEDITORCONFIG_H

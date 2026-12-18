#include <vtextedit/texteditorconfig.h>

using namespace vte;

QSharedPointer<Theme> TextEditorConfig::defaultTheme() {
  static QSharedPointer<Theme> theme = nullptr;

  if (!theme) {
    theme =
        Theme::createThemeFromFile(QStringLiteral(":/vtextedit/editor/data/themes/default.theme"));
  }

  return theme;
}

QSharedPointer<TextEditorConfig>
TextEditorConfig::withTextStyle(const QSharedPointer<TextEditorConfig> &p_config,
                                const Format &(Theme::*p_style)() const) {
  const auto config = p_config ? p_config : QSharedPointer<TextEditorConfig>::create();
  const auto theme = config->m_theme ? config->m_theme : TextEditorConfig::defaultTheme();
  const auto &override = (theme.data()->*p_style)();
  if (override.m_fontFamily.isEmpty() && override.m_fontPointSize <= 0 && !override.m_textColor &&
      !override.m_backgroundColor && !override.m_selectedTextColor &&
      !override.m_selectedBackgroundColor && !override.m_hasBold && !override.m_hasItalic &&
      !override.m_hasUnderline && !override.m_hasStrikeThrough)
    return config;

  auto specialized = QSharedPointer<TextEditorConfig>::create(*config);
  specialized->m_theme = QSharedPointer<Theme>::create(*theme);
  auto &text = specialized->m_theme->editorStyle(Theme::Text);
  if (!override.m_fontFamily.isEmpty()) {
    text.m_fontFamilies = override.m_fontFamilies;
    text.m_fontFamily = override.m_fontFamily;
  }
  if (override.m_fontPointSize > 0)
    text.m_fontPointSize = override.m_fontPointSize;
  if (override.m_textColor)
    text.m_textColor = override.m_textColor;
  if (override.m_backgroundColor)
    text.m_backgroundColor = override.m_backgroundColor;
  if (override.m_selectedTextColor)
    text.m_selectedTextColor = override.m_selectedTextColor;
  if (override.m_selectedBackgroundColor)
    text.m_selectedBackgroundColor = override.m_selectedBackgroundColor;
  if (override.m_hasBold) {
    text.m_bold = override.m_bold;
    text.m_hasBold = true;
  }
  if (override.m_hasItalic) {
    text.m_italic = override.m_italic;
    text.m_hasItalic = true;
  }
  if (override.m_hasUnderline) {
    text.m_underline = override.m_underline;
    text.m_hasUnderline = true;
  }
  if (override.m_hasStrikeThrough) {
    text.m_strikeThrough = override.m_strikeThrough;
    text.m_hasStrikeThrough = true;
  }
  return specialized;
}

#include <vtextedit/theme.h>

#include <utils/editorinittrace.h>

#include <QDebug>

#include <QFile>
#include <QFontDatabase>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QMetaEnum>
#include <QRegularExpression>

#include <cmath>
using namespace vte;

namespace {
class FontFamilyIndex {
public:
  QString choose(const QStringList &p_families) {
    if (p_families.isEmpty()) {
      return QString();
    }

    ensureLoaded();
    for (int i = 0; i < p_families.size(); ++i) {
      const QString family = p_families.at(i).trimmed();
      if (family.isEmpty()) {
        continue;
      }

      const auto it = m_familiesByLower.constFind(family.toLower());
      if (it != m_familiesByLower.constEnd()) {
        return it.value();
      }
    }

    return p_families.at(0);
  }

private:
  void ensureLoaded() {
    if (m_loaded) {
      return;
    }
    m_loaded = true;

#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    const auto dbFamilies = QFontDatabase::families();
#else
    const auto dbFamilies = QFontDatabase().families();
#endif
    m_familiesByLower.reserve(dbFamilies.size());
    static const QRegularExpression foundryRe(QStringLiteral("\\[.*\\]"));
    for (const auto &rawFamily : dbFamilies) {
      QString normalized = rawFamily;
      if (normalized.contains(QLatin1Char('['))) {
        normalized.remove(foundryRe);
      }
      const QString key = normalized.trimmed().toLower();
      if (!key.isEmpty() && !m_familiesByLower.contains(key)) {
        m_familiesByLower.insert(key, rawFamily);
      }
    }
  }

  bool m_loaded = false;
  QHash<QString, QString> m_familiesByLower;
};

thread_local FontFamilyIndex *s_activeFontIndex = nullptr;

class ScopedFontFamilyIndex {
public:
  ScopedFontFamilyIndex() : m_previous(s_activeFontIndex) { s_activeFontIndex = &m_index; }
  ~ScopedFontFamilyIndex() { s_activeFontIndex = m_previous; }
  Q_DISABLE_COPY_MOVE(ScopedFontFamilyIndex)

private:
  FontFamilyIndex m_index;
  FontFamilyIndex *m_previous = nullptr;
};
} // namespace

int Format::s_nextId = 0;

Format::Format()
    : m_bold(false), m_italic(false), m_underline(false), m_strikeThrough(false), m_hasBold(false),
      m_hasItalic(false), m_hasUnderline(false), m_hasStrikeThrough(false), m_hasMarginTop(false),
      m_hasMarginBottom(false), m_hasMarginLeft(false), m_hasMarginRight(false),
      m_hasPaddingTop(false), m_hasPaddingBottom(false), m_hasPaddingLeft(false),
      m_hasPaddingRight(false), m_id(s_nextId++) {}
QTextCharFormat Format::toTextCharFormat() const {
  QTextCharFormat tcf;

  if (!m_fontFamily.isEmpty()) {
    tcf.setFontFamily(m_fontFamily);
  }

  if (m_fontPointSize > 0) {
    tcf.setFontPointSize(m_fontPointSize);
  }

  auto color = textColor();
  if (color.isValid()) {
    tcf.setForeground(color);
  }

  color = backgroundColor();
  if (color.isValid()) {
    tcf.setBackground(color);
  }

  if (m_hasBold) {
    tcf.setFontWeight(m_bold ? QFont::Bold : QFont::Normal);
  }

  if (m_hasItalic) {
    tcf.setFontItalic(m_italic);
  }

  if (m_hasUnderline) {
    tcf.setFontUnderline(m_underline);
  }

  if (m_hasStrikeThrough) {
    tcf.setFontStrikeOut(m_strikeThrough);
  }

  return tcf;
}

Theme::Theme(const Theme &p_other)
    : m_filePath(p_other.m_filePath), m_name(p_other.m_name), m_revision(p_other.m_revision),
      m_type(p_other.m_type), m_markdownEditorStyles(p_other.m_markdownEditorStyles),
      m_typstTextStyle(p_other.m_typstTextStyle), m_typstSyntaxStyles(p_other.m_typstSyntaxStyles),
      m_asciiDocTextStyle(p_other.m_asciiDocTextStyle),
      m_asciiDocSyntaxStyles(p_other.m_asciiDocSyntaxStyles) {
  for (int i = 0; i < EditorStyle::MaxEditorStyle; ++i) {
    m_editorStyles[i] = p_other.m_editorStyles[i];
  }
  for (int i = 0; i < RichTextStyle::MaxRichTextStyle; ++i) {
    m_richTextStyles[i] = p_other.m_richTextStyles[i];
  }
  if (p_other.m_markdownSyntaxStyles) {
    m_markdownSyntaxStyles =
        QSharedPointer<QVector<Format>>::create(*p_other.m_markdownSyntaxStyles);
  }
}

Theme &Theme::operator=(const Theme &p_other) {
  if (this == &p_other) {
    return *this;
  }

  m_filePath = p_other.m_filePath;
  m_name = p_other.m_name;
  m_revision = p_other.m_revision;
  m_type = p_other.m_type;
  for (int i = 0; i < EditorStyle::MaxEditorStyle; ++i) {
    m_editorStyles[i] = p_other.m_editorStyles[i];
  }
  for (int i = 0; i < RichTextStyle::MaxRichTextStyle; ++i) {
    m_richTextStyles[i] = p_other.m_richTextStyles[i];
  }
  m_markdownEditorStyles = p_other.m_markdownEditorStyles;
  if (p_other.m_markdownSyntaxStyles) {
    m_markdownSyntaxStyles =
        QSharedPointer<QVector<Format>>::create(*p_other.m_markdownSyntaxStyles);
  } else {
    m_markdownSyntaxStyles.reset();
  }
  m_typstTextStyle = p_other.m_typstTextStyle;
  m_typstSyntaxStyles = p_other.m_typstSyntaxStyles;
  m_asciiDocTextStyle = p_other.m_asciiDocTextStyle;
  m_asciiDocSyntaxStyles = p_other.m_asciiDocSyntaxStyles;
  return *this;
}

QSharedPointer<Theme> Theme::createThemeFromFile(const QString &p_filePath) {
  QSharedPointer<Theme> theme;
  QFile themeFile(p_filePath);
  if (!themeFile.open(QIODevice::ReadOnly | QIODevice::Text)) {
    qWarning() << "failed to open theme file" << p_filePath;
    return theme;
  }
  const auto jsonData = themeFile.readAll();

  QJsonParseError parseError;
  auto jsonDoc = QJsonDocument::fromJson(jsonData, &parseError);
  if (parseError.error != QJsonParseError::NoError) {
    qWarning() << "failed to parse theme file" << p_filePath << ":" << parseError.errorString();
    return theme;
  }

  theme.reset(new Theme());
  theme->m_filePath = p_filePath;
  theme->load(jsonDoc.object());
  return theme;
}

QSharedPointer<Theme> Theme::createThemeFromContent(const QString &p_jsonContent) {
  InitializationTrace perf("theme.parse_content");
  QSharedPointer<Theme> theme;

  QJsonParseError parseError;
  auto jsonDoc = QJsonDocument::fromJson(p_jsonContent.toUtf8(), &parseError);
  perf.checkpoint("json_parse_done");
  if (parseError.error != QJsonParseError::NoError) {
    qWarning() << "failed to parse theme content:" << parseError.errorString();
    return theme;
  }

  theme.reset(new Theme());
  theme->load(jsonDoc.object());
  return theme;
}

void Theme::load(const QJsonObject &p_obj) {
  InitializationTrace perf("theme.load_styles");
  ScopedFontFamilyIndex fontIndexGuard;
  loadMetadata(p_obj);

  if (m_type != QStringLiteral("vtextedit")) {
    qWarning() << "incorrect type of theme file" << m_filePath << m_type;
    return;
  }

  loadEditorStyles(p_obj);
  perf.checkpoint("editor_styles_done");

  loadMarkdownEditorStyles(p_obj);
  perf.checkpoint("markdown_editor_styles_done");

  loadMarkdownSyntaxStyles(p_obj);
  perf.checkpoint("markdown_syntax_styles_done");

  m_typstTextStyle =
      loadTextOverride(p_obj.value(QStringLiteral("typst-editor-styles")).toObject());
  perf.checkpoint("typst_editor_styles_done");

  const auto markdown = p_obj.value(QStringLiteral("markdown-syntax-styles")).toObject();
  m_typstSyntaxStyles =
      loadSyntaxStyles(p_obj.value(QStringLiteral("typst-syntax-styles")).toObject(), markdown);
  m_asciiDocTextStyle =
      loadTextOverride(p_obj.value(QStringLiteral("asciidoc-editor-styles")).toObject());
  m_asciiDocSyntaxStyles =
      loadSyntaxStyles(p_obj.value(QStringLiteral("asciidoc-syntax-styles")).toObject(), markdown);

  loadRichTextStyles(p_obj);
}

void Theme::loadMetadata(const QJsonObject &p_obj) {
  const auto obj = p_obj.value(QStringLiteral("metadata")).toObject();
  m_name = obj.value(QStringLiteral("name")).toString();
  m_revision = obj.value(QStringLiteral("revision")).toInt();
  m_type = obj.value(QStringLiteral("type")).toString();
}

void Theme::loadEditorStyles(const QJsonObject &p_obj) {
  static const auto indexOfEditorStyleEnum =
      Theme::staticMetaObject.indexOfEnumerator("EditorStyle");
  Q_ASSERT(indexOfEditorStyleEnum >= 0);
  const auto metaEnum = Theme::staticMetaObject.enumerator(indexOfEditorStyleEnum);
  const auto obj = p_obj.value(QStringLiteral("editor-styles")).toObject();
  // Skip the Max flag.
  for (int i = 0; i < metaEnum.keyCount() - 1; ++i) {
    Q_ASSERT(i == metaEnum.value(i));
    m_editorStyles[i] = loadStyleFormat(obj.value(metaEnum.key(i)).toObject());
  }
}

void Theme::loadMarkdownEditorStyles(const QJsonObject &p_obj) {
  static const auto indexOfEditorStyleEnum =
      Theme::staticMetaObject.indexOfEnumerator("EditorStyle");
  Q_ASSERT(indexOfEditorStyleEnum >= 0);
  const auto metaEnum = Theme::staticMetaObject.enumerator(indexOfEditorStyleEnum);
  const auto obj = p_obj.value(QStringLiteral("markdown-editor-styles")).toObject();
  // Skip the Max flag.
  for (int i = 0; i < metaEnum.keyCount() - 1; ++i) {
    Q_ASSERT(i == metaEnum.value(i));
    if (obj.contains(metaEnum.key(i))) {
      m_markdownEditorStyles.insert(static_cast<EditorStyle>(metaEnum.value(i)),
                                    loadStyleFormat(obj.value(metaEnum.key(i)).toObject()));
    }
  }
}

// Convert QJsonValue @p val into a color, if possible. Valid colors are only
// in hex format: #rrggbb. On error, returns 0x00000000.
static inline QRgb readColor(const QJsonValue &val) {
  const QRgb unsetColor = 0;
  if (!val.isString()) {
    return unsetColor;
  }
  const QString str = val.toString();
  if (str.isEmpty() || str[0] != QLatin1Char('#')) {
    return unsetColor;
  }
  const QColor color(str);
  return color.isValid() ? color.rgb() : unsetColor;
}

static QString chooseAvailableFont(const QStringList &p_families) {
  if (s_activeFontIndex) {
    return s_activeFontIndex->choose(p_families);
  }

  FontFamilyIndex localIndex;
  return localIndex.choose(p_families);
}

Format Theme::loadStyleFormat(const QJsonObject &p_obj) {
  Format fmt;

  auto val = p_obj.value(QStringLiteral("font-family"));
  if (val.isString()) {
    fmt.m_fontFamilies = val.toString().split(QLatin1Char(','));
    fmt.m_fontFamily = chooseAvailableFont(fmt.m_fontFamilies);
  }

  val = p_obj.value(QStringLiteral("font-size"));
  int fontSize = val.toInt(-1);
  if (fontSize > 0) {
    fmt.m_fontPointSize = fontSize;
  }

  val = p_obj.value(QStringLiteral("bold"));
  if (val.isBool()) {
    fmt.m_bold = val.toBool();
    fmt.m_hasBold = true;
  }

  val = p_obj.value(QStringLiteral("italic"));
  if (val.isBool()) {
    fmt.m_italic = val.toBool();
    fmt.m_hasItalic = true;
  }

  val = p_obj.value(QStringLiteral("underline"));
  if (val.isBool()) {
    fmt.m_underline = val.toBool();
    fmt.m_hasUnderline = true;
  }

  val = p_obj.value(QStringLiteral("strike-through"));
  if (val.isBool()) {
    fmt.m_strikeThrough = val.toBool();
    fmt.m_hasStrikeThrough = true;
  }

  fmt.m_textColor = readColor(p_obj.value(QStringLiteral("text-color")));
  fmt.m_backgroundColor = readColor(p_obj.value(QStringLiteral("background-color")));
  fmt.m_selectedTextColor = readColor(p_obj.value(QStringLiteral("selected-text-color")));
  fmt.m_selectedBackgroundColor =
      readColor(p_obj.value(QStringLiteral("selected-background-color")));

  auto readMargin = [](const QJsonValue &p_val, qreal &p_out) -> bool {
    if (!p_val.isDouble()) {
      return false;
    }
    const double v = p_val.toDouble();
    if (!std::isfinite(v) || v < 0.0) {
      return false;
    }
    p_out = v;
    return true;
  };

  qreal allMargin = 0.0;
  if (readMargin(p_obj.value(QStringLiteral("margin")), allMargin)) {
    fmt.m_marginTop = allMargin;
    fmt.m_marginBottom = allMargin;
    fmt.m_marginLeft = allMargin;
    fmt.m_marginRight = allMargin;
    fmt.m_hasMarginTop = true;
    fmt.m_hasMarginBottom = true;
    fmt.m_hasMarginLeft = true;
    fmt.m_hasMarginRight = true;
  }
  if (readMargin(p_obj.value(QStringLiteral("margin-top")), fmt.m_marginTop)) {
    fmt.m_hasMarginTop = true;
  }
  if (readMargin(p_obj.value(QStringLiteral("margin-bottom")), fmt.m_marginBottom)) {
    fmt.m_hasMarginBottom = true;
  }
  if (readMargin(p_obj.value(QStringLiteral("margin-left")), fmt.m_marginLeft)) {
    fmt.m_hasMarginLeft = true;
  }
  if (readMargin(p_obj.value(QStringLiteral("margin-right")), fmt.m_marginRight)) {
    fmt.m_hasMarginRight = true;
  }

  qreal allPadding = 0.0;
  if (readMargin(p_obj.value(QStringLiteral("padding")), allPadding)) {
    fmt.m_paddingTop = allPadding;
    fmt.m_paddingBottom = allPadding;
    fmt.m_paddingLeft = allPadding;
    fmt.m_paddingRight = allPadding;
    fmt.m_hasPaddingTop = true;
    fmt.m_hasPaddingBottom = true;
    fmt.m_hasPaddingLeft = true;
    fmt.m_hasPaddingRight = true;
  }
  if (readMargin(p_obj.value(QStringLiteral("padding-top")), fmt.m_paddingTop)) {
    fmt.m_hasPaddingTop = true;
  }
  if (readMargin(p_obj.value(QStringLiteral("padding-bottom")), fmt.m_paddingBottom)) {
    fmt.m_hasPaddingBottom = true;
  }
  if (readMargin(p_obj.value(QStringLiteral("padding-left")), fmt.m_paddingLeft)) {
    fmt.m_hasPaddingLeft = true;
  }
  if (readMargin(p_obj.value(QStringLiteral("padding-right")), fmt.m_paddingRight)) {
    fmt.m_hasPaddingRight = true;
  }
  auto parseBorderShorthand = [](const QJsonValue &p_val, Format::Border &p_out) -> bool {
    if (!p_val.isString()) {
      return false;
    }
    const QString raw = p_val.toString().trimmed();
    if (raw.isEmpty()) {
      return false;
    }
    if (raw.compare(QLatin1String("none"), Qt::CaseInsensitive) == 0 || raw == QLatin1String("0") ||
        raw == QLatin1String("0px")) {
      p_out = Format::Border();
      return true;
    }
    const QStringList tokens =
        raw.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
    qreal width = -1.0;
    QColor color;
    for (const QString &tok : tokens) {
      if (tok.compare(QLatin1String("solid"), Qt::CaseInsensitive) == 0) {
        continue;
      }
      if (tok.compare(QLatin1String("none"), Qt::CaseInsensitive) == 0) {
        p_out = Format::Border();
        return true;
      }
      QString numStr = tok;
      if (numStr.endsWith(QLatin1String("px"), Qt::CaseInsensitive)) {
        numStr.chop(2);
      }
      bool ok = false;
      const qreal parsed = numStr.toDouble(&ok);
      if (ok && std::isfinite(parsed)) {
        if (parsed < 0.0) {
          return false;
        }
        width = parsed;
        continue;
      }
      const QColor c(tok);
      if (c.isValid()) {
        color = c;
        continue;
      }
      return false;
    }
    if (width == 0.0) {
      p_out = Format::Border();
      return true;
    }
    if (width > 0.0 && color.isValid()) {
      p_out.m_width = width;
      p_out.m_color = color.rgba();
      return true;
    }
    return false;
  };

  Format::Border allBorder;
  if (parseBorderShorthand(p_obj.value(QStringLiteral("border")), allBorder)) {
    fmt.m_borderTop = allBorder;
    fmt.m_borderRight = allBorder;
    fmt.m_borderBottom = allBorder;
    fmt.m_borderLeft = allBorder;
  }
  parseBorderShorthand(p_obj.value(QStringLiteral("border-top")), fmt.m_borderTop);
  parseBorderShorthand(p_obj.value(QStringLiteral("border-right")), fmt.m_borderRight);
  parseBorderShorthand(p_obj.value(QStringLiteral("border-bottom")), fmt.m_borderBottom);
  parseBorderShorthand(p_obj.value(QStringLiteral("border-left")), fmt.m_borderLeft);
  return fmt;
}

void Theme::loadMarkdownSyntaxStyles(const QJsonObject &p_obj) {
  static const auto indexOfMarkdownStyleEnum =
      Theme::staticMetaObject.indexOfEnumerator("MarkdownSyntaxStyle");
  Q_ASSERT(indexOfMarkdownStyleEnum >= 0);
  const auto metaEnum = Theme::staticMetaObject.enumerator(indexOfMarkdownStyleEnum);
  const auto obj = p_obj.value(QStringLiteral("markdown-syntax-styles")).toObject();
  if (obj.isEmpty()) {
    return;
  }

  // Skip the Max flag.
  m_markdownSyntaxStyles.reset(new QVector<Format>(metaEnum.keyCount() - 1));
  for (int i = 0; i < metaEnum.keyCount() - 1; ++i) {
    Q_ASSERT(i == metaEnum.value(i));
    (*m_markdownSyntaxStyles)[i] = loadStyleFormat(obj.value(metaEnum.key(i)).toObject());
  }
}

Format Theme::loadTextOverride(const QJsonObject &p_styles) {
  auto text = p_styles.value(QStringLiteral("Text")).toObject();
  // Blank family entries are omissions, not an override of the source default.
  const auto families =
      text.value(QStringLiteral("font-family")).toString().split(QLatin1Char(','));
  QStringList trimmed;
  for (const auto &family : families) {
    const auto name = family.trimmed();
    if (!name.isEmpty())
      trimmed.append(name);
  }
  if (trimmed.isEmpty())
    text.remove(QStringLiteral("font-family"));
  else
    text.insert(QStringLiteral("font-family"), trimmed.join(QLatin1Char(',')));
  return loadStyleFormat(text);
}

QMap<QString, Format> Theme::loadSyntaxStyles(const QJsonObject &p_styles,
                                              const QJsonObject &p_markdown) {
  QMap<QString, Format> styles;
  const auto metaEnum = QMetaEnum::fromType<MarkdownSyntaxStyle>();
  const auto prefix = QStringLiteral("@markdown-syntax-styles:");
  for (auto it = p_styles.constBegin(); it != p_styles.constEnd(); ++it) {
    if (it.value().isObject()) {
      styles.insert(it.key(), loadStyleFormat(it.value().toObject()));
    } else if (it.value().isString()) {
      const auto reference = it.value().toString();
      if (!reference.startsWith(prefix)) {
        continue;
      }
      const auto name = reference.mid(prefix.size());
      const int style = metaEnum.keyToValue(name.toLatin1().constData());
      // The Markdown vector also contains empty formats for omitted keys.
      // Only an explicitly authored object is a reference target.
      if (style >= 0 && style < MaxMarkdownSyntaxStyle && p_markdown.value(name).isObject() &&
          m_markdownSyntaxStyles) {
        styles.insert(it.key(), m_markdownSyntaxStyles->at(style));
      }
    }
  }
  return styles;
}

void Theme::loadRichTextStyles(const QJsonObject &p_obj) {
  static const auto indexOfRichTextStyleEnum =
      Theme::staticMetaObject.indexOfEnumerator("RichTextStyle");
  Q_ASSERT(indexOfRichTextStyleEnum >= 0);
  const auto metaEnum = Theme::staticMetaObject.enumerator(indexOfRichTextStyleEnum);
  const auto obj = p_obj.value(QStringLiteral("richtext-styles")).toObject();
  // Skip the Max flag.
  for (int i = 0; i < metaEnum.keyCount() - 1; ++i) {
    Q_ASSERT(i == metaEnum.value(i));
    if (obj.contains(metaEnum.key(i))) {
      m_richTextStyles[i] = loadStyleFormat(obj.value(metaEnum.key(i)).toObject());
    }
  }
}

const QString &Theme::name() const { return m_name; }

Format &Theme::editorStyle(EditorStyle p_style) {
  Q_ASSERT(p_style < EditorStyle::MaxEditorStyle);
  return m_editorStyles[p_style];
}

const Format &Theme::editorStyle(EditorStyle p_style) const {
  Q_ASSERT(p_style < EditorStyle::MaxEditorStyle);
  return m_editorStyles[p_style];
}

const QMap<Theme::EditorStyle, Format> &Theme::markdownEditorStyles() const {
  return m_markdownEditorStyles;
}

const QSharedPointer<QVector<Format>> &Theme::markdownSyntaxStyles() const {
  return m_markdownSyntaxStyles;
}

const Format &Theme::typstTextStyle() const { return m_typstTextStyle; }

const QMap<QString, Format> &Theme::typstSyntaxStyles() const { return m_typstSyntaxStyles; }

const Format &Theme::asciiDocTextStyle() const { return m_asciiDocTextStyle; }

const QMap<QString, Format> &Theme::asciiDocSyntaxStyles() const { return m_asciiDocSyntaxStyles; }

Format &Theme::richTextStyle(RichTextStyle p_style) {
  Q_ASSERT(p_style < RichTextStyle::MaxRichTextStyle);
  return m_richTextStyles[p_style];
}

const Format &Theme::richTextStyle(RichTextStyle p_style) const {
  Q_ASSERT(p_style < RichTextStyle::MaxRichTextStyle);
  return m_richTextStyles[p_style];
}

#include <vtextedit/syntaxhighlighting.h>

#include "syntaxhighlighting_p.h"
#include <utils/editorinittrace.h>

#include <AbstractHighlighter>
#include <Format>
#include <Repository>
#include <State>

#include <QCryptographicHash>
#include <QDebug>
#include <QFile>
#include <QMutex>
#include <QMutexLocker>
#include <QScopeGuard>

#include <limits>
#include <thread>

using namespace vte;

namespace {
struct StyleKey {
  QRgb foreground;
  QRgb background;
  QRgb selectedForeground;
  QRgb selectedBackground;
  quint32 decorations;

  explicit StyleKey(const QTextCharFormat &p_format)
      : foreground(p_format.foreground().color().rgba()),
        background(p_format.hasProperty(QTextFormat::BackgroundBrush)
                       ? p_format.background().color().rgba()
                       : 0),
        selectedForeground(
            p_format.property(SyntaxHighlighting::SelectedForeground).value<QColor>().rgba()),
        selectedBackground(
            p_format.property(SyntaxHighlighting::SelectedBackground).value<QColor>().rgba()),
        decorations((p_format.fontWeight() >= QFont::Bold ? 1u : 0u) |
                    (p_format.fontItalic() ? 2u : 0u) | (p_format.fontUnderline() ? 4u : 0u) |
                    (p_format.fontStrikeOut() ? 8u : 0u)) {}

  bool operator==(const StyleKey &p_other) const {
    return foreground == p_other.foreground && background == p_other.background &&
           selectedForeground == p_other.selectedForeground &&
           selectedBackground == p_other.selectedBackground && decorations == p_other.decorations;
  }

  friend size_t qHash(const StyleKey &p_key, size_t p_seed = 0) noexcept {
    return qHashMulti(p_seed, p_key.foreground, p_key.background, p_key.selectedForeground,
                      p_key.selectedBackground, p_key.decorations);
  }
};

struct CatalogConfiguration {
  QMutex mutex;
  QStringList paths;
  bool frozen = false;
  std::shared_ptr<const KSyntaxHighlighting::Repository::CatalogSnapshot> snapshot;
};

CatalogConfiguration &configuration() {
  static CatalogConfiguration config;
  return config;
}

std::shared_ptr<const KSyntaxHighlighting::Repository::CatalogSnapshot> catalogSnapshot() {
  auto &config = configuration();
  QMutexLocker lock(&config.mutex);
  config.frozen = true;
  if (!config.snapshot) {
    InitializationTrace perf("syntax.load_catalog");
    // Keep discovery and publication serialized with refresh. The seed belongs
    // only to this thread and never escapes into the shared configuration.
    KSyntaxHighlighting::Repository seed;
    perf.checkpoint("repository_constructed");
    for (const auto &path : config.paths) {
      seed.addCustomSearchPath(path);
    }
    perf.checkpoint("custom_paths_done");
    config.snapshot = std::make_shared<const KSyntaxHighlighting::Repository::CatalogSnapshot>(
        seed.catalogSnapshot());
    perf.checkpoint("snapshot_published");
  }
  return config.snapshot;
}

std::unique_ptr<KSyntaxHighlighting::Repository>
cloneCatalog(const KSyntaxHighlighting::Repository::CatalogSnapshot &p_snapshot) {
  InitializationTrace perf("syntax.clone_catalog");
  return std::make_unique<KSyntaxHighlighting::Repository>(p_snapshot);
}

QString colorCss(const QColor &p_color) {
  // Emit CSS Color 3 (#RRGGBB or rgba(...)) rather than CSS Color 4 #RRGGBBAA so
  // legacy engines such as wkhtmltopdf's QtWebKit can parse every syntax color.
  // Nothing from a theme's metadata is emitted.
  if (p_color.alpha() == 255) {
    return p_color.name(QColor::HexRgb);
  }
  return QStringLiteral("rgba(%1,%2,%3,%4)")
      .arg(p_color.red())
      .arg(p_color.green())
      .arg(p_color.blue())
      .arg(QString::number(p_color.alphaF(), 'g', 4));
}

QColor colorOr(const QColor &p_color, const QColor &p_fallback) {
  return p_color.isValid() && p_color.alpha() ? p_color : p_fallback;
}

QString classKey(const char *p_prefix, const QByteArray &p_style) {
  return QLatin1String(p_prefix) +
         QString::fromLatin1(
             QCryptographicHash::hash(p_style, QCryptographicHash::Sha256).toHex().left(16));
}

QString declarations(const QTextCharFormat &p_format) {
  QString css =
      QStringLiteral("color:") + colorCss(p_format.foreground().color()) +
      QStringLiteral(";background-color:") +
      (p_format.hasProperty(QTextFormat::BackgroundBrush) ? colorCss(p_format.background().color())
                                                          : QStringLiteral("transparent")) +
      QStringLiteral(";font-weight:") +
      (p_format.fontWeight() >= QFont::Bold ? QStringLiteral("700") : QStringLiteral("400")) +
      QStringLiteral(";font-style:") +
      (p_format.fontItalic() ? QStringLiteral("italic") : QStringLiteral("normal")) +
      QStringLiteral(";text-decoration:");
  if (p_format.fontUnderline()) {
    css += QStringLiteral("underline");
    if (p_format.fontStrikeOut()) {
      css += QLatin1Char(' ');
    }
  }
  if (p_format.fontStrikeOut()) {
    css += QStringLiteral("line-through");
  }
  if (!p_format.fontUnderline() && !p_format.fontStrikeOut()) {
    css += QStringLiteral("none");
  }
  return css + QLatin1Char(';');
}

QString selectionDeclarations(const QTextCharFormat &p_format) {
  return QStringLiteral("color:") +
         colorCss(p_format.property(SyntaxHighlighting::SelectedForeground).value<QColor>()) +
         QStringLiteral(";background-color:") +
         colorCss(p_format.property(SyntaxHighlighting::SelectedBackground).value<QColor>()) +
         QLatin1Char(';');
}

bool isPhpOpenTagAt(QStringView p_source, qsizetype p_pos) {
  if (p_pos + 1 >= p_source.size() || p_source[p_pos] != QLatin1Char('<') ||
      p_source[p_pos + 1] != QLatin1Char('?')) {
    return false;
  }
  const qsizetype after = p_pos + 2;
  if (after >= p_source.size()) {
    return true;
  }
  const QChar next = p_source[after];
  if (next == QLatin1Char('=') || next.isSpace()) {
    return true;
  }
  return p_source.sliced(after).startsWith(QLatin1String("php"), Qt::CaseInsensitive) &&
         (after + 3 >= p_source.size() ||
          (!p_source[after + 3].isLetterOrNumber() && p_source[after + 3] != QLatin1Char('_')));
}

bool isPhpIdentChar(QChar p_ch) { return p_ch.isLetterOrNumber() || p_ch == QLatin1Char('_'); }

bool isPhpQuotePrefix(QStringView p_source, qsizetype p_pos) {
  if (p_pos <= 0) {
    return false;
  }
  const QChar prev = p_source[p_pos - 1];
  if (!isPhpIdentChar(prev)) {
    return false;
  }
  // Allow PHP binary string prefix b'...' / B"..." when not part of a longer word.
  if ((prev == QLatin1Char('b') || prev == QLatin1Char('B')) &&
      (p_pos < 2 || !isPhpIdentChar(p_source[p_pos - 2]))) {
    return false;
  }
  return true;
}

bool trySkipHeredocOrNowdoc(QStringView p_source, qsizetype &p_pos) {
  if (p_pos + 2 >= p_source.size() || p_source[p_pos] != QLatin1Char('<') ||
      p_source[p_pos + 1] != QLatin1Char('<') || p_source[p_pos + 2] != QLatin1Char('<')) {
    return false;
  }
  qsizetype j = p_pos + 3;
  while (j < p_source.size() &&
         (p_source[j] == QLatin1Char(' ') || p_source[j] == QLatin1Char('\t'))) {
    ++j;
  }
  QChar quote;
  if (j < p_source.size() &&
      (p_source[j] == QLatin1Char('\'') || p_source[j] == QLatin1Char('"'))) {
    quote = p_source[j++];
  }
  const qsizetype labelStart = j;
  if (j >= p_source.size() || !(p_source[j].isLetter() || p_source[j] == QLatin1Char('_'))) {
    return false;
  }
  while (j < p_source.size() && isPhpIdentChar(p_source[j])) {
    ++j;
  }
  const QStringView label = p_source.sliced(labelStart, j - labelStart);
  if (!quote.isNull()) {
    if (j >= p_source.size() || p_source[j] != quote) {
      return false;
    }
    ++j;
  }
  while (j < p_source.size() &&
         (p_source[j] == QLatin1Char(' ') || p_source[j] == QLatin1Char('\t'))) {
    ++j;
  }
  if (j >= p_source.size() ||
      (p_source[j] != QLatin1Char('\n') && p_source[j] != QLatin1Char('\r'))) {
    return false;
  }
  if (p_source[j] == QLatin1Char('\r') && j + 1 < p_source.size() &&
      p_source[j + 1] == QLatin1Char('\n')) {
    j += 2;
  } else {
    ++j;
  }
  while (j < p_source.size()) {
    qsizetype line = j;
    while (line < p_source.size() &&
           (p_source[line] == QLatin1Char(' ') || p_source[line] == QLatin1Char('\t'))) {
      ++line;
    }
    if (p_source.sliced(line).startsWith(label)) {
      const qsizetype afterLabel = line + label.size();
      if (afterLabel >= p_source.size() || !isPhpIdentChar(p_source[afterLabel])) {
        p_pos = afterLabel;
        return true;
      }
    }
    while (j < p_source.size() && p_source[j] != QLatin1Char('\n') &&
           p_source[j] != QLatin1Char('\r')) {
      ++j;
    }
    if (j < p_source.size()) {
      if (p_source[j] == QLatin1Char('\r') && j + 1 < p_source.size() &&
          p_source[j + 1] == QLatin1Char('\n')) {
        j += 2;
      } else {
        ++j;
      }
    }
  }
  p_pos = p_source.size();
  return true;
}

enum class HtmlTagScanResult {
  NotHtmlTag,
  ClosedWithoutPhp,
  FoundPhpOpenTag,
};

HtmlTagScanResult tryScanHtmlTagForPhpOpen(QStringView p_source, qsizetype &p_pos) {
  if (p_pos + 2 >= p_source.size() || p_source[p_pos] != QLatin1Char('<')) {
    return HtmlTagScanResult::NotHtmlTag;
  }
  qsizetype j = p_pos + 1;
  const QChar first = p_source[j];
  if (!((first >= QLatin1Char('A') && first <= QLatin1Char('Z')) ||
        (first >= QLatin1Char('a') && first <= QLatin1Char('z')))) {
    return HtmlTagScanResult::NotHtmlTag;
  }
  ++j;
  while (j < p_source.size()) {
    const QChar ch = p_source[j];
    if (ch.isLetterOrNumber() || ch == QLatin1Char(':') || ch == QLatin1Char('_') ||
        ch == QLatin1Char('-')) {
      ++j;
    } else {
      break;
    }
  }
  // Only tags with whitespace before attributes can contain quoted attribute PHP tags.
  if (j >= p_source.size() || !p_source[j].isSpace()) {
    return HtmlTagScanResult::NotHtmlTag;
  }
  while (j < p_source.size()) {
    while (j < p_source.size() && p_source[j].isSpace()) {
      ++j;
    }
    if (j >= p_source.size()) {
      return HtmlTagScanResult::NotHtmlTag;
    }
    if (isPhpOpenTagAt(p_source, j)) {
      return HtmlTagScanResult::FoundPhpOpenTag;
    }
    if (p_source[j] == QLatin1Char('>')) {
      p_pos = j + 1;
      return HtmlTagScanResult::ClosedWithoutPhp;
    }
    if (p_source[j] == QLatin1Char('/') && j + 1 < p_source.size() &&
        p_source[j + 1] == QLatin1Char('>')) {
      p_pos = j + 2;
      return HtmlTagScanResult::ClosedWithoutPhp;
    }
    // Expect an HTML attribute name.
    const QChar nameStart = p_source[j];
    if (!((nameStart >= QLatin1Char('A') && nameStart <= QLatin1Char('Z')) ||
          (nameStart >= QLatin1Char('a') && nameStart <= QLatin1Char('z')) ||
          nameStart == QLatin1Char('_') || nameStart == QLatin1Char(':'))) {
      return HtmlTagScanResult::NotHtmlTag;
    }
    ++j;
    while (j < p_source.size()) {
      const QChar ch = p_source[j];
      if (ch.isLetterOrNumber() || ch == QLatin1Char('-') || ch == QLatin1Char('_') ||
          ch == QLatin1Char(':') || ch == QLatin1Char('.')) {
        ++j;
      } else {
        break;
      }
    }
    while (j < p_source.size() && p_source[j].isSpace()) {
      ++j;
    }
    if (j < p_source.size() && p_source[j] == QLatin1Char('=')) {
      ++j;
      while (j < p_source.size() && p_source[j].isSpace()) {
        ++j;
      }
      if (j >= p_source.size()) {
        return HtmlTagScanResult::NotHtmlTag;
      }
      if (isPhpOpenTagAt(p_source, j)) {
        return HtmlTagScanResult::FoundPhpOpenTag;
      }
      if (p_source[j] == QLatin1Char('"') || p_source[j] == QLatin1Char('\'')) {
        const QChar quote = p_source[j++];
        bool closed = false;
        while (j < p_source.size()) {
          if (isPhpOpenTagAt(p_source, j)) {
            return HtmlTagScanResult::FoundPhpOpenTag;
          }
          if (p_source[j] == quote) {
            ++j;
            closed = true;
            break;
          }
          ++j;
        }
        if (!closed) {
          return HtmlTagScanResult::NotHtmlTag;
        }
      } else {
        // Unquoted attribute value.
        while (j < p_source.size() && !p_source[j].isSpace() && p_source[j] != QLatin1Char('>')) {
          if (isPhpOpenTagAt(p_source, j)) {
            return HtmlTagScanResult::FoundPhpOpenTag;
          }
          ++j;
        }
      }
    }
  }
  return HtmlTagScanResult::NotHtmlTag;
}

bool shouldPrimePhpSource(const KSyntaxHighlighting::Definition &p_definition,
                          QStringView p_source) {
  if (p_definition.name() != QLatin1String("PHP (HTML)")) {
    return false;
  }
  qsizetype i = 0;
  while (i < p_source.size() && p_source[i].isSpace()) {
    ++i;
  }
  if (i >= p_source.size() || p_source[i] == QLatin1Char('<')) {
    return false;
  }
  while (i < p_source.size()) {
    const QChar ch = p_source[i];
    if (ch == QLatin1Char('\'') || ch == QLatin1Char('"') || ch == QLatin1Char('`')) {
      if (ch == QLatin1Char('`') || !isPhpQuotePrefix(p_source, i)) {
        const QChar quote = ch;
        ++i;
        while (i < p_source.size()) {
          if (p_source[i] == QLatin1Char('\\') && i + 1 < p_source.size()) {
            i += 2;
            continue;
          }
          if (p_source[i] == quote) {
            ++i;
            break;
          }
          ++i;
        }
        continue;
      }
    } else if (ch == QLatin1Char('<') && trySkipHeredocOrNowdoc(p_source, i)) {
      continue;
    } else if (ch == QLatin1Char('/') && i + 1 < p_source.size() &&
               p_source[i + 1] == QLatin1Char('/') &&
               !(i > 0 && p_source[i - 1] == QLatin1Char(':'))) {
      i += 2;
      while (i < p_source.size() && p_source[i] != QLatin1Char('\n') &&
             p_source[i] != QLatin1Char('\r')) {
        if (p_source[i] == QLatin1Char('?') && i + 1 < p_source.size() &&
            p_source[i + 1] == QLatin1Char('>')) {
          // In PHP, ?> terminates a single-line comment and exits PHP mode.
          return true;
        }
        ++i;
      }
      continue;
    } else if (ch == QLatin1Char('/') && i + 1 < p_source.size() &&
               p_source[i + 1] == QLatin1Char('*')) {
      i += 2;
      while (i + 1 < p_source.size() &&
             !(p_source[i] == QLatin1Char('*') && p_source[i + 1] == QLatin1Char('/'))) {
        ++i;
      }
      i = qMin(i + 2, p_source.size());
      continue;
    } else if (ch == QLatin1Char('#') &&
               !(i + 1 < p_source.size() && p_source[i + 1] == QLatin1Char('[')) &&
               (i == 0 || !isPhpIdentChar(p_source[i - 1]))) {
      ++i;
      while (i < p_source.size() && p_source[i] != QLatin1Char('\n') &&
             p_source[i] != QLatin1Char('\r')) {
        if (p_source[i] == QLatin1Char('?') && i + 1 < p_source.size() &&
            p_source[i + 1] == QLatin1Char('>')) {
          return true;
        }
        ++i;
      }
      continue;
    } else if (ch == QLatin1Char('?') && i + 1 < p_source.size() &&
               p_source[i + 1] == QLatin1Char('>')) {
      // Closing tag before any open tag indicates the snippet begins in PHP mode.
      return true;
    } else if (isPhpOpenTagAt(p_source, i)) {
      return false;
    } else if (ch == QLatin1Char('<')) {
      const auto scan = tryScanHtmlTagForPhpOpen(p_source, i);
      if (scan == HtmlTagScanResult::FoundPhpOpenTag) {
        return false;
      }
      if (scan == HtmlTagScanResult::ClosedWithoutPhp) {
        continue;
      }
    }
    ++i;
  }
  return true;
}
} // namespace

void vte::syntax::registerCustomSearchPaths(const QStringList &p_paths) {
  auto &config = configuration();
  QMutexLocker lock(&config.mutex);
  if (config.frozen) {
    if (!p_paths.isEmpty() && p_paths != config.paths) {
      qWarning() << "Syntax search paths must be registered once before catalog access";
    }
    return;
  }
  config.paths = p_paths;
  config.frozen = true;
}

std::unique_ptr<KSyntaxHighlighting::Repository> vte::syntax::createRepository() {
  InitializationTrace perf("syntax.create_repository");
  const auto snapshot = catalogSnapshot();
  perf.checkpoint("catalog_acquired");
  auto repository = cloneCatalog(*snapshot);
  perf.checkpoint("metadata_cloned");
  return repository;
}

KSyntaxHighlighting::Repository &vte::syntax::threadRepository() {
  // Used only by native UI catalog consumers. Batch contexts always own their
  // repository, so an isolated sensitive operation never populates this cache.
  thread_local std::shared_ptr<const KSyntaxHighlighting::Repository::CatalogSnapshot> snapshot;
  thread_local std::unique_ptr<KSyntaxHighlighting::Repository> repository;
  const auto current = catalogSnapshot();
  if (snapshot != current) {
    repository = cloneCatalog(*current);
    snapshot = current;
  }
  return *repository;
}

void SyntaxHighlighting::refreshCatalog() {
  auto &config = configuration();
  QMutexLocker lock(&config.mutex);
  config.snapshot.reset();
}

KSyntaxHighlighting::Definition
vte::syntax::definitionForSyntax(KSyntaxHighlighting::Repository &p_repository,
                                 const QString &p_syntax) {
  if (p_syntax.isEmpty()) {
    return {};
  }
  const auto extension = p_repository.definitionForFileName(QStringLiteral("vnotex.") + p_syntax);
  if (extension.isValid()) {
    return extension;
  }
  const QString key = p_syntax.toLower();
  // Extension lookup deliberately precedes aliases, preserving host overrides
  // and case-sensitive extensions such as C (C++, not C).
  static const QHash<QString, QString> aliases = {
      {QStringLiteral("shell"), QStringLiteral("bash")},
      {QStringLiteral("sh"), QStringLiteral("bash")},
      {QStringLiteral("powershell"), QStringLiteral("ps1")},
      {QStringLiteral("javascript"), QStringLiteral("js")},
      {QStringLiteral("typescript"), QStringLiteral("ts")},
      {QStringLiteral("python"), QStringLiteral("py")},
      {QStringLiteral("rust"), QStringLiteral("rs")}};
  const auto alias = aliases.constFind(key);
  if (alias != aliases.cend()) {
    const auto definition = p_repository.definitionForFileName(QStringLiteral("vnotex.") + *alias);
    if (definition.isValid()) {
      return definition;
    }
  }
  // Also recognize uppercase aliases without changing extension-first lookup.
  if (key != p_syntax) {
    const auto definition = p_repository.definitionForFileName(QStringLiteral("vnotex.") + key);
    if (definition.isValid()) {
      return definition;
    }
  }
  // The native resolver also honors definition-provided alternative names.
  return p_repository.definitionForName(p_syntax);
}

KSyntaxHighlighting::Theme vte::syntax::resolveTheme(KSyntaxHighlighting::Repository &p_repository,
                                                     const QString &p_selector, bool p_dark) {
  auto theme = p_repository.theme(p_selector);
  if (theme.isValid()) {
    theme = p_repository.themeFromFile(theme.filePath());
  }
  if (!theme.isValid() && !p_selector.isEmpty()) {
    theme = p_repository.themeFromFile(p_selector);
  }
  if (!theme.isValid()) {
    theme = p_repository.defaultTheme(p_dark ? KSyntaxHighlighting::Repository::DarkTheme
                                             : KSyntaxHighlighting::Repository::LightTheme);
    theme = p_repository.themeFromFile(theme.filePath());
  }
  if (!theme.isValid()) {
    // A cached custom override may also shadow the native default after its file
    // disappears or becomes malformed. Only this failure path rediscovers the
    // default catalog, without the frozen custom paths; valid switches never scan.
    KSyntaxHighlighting::Repository defaults;
    const auto fallback =
        defaults.defaultTheme(p_dark ? KSyntaxHighlighting::Repository::DarkTheme
                                     : KSyntaxHighlighting::Repository::LightTheme);
    theme = defaults.themeFromFile(fallback.filePath());
  }
  // Always load the selected file, even for persistent repositories. Cached
  // metadata cannot validate a removed/malformed file or retain current colors.
  return theme;
}

QTextCharFormat vte::syntax::textCharFormat(const KSyntaxHighlighting::Theme &p_theme,
                                            const KSyntaxHighlighting::Format &p_format) {
  using Theme = KSyntaxHighlighting::Theme;
  QTextCharFormat format;
  const QColor normal = QColor::fromRgba(p_theme.textColor(Theme::Normal));
  const QColor foreground =
      colorOr(p_format.textColor(p_theme), colorOr(normal, QColor(Qt::black)));
  format.setForeground(foreground);
  const QColor background = p_format.backgroundColor(p_theme);
  if (background.isValid() && background.alpha()) {
    format.setBackground(background);
  }
  format.setFontWeight(p_format.isBold(p_theme) ? QFont::Bold : QFont::Normal);
  format.setFontItalic(p_format.isItalic(p_theme));
  format.setFontUnderline(p_format.isUnderline(p_theme));
  format.setFontStrikeOut(p_format.isStrikeThrough(p_theme));
  const QColor selectedForeground =
      colorOr(p_format.selectedTextColor(p_theme),
              colorOr(QColor::fromRgba(p_theme.selectedTextColor(Theme::Normal)), foreground));
  const QColor selectedBackground =
      colorOr(p_format.selectedBackgroundColor(p_theme),
              colorOr(QColor::fromRgba(p_theme.selectedBackgroundColor(Theme::Normal)),
                      colorOr(QColor::fromRgba(p_theme.editorColor(Theme::TextSelection)),
                              QColor("#3874f2"))));
  format.setProperty(SyntaxHighlighting::SelectedForeground, selectedForeground);
  format.setProperty(SyntaxHighlighting::SelectedBackground, selectedBackground);
  return format;
}

struct SyntaxHighlighting::ThemeSnapshot::Data {
  // ThemeData is ref-counted, fully loaded and never mutated after publication.
  // This handle has no connection to the repository that loaded it.
  KSyntaxHighlighting::Theme theme;
};

SyntaxHighlighting::ThemeSnapshot::ThemeSnapshot()
    : name(m_name), className(m_className), css(m_css) {}

SyntaxHighlighting::ThemeSnapshot::ThemeSnapshot(const ThemeSnapshot &p_other)
    : m_data(p_other.m_data), m_name(p_other.m_name), m_className(p_other.m_className),
      m_css(p_other.m_css), name(m_name), className(m_className), css(m_css) {}

SyntaxHighlighting::ThemeSnapshot &
SyntaxHighlighting::ThemeSnapshot::operator=(const ThemeSnapshot &p_other) {
  m_data = p_other.m_data;
  m_name = p_other.m_name;
  m_className = p_other.m_className;
  m_css = p_other.m_css;
  return *this;
}

SyntaxHighlighting::ThemeSnapshot::~ThemeSnapshot() = default;
bool SyntaxHighlighting::ThemeSnapshot::isValid() const {
  return m_data && m_data->theme.isValid();
}

SyntaxHighlighting::ThemeSnapshot SyntaxHighlighting::resolveTheme(const QString &p_selector,
                                                                   bool p_dark) {
  InitializationTrace perf("syntax.resolve_theme");
  auto repository = syntax::createRepository();
  perf.checkpoint("repository_ready");
  auto data = std::make_shared<ThemeSnapshot::Data>();
  data->theme = syntax::resolveTheme(*repository, p_selector, p_dark);
  perf.checkpoint("theme_lookup_done");
  ThemeSnapshot snapshot;
  if (!data->theme.isValid()) {
    return snapshot;
  }
  using Theme = KSyntaxHighlighting::Theme;
  const auto &theme = data->theme;
  const auto normal = syntax::textCharFormat(theme, KSyntaxHighlighting::Format());
  const QString background =
      colorCss(colorOr(QColor::fromRgba(theme.editorColor(Theme::BackgroundColor)),
                       QColor(p_dark ? Qt::black : Qt::white)));
  const QString base = declarations(normal) + QStringLiteral("background-color:") + background +
                       QStringLiteral(";background-color:var(--vx-code-block-bg,") + background +
                       QStringLiteral(");");
  const QString selection = selectionDeclarations(normal);
  const QString gutter =
      QStringLiteral("color:") +
      colorCss(colorOr(QColor::fromRgba(theme.editorColor(Theme::LineNumbers)),
                       normal.foreground().color())) +
      QStringLiteral(";background-color:") +
      colorCss(colorOr(QColor::fromRgba(theme.editorColor(Theme::IconBorder)),
                       QColor::fromRgba(theme.editorColor(Theme::BackgroundColor)))) +
      QStringLiteral(";border-right-color:") +
      colorCss(colorOr(QColor::fromRgba(theme.editorColor(Theme::Separator)),
                       normal.foreground().color())) +
      ';';
  perf.checkpoint("css_values_done");
  QCryptographicHash identity(QCryptographicHash::Sha256);
  identity.addData((base + selection + gutter).toUtf8());
  // Include all custom per-definition styles in theme-change identity. Read in
  // bounded chunks through QIODevice; no theme text becomes stylesheet syntax.
  QFile file(theme.filePath());
  if (file.open(QIODevice::ReadOnly)) {
    identity.addData(&file);
  }
  perf.checkpoint("theme_file_hash_done");
  snapshot.m_className =
      QStringLiteral("vx-theme-") + QString::fromLatin1(identity.result().toHex().left(16));
  const QString pre = QStringLiteral("pre.vx-codeblock.") + snapshot.m_className;
  snapshot.m_css = pre + ',' + pre + QStringLiteral(" > code{") + base + QStringLiteral("}\n") +
                   pre + QStringLiteral("::selection,") + pre +
                   QStringLiteral(" > code::selection,") + pre +
                   QStringLiteral(" > code *::selection{") + selection + QStringLiteral("}\n") +
                   pre + QStringLiteral(" > .vx-code-gutter{") + gutter + QStringLiteral("}\n");
  snapshot.m_name = theme.name();
  snapshot.m_data = std::move(data);
  return snapshot;
}

QVector<QPair<QString, QString>> SyntaxHighlighting::themes() {
  auto repository = syntax::createRepository();
  QVector<QPair<QString, QString>> result;
  for (const auto &theme : repository->themes()) {
    result.append(qMakePair(theme.translatedName(), theme.name()));
  }
  return result;
}

QVector<QPair<QString, QString>> SyntaxHighlighting::languages() {
  auto repository = syntax::createRepository();
  QVector<QPair<QString, QString>> result;
  for (const auto &definition : repository->definitions()) {
    if (!definition.isHidden()) {
      result.append(qMakePair(definition.translatedName(), definition.name()));
    }
  }
  return result;
}

class SyntaxHighlighting::Impl : public KSyntaxHighlighting::AbstractHighlighter {
public:
  explicit Impl(const ThemeSnapshot &p_theme)
      : m_repository(syntax::createRepository()), m_owner(std::this_thread::get_id()) {
    if (p_theme.isValid()) {
      setTheme(p_theme.m_data->theme);
    }
  }

  ~Impl() override { setDefinition({}); }

  Result highlight(QStringView p_source, const QString &p_language,
                   const std::atomic_bool *p_cancelled, int p_indentation) {
    Result result;
    if (std::this_thread::get_id() != m_owner) {
      result.error = QStringLiteral("Syntax context used outside its owning thread");
      return result;
    }
    // Install before every owner-thread return and before call-local State.
    // Reverse destruction releases that State before the repository caches.
    const auto releaseState = qScopeGuard([this]() {
      m_repository->clearHighlightingState();
      m_result = nullptr;
      m_styleIndices = nullptr;
      m_lineStart = 0;
      m_suppressTokens = false;
    });
    const auto cancelled = [p_cancelled]() {
      return p_cancelled && p_cancelled->load(std::memory_order_relaxed);
    };
    if (cancelled()) {
      result.cancelled = true;
      return result;
    }
    if (!theme().isValid()) {
      result.error = QStringLiteral("Invalid native syntax theme snapshot");
      return result;
    }
    setDefinition(syntax::definitionForSyntax(*m_repository, p_language));
    if (!definition().isValid()) {
      return result;
    }
    // All source-dependent data (including embedded/dynamic grammar State) is
    // call-local. Only resolved styles, never source or tokens, survive a call.
    m_result = &result;
    QHash<int, int> styleIndices;
    m_styleIndices = &styleIndices;
    KSyntaxHighlighting::State state;
    if (shouldPrimePhpSource(definition(), p_source)) {
      // Advance state from PHP (HTML) Start into PHP/PHP::phpsource without emitting tokens.
      m_suppressTokens = true;
      state = highlightLine(QStringLiteral("<?php"), state);
      m_suppressTokens = false;
      if (!result.error.isEmpty()) {
        const auto error = result.error;
        result = Result();
        result.error = error;
        return result;
      }
    }
    qsizetype start = 0;
    while (start < p_source.size()) {
      if (cancelled()) {
        result = Result();
        result.cancelled = true;
        break;
      }
      qsizetype end = start;
      while (end < p_source.size() && p_source[end] != QLatin1Char('\n') &&
             p_source[end] != QLatin1Char('\r')) {
        ++end;
      }
      qsizetype indent = 0;
      while (indent < p_indentation && indent < end - start && p_source[start + indent].isSpace()) {
        ++indent;
      }
      if (end - start - indent > std::numeric_limits<int>::max()) {
        result = Result();
        result.error = QStringLiteral("Syntax source line exceeds native UTF-16 range limits");
        break;
      }
      m_lineStart = start + indent;
      state = highlightLine(p_source.sliced(m_lineStart, end - m_lineStart), state);
      if (!result.error.isEmpty()) {
        const auto error = result.error;
        result = Result();
        result.error = error;
        break;
      }
      if (end == p_source.size()) {
        break;
      }
      start = end + 1;
      if (p_source[end] == QLatin1Char('\r') && start < p_source.size() &&
          p_source[start] == QLatin1Char('\n')) {
        ++start;
      }
    }
    if (cancelled()) {
      result = Result();
      result.cancelled = true;
    }
    return result;
  }

protected:
  void applyFormat(int p_offset, int p_length,
                   const KSyntaxHighlighting::Format &p_format) Q_DECL_OVERRIDE {
    if (p_length <= 0) {
      return;
    }
    if (!p_format.isValid()) {
      m_result->error = QStringLiteral("Native syntax definition could not be loaded");
      return;
    }
    if (m_suppressTokens) {
      return;
    }
    const int id = p_format.id();
    int cachedIndex = m_formatIndices.value(id, -1);
    if (cachedIndex < 0) {
      auto format = syntax::textCharFormat(theme(), p_format);
      const StyleKey key(format);
      cachedIndex = m_styleKeys.value(key, -1);
      if (cachedIndex < 0) {
        CachedStyle resolved;
        resolved.style.format = std::move(format);
        const QString css = declarations(resolved.style.format);
        const QString selection = selectionDeclarations(resolved.style.format);
        resolved.style.className = classKey("vx-syntax-", (css + selection).toUtf8());
        // More specific than base selection rules, including when stylesheets
        // from independently rendered documents are combined in any order.
        const QString selector =
            QStringLiteral("pre.vx-codeblock > code span.") + resolved.style.className;
        resolved.css = selector + '{' + css + QStringLiteral("}\n") + selector +
                       QStringLiteral("::selection{") + selection + QStringLiteral("}\n");
        cachedIndex = m_styles.size();
        m_styles.append(std::move(resolved));
        m_styleKeys.insert(key, cachedIndex);
      }
      m_formatIndices.insert(id, cachedIndex);
    }
    const auto index = m_styleIndices->constFind(cachedIndex);
    int styleIndex;
    if (index != m_styleIndices->cend()) {
      styleIndex = *index;
    } else {
      const auto &cached = m_styles[cachedIndex];
      styleIndex = m_result->styles.size();
      m_result->styles.append(cached.style);
      m_result->css += cached.css;
      m_styleIndices->insert(cachedIndex, styleIndex);
    }
    const qsizetype offset = m_lineStart + p_offset;
    if (!m_result->tokens.isEmpty()) {
      auto &last = m_result->tokens.last();
      if (last.styleIndex == styleIndex && last.offset + last.length == offset) {
        last.length += p_length;
        return;
      }
    }
    m_result->tokens.append({offset, p_length, styleIndex});
  }

private:
  friend struct SyntaxHighlightingAccess;
  struct CachedStyle {
    Style style;
    QString css;
  };
  std::unique_ptr<KSyntaxHighlighting::Repository> m_repository;
  const std::thread::id m_owner;
  QHash<int, int> m_formatIndices;
  QHash<StyleKey, int> m_styleKeys;
  QVector<CachedStyle> m_styles;
  Result *m_result = nullptr;
  QHash<int, int> *m_styleIndices = nullptr;
  qsizetype m_lineStart = 0;
  bool m_suppressTokens = false;
};

SyntaxHighlighting::SyntaxHighlighting(const ThemeSnapshot &p_theme)
    : m_impl(std::make_unique<Impl>(p_theme)) {}
SyntaxHighlighting::~SyntaxHighlighting() = default;

SyntaxHighlighting::Result SyntaxHighlighting::highlight(QStringView p_source,
                                                         const QString &p_language,
                                                         const std::atomic_bool *p_cancelled) {
  return m_impl->highlight(p_source, p_language, p_cancelled, 0);
}

SyntaxHighlighting::Result SyntaxHighlightingAccess::highlight(SyntaxHighlighting &p_context,
                                                               QStringView p_source,
                                                               const QString &p_language,
                                                               int p_indentation) {
  return p_context.m_impl->highlight(p_source, p_language, nullptr, p_indentation);
}

const KSyntaxHighlighting::Repository &
SyntaxHighlightingAccess::repository(const SyntaxHighlighting &p_context) {
  Q_ASSERT(std::this_thread::get_id() == p_context.m_impl->m_owner);
  return *p_context.m_impl->m_repository;
}

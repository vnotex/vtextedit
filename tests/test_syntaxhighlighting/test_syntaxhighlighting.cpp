#include <texteditor/syntaxhighlighting_p.h>
#include <vtextedit/syntaxhighlighting.h>
#include <vtextedit/vtexteditor.h>

#include <AbstractHighlighter>
#include <Format>
#include <Repository>
#include <State>
#include <definition_p.h>
#include <repository_p.h>
#include <state_p.h>

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSet>
#include <QTemporaryDir>
#include <QtTest>

#include <algorithm>
#include <future>
#include <type_traits>

using namespace vte;
namespace KSyntaxHighlighting {
// Repository's private friend: read-only, defined only in this test translation
// unit. No call to a non-exported private function crosses the engine DLL boundary.
class RepositoryTestAccess {
public:
  static bool stateCachesEmpty(const Repository &p_repository) {
    for (const auto &definition : p_repository.d->m_flatDefs) {
      if (definition.isValid() && !DefinitionData::get(definition)->unify.isEmpty()) {
        return false;
      }
    }
    return true;
  }

  static bool dynamicRegexCacheEmpty(const Repository &p_repository) {
    return p_repository.d->m_dynamicRegexpCache.isEmpty();
  }
};
} // namespace KSyntaxHighlighting

namespace {
class RecordingHighlighter : public KSyntaxHighlighting::AbstractHighlighter {
public:
  KSyntaxHighlighting::State line(QStringView p_source, const KSyntaxHighlighting::State &p_state) {
    spans.clear();
    return highlightLine(p_source, p_state);
  }

  QStringList spans;

protected:
  void applyFormat(int p_offset, int p_length,
                   const KSyntaxHighlighting::Format &p_format) override {
    spans.append(QStringLiteral("%1:%2:%3").arg(p_offset).arg(p_length).arg(p_format.name()));
  }
};

bool writeFile(const QString &p_path, const QByteArray &p_data) {
  QFile file(p_path);
  return file.open(QIODevice::WriteOnly) && file.write(p_data) == p_data.size();
}

QByteArray themeData(const QString &p_markerColor) {
  const QJsonObject marker{{QStringLiteral("text-color"), p_markerColor},
                           {QStringLiteral("background-color"), QStringLiteral("#445566")},
                           {QStringLiteral("selected-text-color"), QStringLiteral("#102030")},
                           {QStringLiteral("selected-background-color"), QStringLiteral("#708090")},
                           {QStringLiteral("bold"), true},
                           {QStringLiteral("italic"), true},
                           {QStringLiteral("underline"), true},
                           {QStringLiteral("strike-through"), true}};
  return QJsonDocument(
             QJsonObject{
                 {QStringLiteral("metadata"),
                  QJsonObject{{QStringLiteral("name"), QStringLiteral("VTE </style> fixture")},
                              {QStringLiteral("revision"), 1}}},
                 {QStringLiteral("text-styles"),
                  QJsonObject{
                      {QStringLiteral("Normal"),
                       QJsonObject{{QStringLiteral("text-color"), QStringLiteral("#112233")}}},
                      {QStringLiteral("Comment"),
                       QJsonObject{{QStringLiteral("text-color"), QStringLiteral("#337755")}}},
                      {QStringLiteral("String"),
                       QJsonObject{{QStringLiteral("text-color"), QStringLiteral("#773355")}}},
                      {QStringLiteral("Keyword"),
                       QJsonObject{{QStringLiteral("text-color"), QStringLiteral("#1133aa")}}}}},
                 {QStringLiteral("editor-colors"),
                  QJsonObject{{QStringLiteral("BackgroundColor"), QStringLiteral("#f0f1f2")},
                              {QStringLiteral("TextSelection"), QStringLiteral("#123456")},
                              {QStringLiteral("IconBorder"), QStringLiteral("#eeeeee")},
                              {QStringLiteral("LineNumbers"), QStringLiteral("#777777")},
                              {QStringLiteral("Separator"), QStringLiteral("#999999")}}},
                 {QStringLiteral("custom-styles"),
                  QJsonObject{{QStringLiteral("VTE Test Syntax"),
                               QJsonObject{{QStringLiteral("Marker"), marker}}}}}})
      .toJson();
}

void compareResults(const SyntaxHighlighting::Result &p_left,
                    const SyntaxHighlighting::Result &p_right) {
  QCOMPARE(p_left.error, p_right.error);
  QCOMPARE(p_left.cancelled, p_right.cancelled);
  QCOMPARE(p_left.tokens.size(), p_right.tokens.size());
  QCOMPARE(p_left.styles.size(), p_right.styles.size());
  QCOMPARE(p_left.css, p_right.css);
  for (int i = 0; i < p_left.tokens.size(); ++i) {
    QCOMPARE(p_left.tokens[i].offset, p_right.tokens[i].offset);
    QCOMPARE(p_left.tokens[i].length, p_right.tokens[i].length);
    QCOMPARE(p_left.tokens[i].styleIndex, p_right.tokens[i].styleIndex);
  }
  for (int i = 0; i < p_left.styles.size(); ++i) {
    QCOMPARE(p_left.styles[i].className, p_right.styles[i].className);
    QCOMPARE(p_left.styles[i].format, p_right.styles[i].format);
  }
}

QColor foregroundAt(const SyntaxHighlighting::Result &p_result, qsizetype p_offset) {
  for (const auto &token : p_result.tokens) {
    if (token.offset <= p_offset && p_offset < token.offset + token.length) {
      return p_result.styles[token.styleIndex].format.foreground().color();
    }
  }
  return {};
}
} // namespace

class TestSyntaxHighlighting : public QObject {
  Q_OBJECT
private slots:
  void initTestCase();
  void languageAliases_data();
  void languageAliases();
  void sourceRanges_data();
  void sourceRanges();
  void multilineStateAndIndependentCalls();
  void dynamicCaptureIsolation();
  void wrapperReleasesSourceCaches();
  void retainedNativeStateSurvivesCacheRelease();
  void customStylesAndSafeCss();
  void immutableThemeSnapshots();
  void independentThreadContexts();
  void cancellationAndIsolation();
  void catalogAndUnknownLanguage();
  void registrationIsFrozen();

private:
  QTemporaryDir m_directory;
  SyntaxHighlighting::ThemeSnapshot m_theme;
};

void TestSyntaxHighlighting::initTestCase() {
  QVERIFY(m_directory.isValid());
  QVERIFY(QDir().mkpath(m_directory.filePath(QStringLiteral("syntax"))));
  QVERIFY(QDir().mkpath(m_directory.filePath(QStringLiteral("themes"))));
  const QByteArray grammar = R"xml(<?xml version="1.0" encoding="UTF-8"?>
<language name="VTE Test Syntax" section="Other" version="1" kateversion="5.79"
          extensions="*.vtefixture" priority="1000" author="VTE tests" license="MIT">
  <highlighting>
    <contexts>
      <context name="Normal" attribute="Normal" lineEndContext="#stay">
        <DetectChar char="@" attribute="Marker"/>
        <DetectChar char="&quot;" attribute="String" context="String"/>
        <Detect2Chars char="/" char1="*" attribute="Comment" context="Comment"/>
      </context>
      <context name="String" attribute="String" lineEndContext="#stay">
        <DetectChar char="&quot;" attribute="String" context="#pop"/>
      </context>
      <context name="Comment" attribute="Comment" lineEndContext="#stay">
        <Detect2Chars char="*" char1="/" attribute="Comment" context="#pop"/>
      </context>
    </contexts>
    <itemDatas>
      <itemData name="Normal" defStyleNum="dsNormal"/>
      <itemData name="Marker" defStyleNum="dsKeyword" color="#ff0000" selColor="#00ff00"/>
      <itemData name="String" defStyleNum="dsString"/>
      <itemData name="Comment" defStyleNum="dsComment"/>
    </itemDatas>
  </highlighting>
  <general><keywords casesensitive="1"/></general>
</language>)xml";
  QVERIFY(writeFile(m_directory.filePath(QStringLiteral("syntax/vtefixture.xml")), grammar));
  auto collision = grammar;
  collision.replace("name=\"VTE Test Syntax\"", "name=\"vtefixture\"");
  collision.replace("*.vtefixture", "*.vtenamecollision");
  QVERIFY(writeFile(m_directory.filePath(QStringLiteral("syntax/namecollision.xml")), collision));
  const QByteArray broken = R"xml(<language name="VTE Broken Syntax" section="Other"
    version="1" kateversion="5.79" extensions="*.vtebroken">
    <highlighting><contexts><context name="Normal" attribute="Missing" lineEndContext="#stay"/>
    </contexts></highlighting></language>)xml";
  QVERIFY(writeFile(m_directory.filePath(QStringLiteral("syntax/broken.xml")), broken));
  const auto path = m_directory.filePath(QStringLiteral("themes/vtefixture.theme"));
  QVERIFY(writeFile(path, themeData(QStringLiteral("#abcdef"))));
  VTextEditor::addSyntaxCustomSearchPaths({m_directory.path()});
  m_theme = SyntaxHighlighting::resolveTheme(path);
  QVERIFY(m_theme.isValid());
  static_assert(std::is_copy_assignable_v<SyntaxHighlighting::ThemeSnapshot>);
  static_assert(!std::is_assignable_v<decltype(m_theme.css), QString>);
}

void TestSyntaxHighlighting::languageAliases_data() {
  QTest::addColumn<QString>("shortName");
  QTest::addColumn<QString>("longName");
  QTest::addColumn<QString>("source");
  QTest::newRow("cpp") << QStringLiteral("cpp") << QStringLiteral("C++")
                       << QStringLiteral("int main() { return 1; }");
  QTest::newRow("javascript") << QStringLiteral("js") << QStringLiteral("JavaScript")
                              << QStringLiteral("const x = `hello ${name}`;");
  QTest::newRow("typescript") << QStringLiteral("ts") << QStringLiteral("TypeScript")
                              << QStringLiteral("interface X { value: string; }");
  QTest::newRow("python") << QStringLiteral("py") << QStringLiteral("Python")
                          << QStringLiteral("def f(x):\n\treturn f\"{x}\"");
  QTest::newRow("rust") << QStringLiteral("rs") << QStringLiteral("Rust")
                        << QStringLiteral("fn main() { let x = 1u32; }");
  QTest::newRow("shell") << QStringLiteral("sh") << QStringLiteral("shell")
                         << QStringLiteral("if true; then echo \"$HOME\"; fi");
  QTest::newRow("bash") << QStringLiteral("bash") << QStringLiteral("SH")
                        << QStringLiteral("# comment\necho '${HOME}'");
  QTest::newRow("powershell") << QStringLiteral("ps1") << QStringLiteral("PowerShell")
                              << QStringLiteral("$x = Get-Item \"$HOME\" # comment");
  QTest::newRow("latex") << QStringLiteral("tex") << QStringLiteral("LaTeX")
                         << QStringLiteral("$$\n\\alpha + \\frac{1}{2}\n$$");
  QTest::newRow("typst") << QStringLiteral("typ") << QStringLiteral("Typst")
                         << QStringLiteral("#let x = 1\n$ alpha + x $");
  QTest::newRow("custom-name") << QStringLiteral("vtefixture") << QStringLiteral("vte test syntax")
                               << QStringLiteral("@ /* comment */");
}

void TestSyntaxHighlighting::languageAliases() {
  QFETCH(QString, shortName);
  QFETCH(QString, longName);
  QFETCH(QString, source);
  SyntaxHighlighting first(m_theme), second(m_theme);
  const auto a = first.highlight(source, shortName);
  const auto b = second.highlight(source, longName);
  QVERIFY2(a.error.isEmpty(), qPrintable(a.error));
  QVERIFY(!a.tokens.isEmpty());
  compareResults(a, b);
}

void TestSyntaxHighlighting::sourceRanges_data() {
  QTest::addColumn<QString>("source");
  QTest::newRow("empty") << QString();
  QTest::newRow("blank-final-line") << QStringLiteral("\n\n");
  QTest::newRow("no-final-newline") << QStringLiteral("\t@ \"<script>&amp;\"");
  QTest::newRow("unicode-crlf") << QStringLiteral("\t@ \"\U0001D11E<&>\"\r\n\r\n/* β\rγ */\n@");
  QTest::newRow("trailing-newline") << QStringLiteral("  @\n\t\n");
}

void TestSyntaxHighlighting::sourceRanges() {
  QFETCH(QString, source);
  const auto original = source;
  SyntaxHighlighting context(m_theme);
  const auto result = context.highlight(source, QStringLiteral("vtefixture"));
  QVERIFY2(result.error.isEmpty(), qPrintable(result.error));
  QVERIFY(!result.cancelled);
  QString reconstructed;
  qsizetype offset = 0;
  for (const auto &token : result.tokens) {
    QVERIFY(token.offset >= offset);
    QVERIFY(token.length > 0);
    QVERIFY(token.offset <= source.size());
    QVERIFY(token.length <= source.size() - token.offset);
    QVERIFY(token.styleIndex >= 0 && token.styleIndex < result.styles.size());
    QVERIFY(token.offset == 0 || !source[token.offset].isLowSurrogate());
    const auto end = token.offset + token.length;
    QVERIFY(end == source.size() || !source[end].isLowSurrogate());
    reconstructed += QStringView(source).sliced(offset, token.offset - offset);
    reconstructed += QStringView(source).sliced(token.offset, token.length);
    offset = end;
  }
  reconstructed += QStringView(source).sliced(offset);
  QCOMPARE(reconstructed, original);
  QCOMPARE(source, original);
}

void TestSyntaxHighlighting::multilineStateAndIndependentCalls() {
  SyntaxHighlighting context(m_theme);
  const QString source = QStringLiteral("/* open\ncontinued */ @\n\"multi\nline\"");
  const auto result = context.highlight(source, QStringLiteral("vtefixture"));
  QCOMPARE(foregroundAt(result, source.indexOf(QStringLiteral("continued"))), QColor("#337755"));
  QCOMPARE(foregroundAt(result, source.indexOf(QStringLiteral("line"))), QColor("#773355"));
  QCOMPARE(foregroundAt(result, source.indexOf(QLatin1Char('@'))), QColor("#abcdef"));
  context.highlight(QStringLiteral("/* unfinished"), QStringLiteral("vtefixture"));
  const auto reset = context.highlight(QStringLiteral("@"), QStringLiteral("vtefixture"));
  QCOMPARE(foregroundAt(reset, 0), QColor("#abcdef"));
  // Embedded grammars use the same per-document state and may allocate new format IDs.
  const auto html = context.highlight(QStringLiteral("<script>\nconst x = 'value';\n</script>"),
                                      QStringLiteral("html"));
  QVERIFY(html.error.isEmpty());
  QVERIFY(!html.tokens.isEmpty());
  QCOMPARE(foregroundAt(context.highlight(QStringLiteral("@"), QStringLiteral("vtefixture")), 0),
           QColor("#abcdef"));
}

void TestSyntaxHighlighting::customStylesAndSafeCss() {
  SyntaxHighlighting first(m_theme), second(m_theme);
  const auto a =
      first.highlight(QStringLiteral("@ <script>&\"secret\""), QStringLiteral("vtefixture"));
  const auto b =
      second.highlight(QStringLiteral("@ <script>&\"secret\""), QStringLiteral("VTE Test Syntax"));
  compareResults(a, b);
  QVERIFY(!a.tokens.isEmpty());
  const auto &style = a.styles[a.tokens.first().styleIndex];
  QCOMPARE(style.format.foreground().color(), QColor("#abcdef"));
  QCOMPARE(style.format.background().color(), QColor("#445566"));
  QCOMPARE(style.format.fontWeight(), int(QFont::Bold));
  QVERIFY(style.format.fontItalic());
  QVERIFY(style.format.fontUnderline());
  QVERIFY(style.format.fontStrikeOut());
  QCOMPARE(style.format.property(SyntaxHighlighting::SelectedForeground).value<QColor>(),
           QColor("#102030"));
  QCOMPARE(style.format.property(SyntaxHighlighting::SelectedBackground).value<QColor>(),
           QColor("#708090"));
  const auto css = m_theme.css + a.css;
  QVERIFY(css.contains(QStringLiteral("color:#abcdefff")));
  QVERIFY(css.contains(QStringLiteral("background-color:#445566ff")));
  QVERIFY(css.contains(QStringLiteral("color:#102030ff;background-color:#708090ff")));
  QVERIFY(css.contains(QStringLiteral("text-decoration:underline line-through")));
  QVERIFY(css.contains(QStringLiteral(" > .vx-code-gutter{")));
  QVERIFY(css.contains(QStringLiteral("pre.vx-codeblock.") + m_theme.className +
                       QStringLiteral(" > code{")));
  QVERIFY(!css.contains(QLatin1Char('<')));
  QVERIFY(!css.contains(QStringLiteral("secret")));
  QVERIFY(!css.contains(QStringLiteral("VTE")));
  QVERIFY(!css.contains(QStringLiteral("url(")));
  const QRegularExpression safeClass(QStringLiteral("^vx-(syntax|theme)-[0-9a-f]{64}$"));
  QVERIFY(safeClass.match(m_theme.className).hasMatch());
  QSet<QString> classes;
  for (const auto &item : a.styles) {
    QVERIFY(safeClass.match(item.className).hasMatch());
    QVERIFY(!classes.contains(item.className));
    classes.insert(item.className);
  }
  // Encounter order and repository-local Format::id() never affect class identity.
  second.highlight(QStringLiteral("fn f() {}"), QStringLiteral("rust"));
  const auto reordered =
      second.highlight(QStringLiteral("/* comment */ @"), QStringLiteral("vtefixture"));
  QCOMPARE(reordered.styles[reordered.tokens.last().styleIndex].className, style.className);
}

void TestSyntaxHighlighting::immutableThemeSnapshots() {
  const auto path = m_directory.filePath(QStringLiteral("snapshot.theme"));
  QVERIFY(writeFile(path, themeData(QStringLiteral("#123abc"))));
  const auto oldTheme = SyntaxHighlighting::resolveTheme(path);
  QVERIFY(oldTheme.isValid());
  QVERIFY(writeFile(path, themeData(QStringLiteral("#aabbcc"))));
  const auto newTheme = SyntaxHighlighting::resolveTheme(path);
  QVERIFY(newTheme.isValid());
  QVERIFY(oldTheme.className != newTheme.className);
  QVERIFY(QFile::remove(path));
  SyntaxHighlighting oldContext(oldTheme), newContext(newTheme);
  QCOMPARE(foregroundAt(oldContext.highlight(QStringLiteral("@"), QStringLiteral("vtefixture")), 0),
           QColor("#123abc"));
  QCOMPARE(foregroundAt(newContext.highlight(QStringLiteral("@"), QStringLiteral("vtefixture")), 0),
           QColor("#aabbcc"));
  auto assigned = oldTheme;
  assigned = newTheme;
  QCOMPARE(assigned.css, newTheme.css);
  QCOMPARE(assigned.className, newTheme.className);
  QCOMPARE(oldTheme.name, assigned.name);
}

void TestSyntaxHighlighting::independentThreadContexts() {
  const auto dark = SyntaxHighlighting::resolveTheme(QString(), true);
  QVERIFY(dark.isValid());
  auto launch = [](SyntaxHighlighting::ThemeSnapshot p_theme) {
    return std::async(std::launch::async, [p_theme]() {
      SyntaxHighlighting context(p_theme);
      context.highlight(QStringLiteral("/* unfinished"), QStringLiteral("vtefixture"));
      return context.highlight(QStringLiteral("@ \"thread\""), QStringLiteral("vtefixture"));
    });
  };
  auto first = launch(m_theme);
  auto second = launch(dark);
  const auto a = first.get();
  const auto b = second.get();
  SyntaxHighlighting local(m_theme), other(dark);
  compareResults(a, local.highlight(QStringLiteral("@ \"thread\""), QStringLiteral("vtefixture")));
  compareResults(b, other.highlight(QStringLiteral("@ \"thread\""), QStringLiteral("vtefixture")));
  QVERIFY(a.styles.first().className != b.styles.first().className);
  const auto wrongThread =
      std::async(std::launch::async, [&local]() {
        return local.highlight(QStringLiteral("@"), QStringLiteral("vtefixture"));
      }).get();
  QVERIFY(!wrongThread.error.isEmpty());
  QVERIFY(wrongThread.tokens.isEmpty());
}

void TestSyntaxHighlighting::cancellationAndIsolation() {
  std::atomic_bool cancelled{true};
  SyntaxHighlighting ordinary(m_theme);
  const auto expected = ordinary.highlight(QStringLiteral("@"), QStringLiteral("vtefixture"));
  {
    // Sensitive callers own/destroy an isolated batch context before releasing
    // their authorization lease. It must not contaminate the ordinary context.
    SyntaxHighlighting isolated(m_theme);
    const auto result = isolated.highlight(QStringLiteral("/* sensitive\n@ */"),
                                           QStringLiteral("vtefixture"), &cancelled);
    QVERIFY(result.cancelled);
    QVERIFY(result.tokens.isEmpty());
    QVERIFY(result.styles.isEmpty());
    QVERIFY(result.css.isEmpty());
    QVERIFY(result.error.isEmpty());
    cancelled.store(false);
    isolated.highlight(QStringLiteral("/* sensitive"), QStringLiteral("vtefixture"), &cancelled);
    compareResults(isolated.highlight(QStringLiteral("@"), QStringLiteral("vtefixture")), expected);
  }
  compareResults(ordinary.highlight(QStringLiteral("@"), QStringLiteral("vtefixture")), expected);
}

void TestSyntaxHighlighting::catalogAndUnknownLanguage() {
  const auto languages = SyntaxHighlighting::languages();
  QVERIFY(std::any_of(languages.cbegin(), languages.cend(), [](const auto &p_item) {
    return p_item.second == QStringLiteral("VTE Test Syntax");
  }));
  const auto themes = SyntaxHighlighting::themes();
  QVERIFY(std::any_of(themes.cbegin(), themes.cend(),
                      [this](const auto &p_item) { return p_item.second == m_theme.name; }));
  const auto missing = SyntaxHighlighting::resolveTheme(QStringLiteral("not-a-registered-theme"));
  const auto fallback = SyntaxHighlighting::resolveTheme(QString());
  QVERIFY(missing.isValid());
  QCOMPARE(missing.className, fallback.className);
  SyntaxHighlighting context(m_theme);
  for (const auto &language : {QString(), QStringLiteral("not-a-language")}) {
    const auto result = context.highlight(QStringLiteral("<tag>\t\U0001D11E\r\n"), language);
    QVERIFY(result.error.isEmpty());
    QVERIFY(!result.cancelled);
    QVERIFY(result.tokens.isEmpty());
    QVERIFY(result.styles.isEmpty());
    QVERIFY(result.css.isEmpty());
  }
  // A custom extension wins over a different registered definition with that name.
  QCOMPARE(foregroundAt(context.highlight(QStringLiteral("@"), QStringLiteral("vtefixture")), 0),
           QColor("#abcdef"));
  QCOMPARE(
      foregroundAt(context.highlight(QStringLiteral("@"), QStringLiteral("vtenamecollision")), 0),
      QColor("#ff0000"));
  SyntaxHighlighting invalid{SyntaxHighlighting::ThemeSnapshot()};
  const auto error = invalid.highlight(QStringLiteral("int x;"), QStringLiteral("cpp"));
  QVERIFY(!error.error.isEmpty());
  QVERIFY(!error.cancelled);
  QVERIFY(error.tokens.isEmpty());
  QVERIFY(error.styles.isEmpty());
  QVERIFY(error.css.isEmpty());
}

void TestSyntaxHighlighting::wrapperReleasesSourceCaches() {
  using namespace KSyntaxHighlighting;
  SyntaxHighlighting context(m_theme);
  const auto &repository = SyntaxHighlightingAccess::repository(context);
  QSignalSpy reloaded(&repository, &Repository::reloaded);
  QSignalSpy aboutToReload(&repository, &Repository::aboutToReload);
  QVERIFY(reloaded.isValid());
  const auto definition = repository.definitionForFileName(QStringLiteral("note.sh"));
  QVERIFY(definition.isValid());
  const auto formats = definition.formats();
  QVERIFY(!formats.isEmpty());
  const auto *loadedDefinition = DefinitionData::get(definition);
  QVERIFY(!loadedDefinition->contexts.empty());
  const auto definitionId = loadedDefinition->id;
  QList<int> formatIds;
  for (const auto &format : formats) {
    formatIds.append(format.id());
  }
  const auto theme = repository.defaultTheme();
  const auto themeColor = theme.textColor(KSyntaxHighlighting::Theme::Normal);
  const auto assertEmpty = [](const SyntaxHighlighting &p_context) {
    const auto &actual = SyntaxHighlightingAccess::repository(p_context);
    QVERIFY(RepositoryTestAccess::stateCachesEmpty(actual));
    QVERIFY(RepositoryTestAccess::dynamicRegexCacheEmpty(actual));
  };
  // An unterminated heredoc leaves captured State and a dynamically substituted
  // delimiter expression in the native engine unless the wrapper releases both.
  const QString source = QStringLiteral("cat <<'VTE_PRIVATE_CACHE_MARKER'\nprivate body\n");
  const auto expected = context.highlight(source, QStringLiteral("sh"));
  QVERIFY(expected.error.isEmpty());
  QVERIFY(!expected.tokens.isEmpty());
  assertEmpty(context);
  compareResults(context.highlight(source, QStringLiteral("bash")), expected);
  assertEmpty(context);

  std::atomic_bool cancelled{true};
  const auto stopped = context.highlight(source, QStringLiteral("sh"), &cancelled);
  QVERIFY(stopped.cancelled);
  QVERIFY(stopped.tokens.isEmpty());
  assertEmpty(context);
  const auto plain = context.highlight(source, QStringLiteral("not-a-language"));
  QVERIFY(plain.error.isEmpty());
  QVERIFY(plain.tokens.isEmpty());
  assertEmpty(context);
  const auto error = context.highlight(QStringLiteral("source"), QStringLiteral("vtebroken"));
  QVERIFY(!error.error.isEmpty());
  QVERIFY(error.tokens.isEmpty());
  QVERIFY(error.styles.isEmpty());
  QVERIFY(error.css.isEmpty());
  assertEmpty(context);
  SyntaxHighlighting invalid{SyntaxHighlighting::ThemeSnapshot()};
  QVERIFY(!invalid.highlight(source, QStringLiteral("sh")).error.isEmpty());
  assertEmpty(invalid);

  // Cleanup does not reload, clear the definition, change IDs or mutate themes.
  QCOMPARE(reloaded.count(), 0);
  QCOMPARE(aboutToReload.count(), 0);
  QVERIFY(definition.isValid());
  QCOMPARE(DefinitionData::get(definition), loadedDefinition);
  QCOMPARE(loadedDefinition->id, definitionId);
  QVERIFY(!loadedDefinition->contexts.empty());
  const auto currentFormats = definition.formats();
  QCOMPARE(currentFormats.size(), formatIds.size());
  for (int i = 0; i < currentFormats.size(); ++i) {
    QVERIFY(currentFormats[i].isValid());
    QCOMPARE(currentFormats[i].id(), formatIds[i]);
  }
  QVERIFY(theme.isValid());
  QCOMPARE(theme.textColor(KSyntaxHighlighting::Theme::Normal), themeColor);
  compareResults(context.highlight(source, QStringLiteral("sh")), expected);
  assertEmpty(context);
}

void TestSyntaxHighlighting::retainedNativeStateSurvivesCacheRelease() {
  using namespace KSyntaxHighlighting;
  Repository repository;
  const auto definition = repository.definitionForFileName(QStringLiteral("note.sh"));
  QVERIFY(definition.isValid());
  RecordingHighlighter actual;
  actual.setDefinition(definition);
  actual.setTheme(repository.defaultTheme());
  const QString opening = QStringLiteral("cat <<'VTE_HELD_CAPTURE'");
  const QString body = QStringLiteral("held body");
  auto state = actual.line(opening, {});
  state = actual.line(body, state);
  const auto retained = state;
  QVERIFY(StateData::get(retained));
  QVERIFY(!StateData::get(retained)->topCaptures().isEmpty());
  QVERIFY(!RepositoryTestAccess::stateCachesEmpty(repository));
  QVERIFY(!RepositoryTestAccess::dynamicRegexCacheEmpty(repository));
  QSignalSpy reloaded(&repository, &Repository::reloaded);
  repository.clearHighlightingState();
  QVERIFY(RepositoryTestAccess::stateCachesEmpty(repository));
  QVERIFY(RepositoryTestAccess::dynamicRegexCacheEmpty(repository));
  QCOMPARE(state, retained);
  QVERIFY(!StateData::get(retained)->topCaptures().isEmpty());
  QVERIFY(definition.isValid());
  QCOMPARE(reloaded.count(), 0);

  Repository referenceRepository;
  RecordingHighlighter reference;
  reference.setDefinition(referenceRepository.definitionForFileName(QStringLiteral("note.sh")));
  reference.setTheme(referenceRepository.defaultTheme());
  auto referenceState = reference.line(opening, {});
  referenceState = reference.line(body, referenceState);
  for (const auto &line : {QStringLiteral("still body"), QStringLiteral("VTE_HELD_CAPTURE"),
                           QStringLiteral("if true; then echo done; fi")}) {
    state = actual.line(line, state);
    referenceState = reference.line(line, referenceState);
    QCOMPARE(actual.spans, reference.spans);
  }
  QCOMPARE(reloaded.count(), 0);
}

void TestSyntaxHighlighting::dynamicCaptureIsolation() {
  SyntaxHighlighting reused(m_theme), fresh(m_theme);
  const QString first = QStringLiteral("cat <<'VTE_PRIVATE_ONE'\nfirst value\nVTE_PRIVATE_ONE\n");
  const QString second = QStringLiteral("cat <<'VTE_PRIVATE_TWO'\nsecond value\nVTE_PRIVATE_TWO\n"
                                        "if true; then echo done; fi");
  const auto firstResult = reused.highlight(first, QStringLiteral("sh"));
  QVERIFY(firstResult.error.isEmpty());
  QVERIFY(!firstResult.tokens.isEmpty());
  compareResults(reused.highlight(second, QStringLiteral("bash")),
                 fresh.highlight(second, QStringLiteral("shell")));
  std::atomic_bool cancelled{true};
  const auto stopped = reused.highlight(first, QStringLiteral("sh"), &cancelled);
  QVERIFY(stopped.cancelled);
  QVERIFY(stopped.tokens.isEmpty());
  compareResults(reused.highlight(second, QStringLiteral("sh")),
                 fresh.highlight(second, QStringLiteral("sh")));
}

void TestSyntaxHighlighting::registrationIsFrozen() {
  QTest::ignoreMessage(QtWarningMsg,
                       "Syntax search paths must be registered once before catalog access");
  VTextEditor::addSyntaxCustomSearchPaths({m_directory.filePath(QStringLiteral("too-late"))});
  SyntaxHighlighting context(m_theme);
  QCOMPARE(foregroundAt(context.highlight(QStringLiteral("@"), QStringLiteral("vtefixture")), 0),
           QColor("#abcdef"));
}

QTEST_GUILESS_MAIN(TestSyntaxHighlighting)
#include "test_syntaxhighlighting.moc"

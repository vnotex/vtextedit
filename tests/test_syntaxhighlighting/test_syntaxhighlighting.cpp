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
#include <QScopeGuard>
#include <QSet>
#include <QTemporaryDir>
#include <QtTest>

#include <algorithm>
#include <future>
#include <tuple>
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

QByteArray themeData(const QString &p_markerColor,
                     const QString &p_name = QStringLiteral("VTE </style> fixture"),
                     int p_revision = 1, const QString &p_normalColor = QStringLiteral("#112233")) {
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
                  QJsonObject{{QStringLiteral("name"), p_name},
                              {QStringLiteral("revision"), p_revision}}},
                 {QStringLiteral("text-styles"),
                  QJsonObject{
                      {QStringLiteral("Normal"),
                       QJsonObject{{QStringLiteral("text-color"), p_normalColor}}},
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

QByteArray catalogGrammar(const QString &p_name, int p_version = 1, int p_priority = 1000,
                          const QString &p_extension = QStringLiteral("vtecatalog")) {
  return QStringLiteral(R"xml(<?xml version="1.0" encoding="UTF-8"?>
<language name="%1" alternativeNames="%1 Alias" section="Other" version="%2"
          kateversion="5.79" extensions="*.%4" mimetype="text/x-vte-catalog"
          priority="%3" author="VTE tests" license="MIT" style="C" indenter="cstyle">
  <highlighting>
    <list name="words"><item>original</item></list>
    <contexts>
      <context name="Normal" attribute="Normal" lineEndContext="#stay">
        <keyword String="words" attribute="Keyword"/>
      </context>
    </contexts>
    <itemDatas>
      <itemData name="Normal" defStyleNum="dsNormal"/>
      <itemData name="Keyword" defStyleNum="dsKeyword"/>
    </itemDatas>
  </highlighting>
  <general><keywords casesensitive="1"/></general>
</language>)xml")
      .arg(p_name)
      .arg(p_version)
      .arg(p_priority)
      .arg(p_extension)
      .toUtf8();
}

QStringList definitionMetadata(const KSyntaxHighlighting::Definition &p_definition) {
  return {p_definition.name(),
          p_definition.translatedName(),
          p_definition.filePath(),
          p_definition.section(),
          p_definition.translatedSection(),
          p_definition.author(),
          p_definition.license(),
          p_definition.style(),
          p_definition.indenter(),
          QString::number(p_definition.version()),
          QString::number(p_definition.priority()),
          QString::number(p_definition.isHidden()),
          p_definition.alternativeNames().join(';'),
          p_definition.extensions().join(';'),
          p_definition.mimeTypes().join(';')};
}

bool catalogContains(const QVector<QPair<QString, QString>> &p_catalog, const QString &p_name) {
  return std::any_of(p_catalog.cbegin(), p_catalog.cend(),
                     [&p_name](const auto &p_item) { return p_item.second == p_name; });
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
  void visualBasicDialects();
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
  void catalogSnapshotMetadata();
  void catalogSnapshotIsolation();
  void catalogRefreshMembership();
  void namedThemeSnapshotsAndFallback();
  void persistentDefaultThemeRefresh();
  void concurrentCatalogRefresh();
  void phpCodeBlockPriming();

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
  QTest::newRow("vbnet") << QStringLiteral("vbnet") << QStringLiteral("vb.net")
                         << QStringLiteral(
                                "Async Function F() As Task\nAwait Work()\nEnd Function");
  QTest::newRow("vba") << QStringLiteral("vba") << QStringLiteral("Visual Basic for Applications")
                       << QStringLiteral("Sub Main()\nMsgBox \"Hello\", vbInformation\nEnd Sub");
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

void TestSyntaxHighlighting::visualBasicDialects() {
  auto repository = syntax::createRepository();
  QCOMPARE(repository->definitionForFileName(QStringLiteral("sample.vb")).name(),
           QStringLiteral("MonoBasic"));
  QCOMPARE(repository->definitionForFileName(QStringLiteral("sample.bas")).name(),
           QStringLiteral("FreeBASIC"));
  QCOMPARE(repository->definitionForFileName(QStringLiteral("sample.cls")).name(),
           QStringLiteral("LaTeX"));

  RecordingHighlighter highlighter;
  highlighter.setTheme(repository->defaultTheme());
  highlighter.setDefinition(repository->definitionForName(QStringLiteral("vbnet")));
  highlighter.line(u"aSyNc Function F() As ULong", {});
  QVERIFY(highlighter.spans.contains(QStringLiteral("0:5:Keyword")));
  QVERIFY(highlighter.spans.contains(QStringLiteral("22:5:Data Type")));
  highlighter.line(u"$\"{{{If(True, &B10, 0)}}}\"", {});
  QVERIFY(highlighter.spans.contains(QStringLiteral("2:2:Escape")));
  QVERIFY(highlighter.spans.contains(QStringLiteral("5:2:Control Flow")));
  QVERIFY(highlighter.spans.contains(QStringLiteral("14:4:Base-N")));
  auto state = highlighter.line(u"Dim s = \"line one", {});
  highlighter.line(u"'line two\"", state);
  QCOMPARE(highlighter.spans, QStringList{QStringLiteral("0:10:String")});

  highlighter.setDefinition(repository->definitionForName(QStringLiteral("vba")));
  highlighter.line(u"#If VBA7 Then", {});
  QVERIFY(highlighter.spans.contains(QStringLiteral("0:3:Preprocessor")));
  QVERIFY(highlighter.spans.contains(QStringLiteral("4:4:Constant")));
  highlighter.line(u"Dim [If] As LongPtr", {});
  QVERIFY(highlighter.spans.contains(QStringLiteral("12:7:Data Type")));
  QVERIFY(!highlighter.spans.contains(QStringLiteral("5:2:Control Flow")));
  highlighter.line(u"msgbox \"a\"\"b\" 'ok", {});
  QVERIFY(highlighter.spans.contains(QStringLiteral("0:6:Built-in")));
  QVERIFY(highlighter.spans.contains(QStringLiteral("9:2:Escape")));
  QVERIFY(highlighter.spans.contains(QStringLiteral("14:3:Comment")));
  highlighter.line(u"Left$(Chr$(65), 1)", {});
  QVERIFY(highlighter.spans.contains(QStringLiteral("0:5:Built-in")));
  QVERIFY(highlighter.spans.contains(QStringLiteral("6:4:Built-in")));
  highlighter.line(u"End Sub'done", {});
  QVERIFY(highlighter.spans.contains(QStringLiteral("4:3:Keyword")));
  QVERIFY(highlighter.spans.contains(QStringLiteral("7:5:Comment")));
  highlighter.line(u"Close #1, #2", {});
  QVERIFY(highlighter.spans.contains(QStringLiteral("6:2:File Handle")));
  QVERIFY(highlighter.spans.contains(QStringLiteral("10:2:File Handle")));
  highlighter.line(u"d = #12/31/2026#", {});
  QVERIFY(highlighter.spans.contains(QStringLiteral("4:12:Date")));
  state = highlighter.line(u"s = \"unterminated", {});
  highlighter.line(u"rEm ignored", state);
  QCOMPARE(highlighter.spans, QStringList{QStringLiteral("0:11:Comment")});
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
  QVERIFY(css.contains(QStringLiteral("color:#abcdef;")));
  QVERIFY(css.contains(QStringLiteral("background-color:#445566;")));
  QVERIFY(css.contains(QStringLiteral("color:#102030;background-color:#708090;")));
  QVERIFY(css.contains(QStringLiteral("text-decoration:underline line-through")));
  QVERIFY(css.contains(QStringLiteral(" > .vx-code-gutter{")));
  QVERIFY(css.contains(QStringLiteral("pre.vx-codeblock.") + m_theme.className +
                       QStringLiteral(" > code{")));
  QVERIFY(css.contains(QStringLiteral(
      "background-color:#f0f1f2;background-color:var(--vx-code-block-bg,#f0f1f2);")));
  QVERIFY(!QRegularExpression(QStringLiteral("#[0-9a-fA-F]{8}\\b")).match(css).hasMatch());
  QVERIFY(!css.contains(QLatin1Char('<')));
  QVERIFY(!css.contains(QStringLiteral("secret")));
  QVERIFY(!css.contains(QStringLiteral("VTE")));
  QVERIFY(!css.contains(QStringLiteral("url(")));
  const QRegularExpression safeClass(QStringLiteral("^vx-(syntax|theme)-[0-9a-f]{16}$"));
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
  // Translucent theme colors serialize as CSS Color 3 rgba(...) rather than #RRGGBBAA.
  const auto alphaPath = m_directory.filePath(QStringLiteral("alpha.theme"));
  const auto alphaCleanup = qScopeGuard([&]() {
    QFile::remove(alphaPath);
    SyntaxHighlighting::refreshCatalog();
  });
  QVERIFY(
      writeFile(alphaPath, themeData(QStringLiteral("#abcdef"), QStringLiteral("VTE Alpha Fixture"),
                                     1, QStringLiteral("#80abcdef"))));
  const auto alphaTheme = SyntaxHighlighting::resolveTheme(alphaPath);
  QVERIFY(alphaTheme.isValid());
  QVERIFY2(alphaTheme.css.contains(QStringLiteral("color:rgba(171,205,239,0.502);")),
           qPrintable(alphaTheme.css));
  QVERIFY(
      !QRegularExpression(QStringLiteral("#[0-9a-fA-F]{8}\\b")).match(alphaTheme.css).hasMatch());
}

void TestSyntaxHighlighting::immutableThemeSnapshots() {
  const auto path = m_directory.filePath(QStringLiteral("snapshot.theme"));
  const auto cleanup = qScopeGuard([&]() {
    QFile::remove(path);
    SyntaxHighlighting::refreshCatalog();
  });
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
  SyntaxHighlighting::refreshCatalog();
  QTest::ignoreMessage(QtWarningMsg,
                       "Syntax search paths must be registered once before catalog access");
  VTextEditor::addSyntaxCustomSearchPaths({m_directory.filePath(QStringLiteral("too-late"))});
  SyntaxHighlighting context(m_theme);
  QCOMPARE(foregroundAt(context.highlight(QStringLiteral("@"), QStringLiteral("vtefixture")), 0),
           QColor("#abcdef"));
}

void TestSyntaxHighlighting::catalogSnapshotMetadata() {
  using namespace KSyntaxHighlighting;
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QString name = QStringLiteral("VTE Snapshot Winner");
  QStringList paths;
  for (const auto &part :
       {QStringLiteral("first"), QStringLiteral("second"), QStringLiteral("third")}) {
    const auto path = directory.filePath(part);
    QVERIFY(QDir().mkpath(path + QStringLiteral("/syntax")));
    QVERIFY(QDir().mkpath(path + QStringLiteral("/themes")));
    paths.append(path);
  }
  const auto firstFile = paths[0] + QStringLiteral("/syntax/winner.xml");
  const auto winnerFile = paths[1] + QStringLiteral("/syntax/winner.xml");
  const auto tieFile = paths[2] + QStringLiteral("/syntax/winner.xml");
  QVERIFY(writeFile(firstFile, catalogGrammar(name, 1, 9000)));
  QVERIFY(writeFile(winnerFile, catalogGrammar(name, 2, 2000)));
  QVERIFY(writeFile(tieFile, catalogGrammar(name, 2, 8000)));
  QVERIFY(writeFile(paths[0] + QStringLiteral("/syntax/competitor.xml"),
                    catalogGrammar(QStringLiteral("VTE Snapshot Competitor"), 1, 1000)));
  for (int i = 0; i < paths.size(); ++i) {
    QVERIFY(writeFile(paths[i] + QStringLiteral("/themes/winner.theme"),
                      themeData(QStringLiteral("#abcdef"), name, i ? 2 : 1)));
  }
  QVector<QStringList> definitions;
  QVector<QStringList> themes;
  const auto snapshot = [&]() {
    Repository seed;
    for (const auto &path : paths) {
      seed.addCustomSearchPath(path);
    }
    for (const auto &definition : seed.definitions()) {
      definitions.append(definitionMetadata(definition));
    }
    for (const auto &theme : seed.themes()) {
      themes.append({theme.name(), theme.translatedName(), theme.filePath()});
    }
    return seed.catalogSnapshot();
  }();
  // Metadata import must neither rediscover files nor depend on the dead seed.
  QVERIFY(QFile::remove(winnerFile));
  QVERIFY(QFile::remove(paths[1] + QStringLiteral("/themes/winner.theme")));
  auto copiedSnapshot = snapshot;
  copiedSnapshot = snapshot;
  Repository clone(copiedSnapshot);
  QCOMPARE(clone.customSearchPaths(), paths);
  const auto actualDefinitions = clone.definitions();
  QCOMPARE(actualDefinitions.size(), definitions.size());
  int noneCount = 0;
  for (int i = 0; i < actualDefinitions.size(); ++i) {
    QCOMPARE(definitionMetadata(actualDefinitions[i]), definitions[i]);
    noneCount += !actualDefinitions[i].isValid();
  }
  QCOMPARE(noneCount, 1);
  QVERIFY(!clone.definitionForName(QString()).isValid());
  const auto winner = clone.definitionForName(name.toLower() + QStringLiteral(" alias"));
  QVERIFY(winner.isValid());
  QCOMPARE(winner.filePath(), winnerFile);
  QCOMPARE(winner.version(), 2);
  QCOMPARE(winner.priority(), 2000);
  QCOMPARE(clone.definitionForFileName(QStringLiteral("note.vtecatalog")), winner);
  QCOMPARE(clone.definitionForMimeType(QStringLiteral("text/x-vte-catalog")), winner);
  const auto actualThemes = clone.themes();
  QCOMPARE(actualThemes.size(), themes.size());
  for (int i = 0; i < actualThemes.size(); ++i) {
    QCOMPARE((QStringList{actualThemes[i].name(), actualThemes[i].translatedName(),
                          actualThemes[i].filePath()}),
             themes[i]);
  }
  QCOMPARE(clone.theme(name).filePath(), paths[1] + QStringLiteral("/themes/winner.theme"));
  // Later explicit reload still honors the restored ordered custom paths.
  clone.reload();
  QCOMPARE(clone.definitionForName(name).filePath(), tieFile);
  QCOMPARE(clone.theme(name).filePath(), paths[2] + QStringLiteral("/themes/winner.theme"));
}

void TestSyntaxHighlighting::catalogSnapshotIsolation() {
  using namespace KSyntaxHighlighting;
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  QVERIFY(QDir().mkpath(directory.filePath(QStringLiteral("syntax"))));
  const QString name = QStringLiteral("VTE Snapshot Keywords");
  QVERIFY(
      writeFile(directory.filePath(QStringLiteral("syntax/keywords.xml")), catalogGrammar(name)));
  const auto snapshot = [&]() {
    Repository seed;
    seed.addCustomSearchPath(directory.path());
    auto definition = seed.definitionForName(name);
    definition.setKeywordList(QStringLiteral("words"), {QStringLiteral("seedOnly")});
    return seed.catalogSnapshot();
  }();
  Repository first(snapshot), second(snapshot);
  auto firstDefinition = first.definitionForName(name);
  const auto secondDefinition = second.definitionForName(name);
  QCOMPARE(secondDefinition.keywordList(QStringLiteral("words")),
           QStringList{QStringLiteral("original")});
  RecordingHighlighter changed, unchanged;
  changed.setDefinition(firstDefinition);
  unchanged.setDefinition(secondDefinition);
  changed.setTheme(first.defaultTheme());
  unchanged.setTheme(second.defaultTheme());
  changed.line(QStringLiteral("original"), {});
  const auto expected = changed.spans;
  QVERIFY(expected.contains(QStringLiteral("0:8:Keyword")));
  QVERIFY(firstDefinition.setKeywordList(QStringLiteral("words"), {QStringLiteral("mutated")}));
  changed.line(QStringLiteral("original"), {});
  QVERIFY(changed.spans != expected);
  unchanged.line(QStringLiteral("original"), {});
  QCOMPARE(unchanged.spans, expected);
  changed.line(QStringLiteral("mutated"), {});
  QVERIFY(changed.spans.contains(QStringLiteral("0:7:Keyword")));
  // Retained dynamic captures in one clone survive clearing another's caches.
  changed.setDefinition(first.definitionForFileName(QStringLiteral("note.sh")));
  unchanged.setDefinition(second.definitionForFileName(QStringLiteral("note.sh")));
  auto firstState = changed.line(QStringLiteral("cat <<'VTE_CLONE_CAPTURE'"), {});
  auto secondState = unchanged.line(QStringLiteral("cat <<'VTE_CLONE_CAPTURE'"), {});
  first.clearHighlightingState();
  for (const auto &line : {QStringLiteral("body"), QStringLiteral("VTE_CLONE_CAPTURE"),
                           QStringLiteral("if true; then echo done; fi")}) {
    firstState = changed.line(line, firstState);
    secondState = unchanged.line(line, secondState);
    QCOMPARE(changed.spans, unchanged.spans);
  }
  second.clearHighlightingState();
  changed.setDefinition(firstDefinition);
  unchanged.setDefinition(secondDefinition);
  changed.line(QStringLiteral("original"), {});
  unchanged.line(QStringLiteral("original"), {});
  QVERIFY(changed.spans != unchanged.spans);
  QCOMPARE(unchanged.spans, expected);
}

void TestSyntaxHighlighting::catalogRefreshMembership() {
  const QString name = QStringLiteral("VTE Refresh Catalog");
  const QString renamed = QStringLiteral("VTE Refreshed Theme");
  const auto grammarPath = m_directory.filePath(QStringLiteral("syntax/refresh.xml"));
  const auto themePath = m_directory.filePath(QStringLiteral("themes/refresh.theme"));
  const auto cleanup = qScopeGuard([&]() {
    QFile::remove(grammarPath);
    QFile::remove(themePath);
    SyntaxHighlighting::refreshCatalog();
  });
  SyntaxHighlighting::refreshCatalog();
  QVERIFY(!catalogContains(SyntaxHighlighting::languages(), name));
  QVERIFY(!catalogContains(SyntaxHighlighting::themes(), name));
  auto oldRepository = syntax::createRepository();
  SyntaxHighlighting oldContext(m_theme);
  QVERIFY(writeFile(grammarPath, catalogGrammar(name)));
  QVERIFY(writeFile(themePath, themeData(QStringLiteral("#abcdef"), name)));
  QVERIFY(!catalogContains(SyntaxHighlighting::languages(), name));
  QVERIFY(!catalogContains(SyntaxHighlighting::themes(), name));
  QVERIFY(oldContext.highlight(QStringLiteral("original"), QStringLiteral("vtecatalog"))
              .tokens.isEmpty());
  auto &borrowed = syntax::threadRepository();
  SyntaxHighlighting::refreshCatalog();
  // Invalidation alone cannot destroy a repository currently borrowed on a thread.
  QVERIFY(!borrowed.definitionForName(name).isValid());
  QVERIFY(catalogContains(SyntaxHighlighting::languages(), name));
  QVERIFY(catalogContains(SyntaxHighlighting::themes(), name));
  QCOMPARE(syntax::threadRepository().definitionForName(name).version(), 1);
  QVERIFY(!oldRepository->definitionForName(name).isValid());
  SyntaxHighlighting currentContext(m_theme);
  const auto expected =
      currentContext.highlight(QStringLiteral("original"), QStringLiteral("vtecatalog"));
  QVERIFY(!expected.tokens.isEmpty());
  QVERIFY(oldContext.highlight(QStringLiteral("original"), QStringLiteral("vtecatalog"))
              .tokens.isEmpty());
  auto retainedRepository = syntax::createRepository();
  QVERIFY(writeFile(grammarPath, catalogGrammar(name, 2, 2000, QStringLiteral("vterefreshed"))));
  QVERIFY(writeFile(themePath, themeData(QStringLiteral("#abcdef"), renamed, 2)));
  auto cached = syntax::createRepository();
  QCOMPARE(cached->definitionForName(name).version(), 1);
  QVERIFY(cached->definitionForFileName(QStringLiteral("note.vtecatalog")).isValid());
  QVERIFY(!cached->definitionForFileName(QStringLiteral("note.vterefreshed")).isValid());
  QVERIFY(catalogContains(SyntaxHighlighting::themes(), name));
  QVERIFY(!catalogContains(SyntaxHighlighting::themes(), renamed));
  SyntaxHighlighting::refreshCatalog();
  auto updated = syntax::createRepository();
  QCOMPARE(updated->definitionForName(name).version(), 2);
  QVERIFY(!updated->definitionForFileName(QStringLiteral("note.vtecatalog")).isValid());
  QVERIFY(updated->definitionForFileName(QStringLiteral("note.vterefreshed")).isValid());
  QVERIFY(!catalogContains(SyntaxHighlighting::themes(), name));
  QVERIFY(catalogContains(SyntaxHighlighting::themes(), renamed));
  QVERIFY(QFile::remove(grammarPath));
  QVERIFY(QFile::remove(themePath));
  QVERIFY(catalogContains(SyntaxHighlighting::languages(), name));
  QVERIFY(catalogContains(SyntaxHighlighting::themes(), renamed));
  SyntaxHighlighting::refreshCatalog();
  QVERIFY(!catalogContains(SyntaxHighlighting::languages(), name));
  QVERIFY(!catalogContains(SyntaxHighlighting::themes(), renamed));
  QVERIFY(!syntax::threadRepository().definitionForName(name).isValid());
  QCOMPARE(retainedRepository->definitionForName(name).version(), 1);
  compareResults(currentContext.highlight(QStringLiteral("original"), QStringLiteral("vtecatalog")),
                 expected);
}

void TestSyntaxHighlighting::namedThemeSnapshotsAndFallback() {
  using Theme = KSyntaxHighlighting::Theme;
  const auto path = m_directory.filePath(QStringLiteral("themes/vtefixture.theme"));
  const auto cleanup = qScopeGuard([&]() {
    writeFile(path, themeData(QStringLiteral("#abcdef")));
    SyntaxHighlighting::refreshCatalog();
  });
  auto repository = syntax::createRepository();
  const auto oldNative = syntax::resolveTheme(*repository, m_theme.name);
  const auto oldNamed = SyntaxHighlighting::resolveTheme(m_theme.name);
  const auto oldFile = SyntaxHighlighting::resolveTheme(path);
  QCOMPARE(oldNamed.className, oldFile.className);
  QVERIFY(writeFile(
      path, themeData(QStringLiteral("#aabbcc"), m_theme.name, 1, QStringLiteral("#345678"))));
  const auto newNative = syntax::resolveTheme(*repository, m_theme.name);
  QCOMPARE(QColor::fromRgba(newNative.textColor(Theme::Normal)), QColor("#345678"));
  QCOMPARE(QColor::fromRgba(oldNative.textColor(Theme::Normal)), QColor("#112233"));
  const auto newNamed = SyntaxHighlighting::resolveTheme(m_theme.name);
  const auto newFile = SyntaxHighlighting::resolveTheme(path);
  QCOMPARE(newNamed.className, newFile.className);
  QVERIFY(oldNamed.className != newNamed.className);
  SyntaxHighlighting oldContext(oldNamed), oldFileContext(oldFile);
  SyntaxHighlighting newContext(newNamed), newFileContext(newFile);
  const auto oldResult = oldContext.highlight(QStringLiteral("@"), QStringLiteral("vtefixture"));
  const auto newResult = newContext.highlight(QStringLiteral("@"), QStringLiteral("vtefixture"));
  QCOMPARE(foregroundAt(oldResult, 0), QColor("#abcdef"));
  QCOMPARE(foregroundAt(newResult, 0), QColor("#aabbcc"));
  compareResults(oldFileContext.highlight(QStringLiteral("@"), QStringLiteral("vtefixture")),
                 oldResult);
  compareResults(newFileContext.highlight(QStringLiteral("@"), QStringLiteral("vtefixture")),
                 newResult);
  QVERIFY(QFile::remove(path));
  const auto checkFallback = [&]() {
    for (bool dark : {false, true}) {
      const auto fallback = syntax::resolveTheme(*repository, QString(), dark);
      const auto missing = syntax::resolveTheme(*repository, m_theme.name, dark);
      QVERIFY(missing.isValid());
      QCOMPARE(missing.name(), fallback.name());
      QCOMPARE(missing.textColor(Theme::Normal), fallback.textColor(Theme::Normal));
      QCOMPARE(SyntaxHighlighting::resolveTheme(m_theme.name, dark).className,
               SyntaxHighlighting::resolveTheme(QString(), dark).className);
      QCOMPARE(SyntaxHighlighting::resolveTheme(path, dark).className,
               SyntaxHighlighting::resolveTheme(QString(), dark).className);
    }
  };
  checkFallback();
  QVERIFY(writeFile(path, QByteArrayLiteral("{malformed theme")));
  checkFallback();
  compareResults(newContext.highlight(QStringLiteral("@"), QStringLiteral("vtefixture")),
                 newResult);
}

void TestSyntaxHighlighting::persistentDefaultThemeRefresh() {
  using KSyntaxHighlighting::Repository;
  using KSyntaxHighlighting::Theme;
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  QVERIFY(QDir().mkpath(directory.filePath(QStringLiteral("themes"))));
  const auto path = directory.filePath(QStringLiteral("themes/default.theme"));
  Repository defaults;
  for (bool dark : {false, true}) {
    const auto candidate =
        defaults.defaultTheme(dark ? Repository::DarkTheme : Repository::LightTheme);
    const auto fallback = defaults.themeFromFile(candidate.filePath());
    QVERIFY(fallback.isValid());
    const auto name = candidate.name();
    QVERIFY(writeFile(
        path, themeData(QStringLiteral("#abcdef"), name, 1000000, QStringLiteral("#123456"))));
    Repository repository;
    repository.addCustomSearchPath(directory.path());
    const auto oldTheme = syntax::resolveTheme(repository, QString(), dark);
    QCOMPARE(QColor::fromRgba(oldTheme.textColor(Theme::Normal)), QColor("#123456"));
    QVERIFY(writeFile(
        path, themeData(QStringLiteral("#abcdef"), name, 1000000, QStringLiteral("#654321"))));
    const auto newTheme = syntax::resolveTheme(repository, QString(), dark);
    QCOMPARE(QColor::fromRgba(newTheme.textColor(Theme::Normal)), QColor("#654321"));
    const auto checkFallback = [&]() {
      for (const auto &selector :
           {QString(), name, path, QStringLiteral("missing-default-selector")}) {
        const auto actual = syntax::resolveTheme(repository, selector, dark);
        QVERIFY(actual.isValid());
        QCOMPARE(actual.name(), fallback.name());
        QCOMPARE(actual.filePath(), fallback.filePath());
        QCOMPARE(actual.textColor(Theme::Normal), fallback.textColor(Theme::Normal));
        QCOMPARE(actual.editorColor(Theme::BackgroundColor),
                 fallback.editorColor(Theme::BackgroundColor));
      }
    };
    QVERIFY(QFile::remove(path));
    checkFallback();
    QVERIFY(writeFile(path, QByteArrayLiteral("{malformed default theme")));
    checkFallback();
    QCOMPARE(QColor::fromRgba(oldTheme.textColor(Theme::Normal)), QColor("#123456"));
    QCOMPARE(QColor::fromRgba(newTheme.textColor(Theme::Normal)), QColor("#654321"));
  }
}

void TestSyntaxHighlighting::concurrentCatalogRefresh() {
  const QString name = QStringLiteral("VTE Concurrent Catalog");
  const auto path = m_directory.filePath(QStringLiteral("syntax/concurrent.xml"));
  const auto cleanup = qScopeGuard([&]() {
    QFile::remove(path);
    SyntaxHighlighting::refreshCatalog();
  });
  SyntaxHighlighting::refreshCatalog();
  QVERIFY(!catalogContains(SyntaxHighlighting::languages(), name));
  std::promise<void> ready, proceed;
  const auto resumed = proceed.get_future().share();
  const auto theme = m_theme;
  auto worker = std::async(std::launch::async, [&ready, resumed, theme, name]() {
    SyntaxHighlighting existing(theme);
    syntax::threadRepository();
    ready.set_value();
    resumed.wait();
    const bool seesAddition = syntax::threadRepository().definitionForName(name).isValid();
    SyntaxHighlighting fresh(theme);
    return std::make_tuple(
        seesAddition, existing.highlight(QStringLiteral("original"), QStringLiteral("vtecatalog")),
        fresh.highlight(QStringLiteral("original"), QStringLiteral("vtecatalog")),
        existing.highlight(QStringLiteral("@"), QStringLiteral("vtefixture")));
  });
  // Release before future destruction even if a fixture assertion aborts this case.
  bool released = false;
  const auto releaseWorker = qScopeGuard([&]() {
    if (!released) {
      proceed.set_value();
    }
  });
  ready.get_future().wait();
  QVERIFY(writeFile(path, catalogGrammar(name)));
  SyntaxHighlighting::refreshCatalog();
  proceed.set_value();
  released = true;
  SyntaxHighlighting local(m_theme);
  const auto expected = local.highlight(QStringLiteral("original"), QStringLiteral("vtecatalog"));
  QVERIFY(!expected.tokens.isEmpty());
  const auto result = worker.get();
  QVERIFY(std::get<0>(result));
  QVERIFY(std::get<1>(result).tokens.isEmpty());
  compareResults(std::get<2>(result), expected);
  compareResults(std::get<3>(result),
                 local.highlight(QStringLiteral("@"), QStringLiteral("vtefixture")));
}

void TestSyntaxHighlighting::phpCodeBlockPriming() {
  SyntaxHighlighting syntax(m_theme);

  // Reference: PHP with explicit <?php open tag.
  const QString tagged = QStringLiteral("<?php\necho $name;\nfunction greet() { return \"hi\"; }");
  const auto taggedResult = syntax.highlight(tagged, QStringLiteral("php"));
  QVERIFY(taggedResult.error.isEmpty());
  QVERIFY(!taggedResult.tokens.isEmpty());
  const qsizetype taggedPrefixLen = QStringLiteral("<?php\n").size();
  const QColor echoColor = foregroundAt(taggedResult, taggedPrefixLen);
  const QColor varColor = foregroundAt(taggedResult, taggedPrefixLen + 5);
  const QColor funcColor = foregroundAt(taggedResult, taggedPrefixLen + 12);
  const QColor strColor = foregroundAt(taggedResult, tagged.indexOf(QLatin1String("\"hi\"")));
  const QColor normalColor = QColor(QStringLiteral("#112233"));
  QVERIFY(echoColor.isValid() && echoColor != normalColor);
  QVERIFY(funcColor.isValid() && funcColor != normalColor);
  QVERIFY(strColor.isValid() && strColor != normalColor);

  // Tagless PHP snippet: primed into phpsource with exact 0-based offsets.
  const QString tagless = QStringLiteral("echo $name;\nfunction greet() { return \"hi\"; }");
  const auto taglessResult = syntax.highlight(tagless, QStringLiteral("php"));
  QVERIFY(taglessResult.error.isEmpty());
  QVERIFY(!taglessResult.tokens.isEmpty());
  QCOMPARE(taglessResult.tokens.first().offset, qsizetype(0));
  QCOMPARE(foregroundAt(taglessResult, 0), echoColor);
  QCOMPARE(foregroundAt(taglessResult, 5), varColor);
  QCOMPARE(foregroundAt(taglessResult, 12), funcColor);
  QCOMPARE(foregroundAt(taglessResult, tagless.indexOf(QLatin1String("\"hi\""))), strColor);
  QVERIFY(KSyntaxHighlighting::RepositoryTestAccess::stateCachesEmpty(
      SyntaxHighlightingAccess::repository(syntax)));

  // Tagless PHP with <?php inside a string literal must still be primed.
  const QString phpInString = QStringLiteral("$template = '<?php echo 1; ?>';\necho $template;");
  const auto phpInStringResult = syntax.highlight(phpInString, QStringLiteral("php"));
  QVERIFY(phpInStringResult.error.isEmpty());
  QCOMPARE(foregroundAt(phpInStringResult, 0), varColor);
  QCOMPARE(foregroundAt(phpInStringResult, phpInString.indexOf(QLatin1String("'<?php"))), strColor);
  QCOMPARE(foregroundAt(phpInStringResult, phpInString.indexOf(QLatin1String("echo $template"))),
           echoColor);

  // Tagless PHP containing <?xml inside a string literal must still be primed.
  const QString xmlInString = QStringLiteral("$xml = '<?xml version=\"1.0\"?>';\necho $xml;");
  const auto xmlInStringResult = syntax.highlight(xmlInString, QStringLiteral("php"));
  QVERIFY(xmlInStringResult.error.isEmpty());
  QCOMPARE(foregroundAt(xmlInStringResult, 0), varColor);
  QCOMPARE(foregroundAt(xmlInStringResult, xmlInString.indexOf(QLatin1String("echo $xml"))),
           echoColor);

  // Tagless PHP with nowdoc, binary-prefixed string, and backtick containing <?php.
  const QString nowdocPhp =
      QStringLiteral("$template = <<<'TXT'\n<?php echo 1; ?>\nTXT;\necho $template;");
  const auto nowdocResult = syntax.highlight(nowdocPhp, QStringLiteral("php"));
  QVERIFY(nowdocResult.error.isEmpty());
  QCOMPARE(foregroundAt(nowdocResult, 0), varColor);
  QCOMPARE(foregroundAt(nowdocResult, nowdocPhp.indexOf(QLatin1String("<?php"))), strColor);
  QCOMPARE(foregroundAt(nowdocResult, nowdocPhp.indexOf(QLatin1String("echo $template"))),
           echoColor);

  const QString binaryStrPhp = QStringLiteral("$bin = b'<?php echo 1; ?>';\necho $bin;");
  const auto binaryStrResult = syntax.highlight(binaryStrPhp, QStringLiteral("php"));
  QVERIFY(binaryStrResult.error.isEmpty());
  QCOMPARE(foregroundAt(binaryStrResult, 0), varColor);
  QCOMPARE(foregroundAt(binaryStrResult, binaryStrPhp.indexOf(QLatin1String("<?php"))), strColor);
  QCOMPARE(foregroundAt(binaryStrResult, binaryStrPhp.indexOf(QLatin1String("echo $bin"))),
           echoColor);

  const QString backtickPhp = QStringLiteral("$cmd = `echo <?php`;\necho $cmd;");
  const auto backtickResult = syntax.highlight(backtickPhp, QStringLiteral("php"));
  QVERIFY(backtickResult.error.isEmpty());
  QCOMPARE(foregroundAt(backtickResult, 0), varColor);
  QCOMPARE(foregroundAt(backtickResult, backtickPhp.indexOf(QLatin1String("echo $cmd"))),
           echoColor);

  // PHP comparisons followed by strings containing <?php must not look like HTML tags.
  for (const QString &comparisonPhp :
       {QStringLiteral("$ok = $x <strlen('<?php');\necho $ok;"),
        QStringLiteral("$ok = $x <PHP_VERSION . '<?php';\necho $ok;")}) {
    const auto comparisonResult = syntax.highlight(comparisonPhp, QStringLiteral("php"));
    QVERIFY(comparisonResult.error.isEmpty());
    QCOMPARE(foregroundAt(comparisonResult, 0), varColor);
    QCOMPARE(foregroundAt(comparisonResult, comparisonPhp.indexOf(QLatin1String("echo $ok"))),
             echoColor);
  }

  // Line comments terminated by ?> must still recognize initial PHP mode,
  // and punctuation-adjacent # comments must not disable priming.
  for (const QString &commentClosePhp :
       {QStringLiteral("echo $x; // explanation ?>\n<div>text</div>\n<?php echo $y; ?>"),
        QStringLiteral("echo $x; # explanation ?>\n<div>text</div>\n<?php echo $y; ?>")}) {
    const auto res = syntax.highlight(commentClosePhp, QStringLiteral("php"));
    QVERIFY(res.error.isEmpty());
    QCOMPARE(foregroundAt(res, 0), echoColor);
    QCOMPARE(foregroundAt(res, commentClosePhp.indexOf(QLatin1String("echo $y"))), echoColor);
  }
  const QString hashAfterPunct = QStringLiteral("echo $x;# <?php\necho $y;");
  const auto hashAfterPunctResult = syntax.highlight(hashAfterPunct, QStringLiteral("php"));
  QVERIFY(hashAfterPunctResult.error.isEmpty());
  QCOMPARE(foregroundAt(hashAfterPunctResult, 0), echoColor);
  QCOMPARE(foregroundAt(hashAfterPunctResult, hashAfterPunct.indexOf(QLatin1String("echo $y"))),
           echoColor);

  // Tagless PHP closing with ?> and reopening with <?php must prime initial PHP
  // and cleanly transition through HTML and back into PHP.
  const QString closeAndReopen = QStringLiteral("echo $x; ?>\n<div>hi</div>\n<?php echo $y; ?>");
  const auto closeAndReopenResult = syntax.highlight(closeAndReopen, QStringLiteral("php"));
  QVERIFY(closeAndReopenResult.error.isEmpty());
  QCOMPARE(foregroundAt(closeAndReopenResult, 0), echoColor);
  QCOMPARE(foregroundAt(closeAndReopenResult, closeAndReopen.indexOf(QLatin1String("echo $y"))),
           echoColor);

  // Mixed HTML + PHP must NOT be primed (starts in HTML mode).
  const QString mixedHtml = QStringLiteral("<div><?php echo $x; ?></div>");
  const auto mixedHtmlResult = syntax.highlight(mixedHtml, QStringLiteral("php"));
  QVERIFY(mixedHtmlResult.error.isEmpty());
  QCOMPARE(foregroundAt(mixedHtmlResult, mixedHtml.indexOf(QLatin1String("echo"))), echoColor);

  // Mixed plain text + PHP (standard, echo short tag, bare short tag, apostrophe) must NOT prime.
  for (const QString &templateSnippet :
       {QStringLiteral("hello <?php echo $x; ?>"), QStringLiteral("hello <?= $x ?>"),
        QStringLiteral("hello <? echo $x; ?>"), QStringLiteral("Don't forget <?php echo $x; ?>")}) {
    const auto res = syntax.highlight(templateSnippet, QStringLiteral("php"));
    QVERIFY(res.error.isEmpty());
    QCOMPARE(foregroundAt(res, 0), normalColor);
    const qsizetype varPos = templateSnippet.indexOf(QLatin1String("$x"));
    QCOMPARE(foregroundAt(res, varPos), varColor);
  }

  // Plain-text-prefixed HTML templates (with or without space before tag) with PHP inside
  // a quoted attribute must NOT be primed.
  const QColor htmlTagColor = foregroundAt(mixedHtmlResult, 1);
  for (const QString &htmlAttrTemplate :
       {QStringLiteral("Hello <a href=\"<?php echo $url; ?>\">link</a>"),
        QStringLiteral("Hello<a href=\"<?php echo $url; ?>\">link</a>")}) {
    const auto htmlAttrResult = syntax.highlight(htmlAttrTemplate, QStringLiteral("php"));
    QVERIFY(htmlAttrResult.error.isEmpty());
    QCOMPARE(foregroundAt(htmlAttrResult, 0), normalColor);
    QCOMPARE(foregroundAt(htmlAttrResult, htmlAttrTemplate.indexOf(QLatin1String("a "))),
             htmlTagColor);
    QCOMPARE(foregroundAt(htmlAttrResult, htmlAttrTemplate.indexOf(QLatin1String("echo"))),
             echoColor);
    QCOMPARE(foregroundAt(htmlAttrResult, htmlAttrTemplate.indexOf(QLatin1String("$url"))),
             varColor);
  }

  // Leading-whitespace tagless PHP block preserves exact offsets.
  const QString indented = QStringLiteral("    echo $name;\n    return \"hi\";");
  const auto indentedResult = syntax.highlight(indented, QStringLiteral("php"));
  QVERIFY(indentedResult.error.isEmpty());
  QCOMPARE(foregroundAt(indentedResult, 4), echoColor);
  QCOMPARE(foregroundAt(indentedResult, indented.indexOf(QLatin1String("\"hi\""))), strColor);
}

QTEST_GUILESS_MAIN(TestSyntaxHighlighting)
#include "test_syntaxhighlighting.moc"

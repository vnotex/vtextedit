#include "test_asciidoceditor.h"

#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QContextMenuEvent>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFile>
#include <QHelpEvent>
#include <QInputMethodEvent>
#include <QLabel>
#include <QMenu>
#include <QMimeData>
#include <QMouseEvent>
#include <QPointer>
#include <QPushButton>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QScrollBar>
#include <QSignalSpy>
#include <QSpinBox>
#include <QTemporaryDir>
#include <QTextBlock>
#include <QTextDocument>
#include <QTextLayout>
#include <QTextTable>
#include <QTimer>
#include <QToolTip>
#include <QXmlStreamReader>

#include <future>

#include <vtextedit/asciidocdocument.h>
#include <vtextedit/previewdata.h>
#include <vtextedit/vasciidoceditor.h>
#include <vtextedit/vtextedit.h>

using namespace tests;
using namespace vte;

namespace {
QSharedPointer<AsciiDocEditorConfig> makeConfig() {
  auto text = QSharedPointer<TextEditorConfig>::create();
  text->m_inputMode = InputMode::NormalMode;
  text->m_textFoldingEnabled = true;
  return QSharedPointer<AsciiDocEditorConfig>::create(text);
}

struct Fixture {
  VAsciiDocEditor m_editor;
  VTextEdit *m_edit;

  explicit Fixture(const QSharedPointer<AsciiDocEditorConfig> &p_config = makeConfig())
      : m_editor(p_config, QSharedPointer<TextEditorParameters>::create()),
        m_edit(m_editor.getTextEdit()) {}

  void show() {
    m_editor.resize(900, 640);
    m_editor.show();
    m_editor.activateWindow();
    QApplication::setActiveWindow(&m_editor);
    m_edit->setFocus();
  }

  void select(int p_start, int p_length = 0) {
    QTextCursor cursor(m_editor.document());
    cursor.setPosition(p_start);
    cursor.setPosition(p_start + p_length, QTextCursor::KeepAnchor);
    m_edit->setTextCursor(cursor);
  }

  QTextBlock block(int p_line) const { return m_editor.document()->findBlockByNumber(p_line); }
  QString text() const { return m_editor.document()->toPlainText(); }
};

QImage previewImage() {
  QImage image(40, 24, QImage::Format_RGB32);
  image.fill(Qt::blue);
  return image;
}

bool hasSourceRange(const QString &p_html, const QString &p_element, int p_first, int p_last) {
  const QRegularExpression tag(QStringLiteral("<%1\\b[^>]*>").arg(p_element));
  const auto first = QStringLiteral("data-source-line=\"%1\"").arg(p_first);
  const auto last = QStringLiteral("data-source-line-end=\"%1\"").arg(p_last);
  for (const auto &match : tag.globalMatch(p_html)) {
    const auto element = match.capturedView();
    if (element.contains(first) && element.contains(last) &&
        element.contains(QRegularExpression(QStringLiteral("class=\"[^\"]*\\bsource-line\\b")))) {
      return true;
    }
  }
  return false;
}
} // namespace

void TestAsciiDocEditor::testSecureEmbeddedRendering() {
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  QFile file(directory.filePath(QStringLiteral("include.adoc")));
  QVERIFY(file.open(QIODevice::WriteOnly));
  const QByteArray payload("== UnwantedHeading\n\nPrivateContents\n");
  QCOMPARE(file.write(payload), payload.size());
  file.close();

  const QString source = QStringLiteral("= Doc\n\ninclude::%1[]\n\n"
                                        "First.footnote:[One note.] Second.footnote:[Two notes.]\n")
                             .arg(file.fileName());
  const auto doc = AsciiDocDocument::parse(source);
  QVERIFY(doc);
  QCOMPARE(doc->headings().size(), 1);
  auto concurrent = std::async(std::launch::async, [doc] { return doc->renderHtml(); });
  const auto html = doc->renderHtml();
  QCOMPARE(concurrent.get(), html);
  QCOMPARE(doc->renderHtml(), html);
  QVERIFY(!html.contains(QStringLiteral("<html"), Qt::CaseInsensitive));
  QVERIFY(!html.contains(QStringLiteral("<body"), Qt::CaseInsensitive));
  QVERIFY(!html.contains(QStringLiteral("PrivateContents")));
  QVERIFY(html.contains(QStringLiteral("One note.")));
  QVERIFY(html.contains(QStringLiteral("Two notes.")));
  QCOMPARE(html.count(QStringLiteral("id=\"_footnoteref_1\"")), 1);
  QCOMPARE(html.count(QStringLiteral("id=\"_footnoteref_2\"")), 1);
  QCOMPARE(doc->source(), source);
}

void TestAsciiDocEditor::testViewerHeadings() {
  const auto doc = AsciiDocDocument::parse(
      QStringLiteral("= *Guide*\n:toc:\n:toclevels: 1\n\n[[start]]\n== First\n\n"
                     "See xref:start[Open], <<start,Jump>> and link:#start[Back].\nSecond line.\n\n"
                     "=== Nested\n\n== Last\n"));
  QVERIFY(doc);
  const auto &headings = doc->headings();
  QCOMPARE(headings.size(), 4);
  const auto original = doc->renderHtml();
  QVERIFY(!original.contains(QStringLiteral("<h1")));
  QVERIFY(!original.contains(QStringLiteral("data-source-line")));
  QVERIFY(!original.contains(QStringLiteral("vx-header-anchor")));

  AsciiDocHtmlOptions options;
  const auto unsafe = QStringLiteral("a\"&<b>");
  const auto id = QStringLiteral("chapter");
  options.m_headingIds = {id, id, unsafe, id};
  auto concurrent =
      std::async(std::launch::async, [doc, options] { return doc->renderHtml(options); });
  const auto defaults = doc->renderHtml({});
  QCOMPARE(defaults.m_headingIds, QStringList({QStringLiteral("_doctitle"), QStringLiteral("start"),
                                               headings[2].m_id, headings[3].m_id}));
  const auto &html = defaults.m_html;
  QVERIFY(!html.contains(QStringLiteral("<html")) && !html.contains(QStringLiteral("<body")));
  QVERIFY(html.contains(QStringLiteral("<strong>Guide</strong>")));
  QVERIFY(html.contains(QStringLiteral("id=\"_doctitle\"")));
  QCOMPARE(html.count(QStringLiteral("vx-header-anchor")), 4);
  QCOMPARE(html.count(QStringLiteral("vx-data-anchor-icon=\"\u00b6\"")), 4);
  QVERIFY(hasSourceRange(html, QStringLiteral("h1"), 0, 0));
  QVERIFY(hasSourceRange(html, QStringLiteral("h2"), 5, 5));
  QVERIFY(hasSourceRange(html, QStringLiteral("(?:p|div)"), 7, 8));

  const auto custom = concurrent.get();
  QCOMPARE(custom.m_headingIds,
           QStringList({id, QStringLiteral("chapter-2"), unsafe, QStringLiteral("chapter-3")}));
  QVERIFY(custom.m_html.contains(QStringLiteral("id=\"a&quot;&amp;&lt;b&gt;\"")));
  QVERIFY(!custom.m_html.contains(unsafe));
  // Both TOC entries must survive the skipped nested level, even with an explicit first ID.
  QVERIFY(custom.m_html.contains(QStringLiteral("href=\"#chapter-2\">First</a>")));
  QVERIFY(custom.m_html.contains(QStringLiteral("href=\"#chapter-3\">Last</a>")));
  QVERIFY(!custom.m_html.contains(QStringLiteral(">Nested</a>")));
  QCOMPARE(custom.m_html.count(QStringLiteral("href=\"#chapter-2\"")),
           5); // TOC, anchor, three links
  QCOMPARE(custom.m_resources.size(), 3);
  for (int i = 0; i < 3; ++i) {
    const auto &resource = custom.m_resources[i];
    QCOMPARE(resource.m_kind, i == 2 ? adoc::InlineKind::Link : adoc::InlineKind::Xref);
    QCOMPARE(resource.m_target, i == 2 ? QStringLiteral("#start") : QStringLiteral("start"));
    QCOMPARE(resource.m_url, QStringLiteral("#chapter-2"));
    QCOMPARE(resource.m_line, 7);
  }

  options.m_includeDocumentTitle = false;
  options.m_headingAnchors = false;
  options.m_sourcePositions = false;
  options.m_headingIds[2].clear();
  const auto hidden = doc->renderHtml(options);
  QCOMPARE(hidden.m_headingIds,
           QStringList({QString(), id, headings[2].m_id, QStringLiteral("chapter-2")}));
  QVERIFY(!hidden.m_html.contains(QStringLiteral("<h1")));
  QVERIFY(!hidden.m_html.contains(QStringLiteral("vx-header-anchor")));
  QVERIFY(!hidden.m_html.contains(QStringLiteral("source-line")));
  QVERIFY(hidden.m_html.contains(QStringLiteral("id=\"chapter\"")));
  QCOMPARE(headings[1].m_id, QStringLiteral("start"));
  QCOMPARE(doc->targetPosition(QStringLiteral("start")), headings[1].m_start);
  QCOMPARE(doc->targetPosition(id), -1);
  QCOMPARE(doc->renderHtml(), original);

  // A generated, unmapped section consumes a native TOC slot but no editor ID.
  const auto conditional = AsciiDocDocument::parse(QStringLiteral(
      "= Guide\n:toc:\n:show:\n\nifdef::show[== Generated]\n\n== Visible\n\n<<_visible,Go>>"));
  QVERIFY(conditional);
  AsciiDocHtmlOptions mapped;
  mapped.m_headingIds = {QStringLiteral("title"), QStringLiteral("chapter%20")};
  const auto linked = conditional->renderHtml(mapped);
  QVERIFY(linked.m_html.contains(QStringLiteral("href=\"#_generated\">Generated</a>")));
  QVERIFY(linked.m_html.contains(QStringLiteral("href=\"#chapter%2520\">Visible</a>")));
  QVERIFY(linked.m_html.contains(QStringLiteral("href=\"#chapter%2520\">Go</a>")));

  options.m_headingIds[1] = QStringLiteral("two words");
  QVERIFY(doc->renderHtml(options).m_html.isNull());
  options.m_headingIds[1] = QStringLiteral("a\0b");
  QVERIFY(doc->renderHtml(options).m_html.isNull());
  options.m_headingIds.removeAt(1);
  QVERIFY(doc->renderHtml(options).m_html.isNull());
  const auto empty = AsciiDocDocument::parse(QString());
  QVERIFY(empty);
  const auto fragment = empty->renderHtml({}).m_html;
  QVERIFY(!fragment.isNull() && fragment.isEmpty());
}

void TestAsciiDocEditor::testDocumentDefaults() {
  const auto source = QStringLiteral("= Book\n:base: assets\n:imagesdir: {base}/art\n\n"
                                     "[[_doctitle]]\n== Repeat\n\n== Repeat\n");
  // No existing image is needed to resolve a new image's authored path.
  const auto doc = AsciiDocDocument::parse(source);
  QVERIFY(doc);
  QCOMPARE(doc->imagesDir(), QStringLiteral("assets/art"));
  QCOMPARE(doc->effectiveHeadingIds(), doc->renderHtml({}).m_headingIds);
  QCOMPARE(doc->effectiveHeadingIds().value(1), QStringLiteral("_doctitle-2"));
  Fixture f;
  f.m_editor.setText(source);
  QTRY_VERIFY(f.m_editor.currentDocument());
  const auto metadata = f.m_editor.currentDocument();
  QCOMPARE(metadata->imagesDir(), doc->imagesDir());
  QCOMPARE(metadata->effectiveHeadingIds(), doc->effectiveHeadingIds());
  f.m_editor.setText(QStringLiteral("New document"));
  QTRY_VERIFY(f.m_editor.currentDocument());
  QVERIFY(f.m_editor.currentDocument()->imagesDir().isEmpty());
  QCOMPARE(metadata->imagesDir(), QStringLiteral("assets/art"));
}

void TestAsciiDocEditor::testViewerResources() {
  using Kind = adoc::InlineKind;
  const auto doc = AsciiDocDocument::parse(QStringLiteral(
      "= Guide\n:imagesdir: art\n:icon: leaf.png\n:page: local.adoc\n\n"
      "image::{icon}[Leaf,80,40]\n\n"
      "Inline image:{icon}[Leaf] image:https://cdn.test/x.png[Remote] "
      "link:{page}?x=1&y=2[Open] https://example.org[Site]\n\n"
      "* image:/root.png[Root]\n\n|===\n|image:cell.png[Cell] |link:{page}[Page]\n|===\n\n"
      "\\link:escaped[No] `image:code.png[]` +++link:raw[No]+++\n\n"
      "----\nimage:listing.png[]\n----\n\n....\nlink:literal[No]\n....\n\n"
      "++++\n<em>image:raw.png[]</em>\n++++"));
  QVERIFY(doc);
  AsciiDocHtmlOptions options;
  options.m_headingAnchors = false;
  const auto result = doc->renderHtml(options);
  struct Expected {
    Kind m_kind;
    QString m_target;
    int m_line;
  };
  const QVector<Expected> expected = {
      {Kind::Image, QStringLiteral("art/leaf.png"), 5},
      {Kind::Image, QStringLiteral("art/leaf.png"), 7},
      {Kind::Image, QStringLiteral("https://cdn.test/x.png"), 7},
      {Kind::Link, QStringLiteral("local.adoc?x=1&y=2"), 7},
      {Kind::Link, QStringLiteral("https://example.org"), 7},
      {Kind::Image, QStringLiteral("/root.png"), 9},
      {Kind::Image, QStringLiteral("art/cell.png"), 12},
      {Kind::Link, QStringLiteral("local.adoc"), 12},
  };
  QCOMPARE(result.m_resources.size(), expected.size());
  const QRegularExpression destination(QStringLiteral("<(img|a)\\b[^>]* (src|href)=\"([^\"]*)\""));
  auto matches = destination.globalMatch(result.m_html);
  for (int i = 0; i < expected.size(); ++i) {
    const auto &resource = result.m_resources[i];
    QCOMPARE(resource.m_kind, expected[i].m_kind);
    QCOMPARE(resource.m_target, expected[i].m_target);
    QCOMPARE(resource.m_url, resource.m_target);
    QCOMPARE(resource.m_line, expected[i].m_line);
    QVERIFY(matches.hasNext());
    const auto match = matches.next();
    QCOMPARE(match.captured(1),
             resource.m_kind == Kind::Image ? QStringLiteral("img") : QStringLiteral("a"));
    QCOMPARE(match.captured(2),
             resource.m_kind == Kind::Image ? QStringLiteral("src") : QStringLiteral("href"));
    QCOMPARE(match.captured(3), resource.m_url.toHtmlEscaped());
  }
  QVERIFY(!matches.hasNext());
  QVERIFY(result.m_html.contains(QStringLiteral("<em>image:raw.png[]</em>")));
  QVERIFY(hasSourceRange(result.m_html, QStringLiteral("li"), 9, 9));
  QVERIFY(hasSourceRange(result.m_html, QStringLiteral("table"), 11, 13));
  QVERIFY(hasSourceRange(result.m_html, QStringLiteral("td"), 12, 12));
}

void TestAsciiDocEditor::testViewerMath() {
  const auto doc = AsciiDocDocument::parse(
      QStringLiteral("Inline stem:[x < y & z] latexmath:[\\alpha_{1}] asciimath:[sqrt(x)]\n\n"
                     "[stem]\n++++\na < b & c\n++++\n\n[asciimath]\n++++\nx > y\n++++\n\n"
                     "\\stem:[escaped] `stem:[code]`\n\n....\nstem:[literal]\n...."));
  QVERIFY(doc);
  AsciiDocHtmlOptions options;
  const auto html = doc->renderHtml(options).m_html;
  QCOMPARE(html.count(QStringLiteral("tex-to-render")), 3);
  QVERIFY(html.contains(QStringLiteral("<eq class=\"tex-to-render\">$x &lt; y &amp; z$</eq>")));
  QVERIFY(html.contains(QStringLiteral("<eq class=\"tex-to-render\">$\\alpha_{1}$</eq>")));
  QVERIFY(html.contains(QStringLiteral("<eqn class=\"tex-to-render\">$$a &lt; b &amp; c$$</eqn>")));
  QVERIFY(html.contains(QStringLiteral("<eq class=\"asciimath-to-render\">sqrt(x)</eq>")));
  QVERIFY(html.contains(QStringLiteral("<eqn class=\"asciimath-to-render\">x &gt; y</eqn>")));
  options.m_mathEnabled = false;
  const auto disabled = doc->renderHtml(options).m_html;
  QVERIFY(!disabled.contains(QStringLiteral("-to-render")));
  QVERIFY(!disabled.contains(QLatin1Char('$')));
  QVERIFY(disabled.contains(QStringLiteral("x &lt; y &amp; z")));
  QVERIFY(disabled.contains(QStringLiteral("a &lt; b &amp; c")));
  QVERIFY(disabled.contains(QStringLiteral("x &gt; y")));
}

void TestAsciiDocEditor::testViewerListings() {
  const auto code = QStringLiteral("\t/* \U00020000 <&> */ return 42; // <1>\n  int x;");
  const auto doc = AsciiDocDocument::parse(
      QStringLiteral(
          "[source,cpp]\n----\n%1\n----\n\n[source,cpp]\n----\n%1\n----\n\n"
          "[source,MMD]\n----\ngraph LR; A-->B\n----\n\n[source,tex]\n----\n\\alpha < x\n----\n\n"
          "[source,vteunknown]\n----\n<other>&\n----")
          .arg(code));
  QVERIFY(doc);
  AsciiDocHtmlOptions options;
  const auto plain = doc->renderHtml(options);
  QVERIFY(plain.m_styleSheet.isEmpty());
  QVERIFY(!plain.m_html.contains(QStringLiteral("<span")));
  QVERIFY(plain.m_html.contains(QStringLiteral("lang-cpp")));
  QVERIFY(plain.m_html.contains(code.toHtmlEscaped()));
  options.m_syntaxTheme = SyntaxHighlighting::resolveTheme(QStringLiteral("Breeze Light"));
  QVERIFY(options.m_syntaxTheme.isValid());
  const auto result = doc->renderHtml(options);
  QVERIFY(hasSourceRange(result.m_html, QStringLiteral("code"), 1, 4));
  QCOMPARE(result.m_styleSheet.count(options.m_syntaxTheme.css), 1);
  QVERIFY(!result.m_html.contains(QStringLiteral("<style")));
  const auto keyword = QRegularExpression(QStringLiteral("<span class=\"([^\"]+)\">return</span>"))
                           .match(result.m_html);
  QVERIFY(keyword.hasMatch());
  QVERIFY(result.m_styleSheet.contains(QLatin1Char('.') + keyword.captured(1)));

  // Decode these listing-only fragments to check textContent across token and surrogate boundaries.
  const QStringList bodies = {code, code, QStringLiteral("graph LR; A-->B"),
                              QStringLiteral("\\alpha < x"), QStringLiteral("<other>&")};
  const QStringList languages = {QStringLiteral("cpp"), QStringLiteral("cpp"),
                                 QStringLiteral("mmd"), QStringLiteral("tex"),
                                 QStringLiteral("vteunknown")};
  QXmlStreamReader xml(QStringLiteral("<root>") + result.m_html + QStringLiteral("</root>"));
  int index = 0;
  while (!xml.atEnd()) {
    xml.readNext();
    if (!xml.isStartElement() || xml.name() != u"pre") {
      continue;
    }
    QVERIFY(index < bodies.size());
    if (index < 2) {
      const auto classes = xml.attributes().value(u"class").toString().split(' ');
      QVERIFY(classes.contains(QStringLiteral("vx-codeblock")));
      QVERIFY(classes.contains(options.m_syntaxTheme.className));
    }
    QVERIFY(xml.readNextStartElement());
    QCOMPARE(xml.name().toString(), QStringLiteral("code"));
    const auto classes = xml.attributes().value(u"class").toString().split(' ');
    QVERIFY(classes.contains(QStringLiteral("lang-") + languages[index]));
    const auto behavior = index < 2 ? QXmlStreamReader::IncludeChildElements
                                    : QXmlStreamReader::ErrorOnUnexpectedElement;
    QCOMPARE(xml.readElementText(behavior), bodies[index]);
    ++index;
  }
  QVERIFY2(!xml.hasError(), qPrintable(xml.errorString()));
  QCOMPARE(index, bodies.size());

  options.m_diagramLanguages.append(QStringLiteral("cpp"));
  const auto diagrams = doc->renderHtml(options);
  QVERIFY(diagrams.m_html.contains(code.toHtmlEscaped()));
  QVERIFY(!diagrams.m_html.contains(QStringLiteral("<span")));
}

void TestAsciiDocEditor::testSourceRanges() {
  const QString source =
      QStringLiteral("= \U00020000 Guide\n\n[[first]]\n== Repeat\n\n"
                     "=== Nested\n\n[source,cpp]\n----\n== Fake \u00e9\n"
                     "link:hidden.adoc[hidden]\n----\n\n....\n== Literal\n....\n\n"
                     "////\n== Comment\nimage:not.png[]\n////\n\n== Repeat\n");
  const auto doc = AsciiDocDocument::parse(QString(source).replace('\n', QStringLiteral("\r\n")));
  QVERIFY(doc);
  QCOMPARE(doc->source(), source);
  const auto &headings = doc->headings();
  QCOMPARE(headings.size(), 4);
  QVERIFY(headings[0].m_documentTitle);
  QCOMPARE(headings[0].m_level, 0);
  QCOMPARE(headings[0].m_title, QStringLiteral("\U00020000 Guide"));
  QCOMPARE(headings[1].m_id, QStringLiteral("first"));
  QCOMPARE(headings[1].m_level, 1);
  QCOMPARE(headings[1].m_line, 3);
  QCOMPARE(headings[1].m_start, source.indexOf(QStringLiteral("== Repeat")));
  QCOMPARE(headings[2].m_level, 2);
  QCOMPARE(headings[2].m_line, 5);
  QCOMPARE(headings[3].m_title, headings[1].m_title);
  QCOMPARE(headings[3].m_start, source.lastIndexOf(QStringLiteral("== Repeat")));
  QCOMPARE(headings[3].m_end, source.size() - 1);
  QVERIFY(!headings[3].m_id.isEmpty());
  QCOMPARE(doc->targetPosition(headings[3].m_id), headings[3].m_start);
  QCOMPARE(doc->targetPosition(QStringLiteral("unknown")), -1);

  bool foundSource = false;
  bool foundComment = false;
  for (const auto &block : doc->blocks()) {
    QVERIFY(block.m_start >= 0 && block.m_start <= block.m_end && block.m_end <= source.size());
    if (block.m_kind == adoc::BlockKind::Source) {
      foundSource = true;
      QCOMPARE(block.m_firstLine, 8);
      QCOMPARE(block.m_lastLine, 11);
      QCOMPARE(block.m_language, QStringLiteral("cpp"));
      QCOMPARE(block.m_start, source.indexOf(QStringLiteral("----")));
      QCOMPARE(block.m_end, source.lastIndexOf(QStringLiteral("----")) + 4);
      QCOMPARE(source.mid(block.m_bodyStart, block.m_bodyEnd - block.m_bodyStart),
               QStringLiteral("== Fake \u00e9\nlink:hidden.adoc[hidden]"));
    } else if (block.m_kind == adoc::BlockKind::Comment) {
      foundComment = true;
      QCOMPARE(block.m_firstLine, 17);
      QCOMPARE(block.m_lastLine, 20);
    }
  }
  QVERIFY(foundSource && foundComment);
  QVERIFY(doc->isVerbatim(9));
  QVERIFY(doc->isVerbatim(14));
  QVERIFY(!doc->isVerbatim(3));
  for (const auto &span : doc->inlines()) {
    QVERIFY(span.m_kind != adoc::InlineKind::Link && span.m_kind != adoc::InlineKind::Image);
  }
}

void TestAsciiDocEditor::testIncompleteDocument() {
  const QString unfinished = QStringLiteral("= Draft\n\n[source,cpp]\n----\n== Still code");
  const auto draft = AsciiDocDocument::parse(unfinished);
  QVERIFY(draft);
  QCOMPARE(draft->headings().size(), 1);
  QVERIFY(draft->isVerbatim(4));
  QVERIFY(!draft->diagnostics().isEmpty());
  const auto complete = AsciiDocDocument::parse(unfinished + QStringLiteral("\n----\n\n== Done"));
  QVERIFY(complete);
  QCOMPARE(complete->headings().size(), 2);
  QVERIFY(complete->diagnostics().isEmpty());
  QVERIFY(!draft->diagnostics().isEmpty());
}

void TestAsciiDocEditor::testInlineSpans() {
  using Kind = adoc::InlineKind;
  const QString source = QStringLiteral(
      "\U00020000 *caf\u00e9* _word_ `code` #mark# link:page.adoc[Page] image:leaf.png[Leaf] "
      "xref:here[Here] <<here,Go>> {project} [[here]] stem:[x+y] https://example.org[Site]\n"
      "\\*plain* \\link:no.adoc[No] \\image:no.png[No] \\{escaped} \\<<escaped>>");
  const auto doc = AsciiDocDocument::parse(source);
  QVERIFY(doc);
  struct Expected {
    Kind m_kind;
    QString m_full;
    QString m_body;
  };
  const QVector<Expected> expected = {
      {Kind::Markup, QStringLiteral("*caf\u00e9*"), QStringLiteral("caf\u00e9")},
      {Kind::Markup, QStringLiteral("_word_"), QStringLiteral("word")},
      {Kind::Markup, QStringLiteral("`code`"), QStringLiteral("code")},
      {Kind::Markup, QStringLiteral("#mark#"), QStringLiteral("mark")},
      {Kind::Link, QStringLiteral("link:page.adoc[Page]"), QStringLiteral("page.adoc")},
      {Kind::Image, QStringLiteral("image:leaf.png[Leaf]"), QStringLiteral("leaf.png")},
      {Kind::Xref, QStringLiteral("xref:here[Here]"), QStringLiteral("here")},
      {Kind::Xref, QStringLiteral("<<here,Go>>"), QStringLiteral("here")},
      {Kind::Attribute, QStringLiteral("{project}"), QStringLiteral("project")},
      {Kind::Anchor, QStringLiteral("[[here]]"), QStringLiteral("here")},
      {Kind::Stem, QStringLiteral("stem:[x+y]"), QStringLiteral("x+y")},
      {Kind::Link, QStringLiteral("https://example.org[Site]"),
       QStringLiteral("https://example.org")},
  };
  const auto &spans = doc->inlines();
  QCOMPARE(spans.size(), expected.size());
  int previousEnd = 0;
  for (int i = 0; i < expected.size(); ++i) {
    const auto &span = spans[i];
    QCOMPARE(span.m_kind, expected[i].m_kind);
    QVERIFY(previousEnd <= span.m_start && span.m_start <= span.m_bodyStart);
    QVERIFY(span.m_bodyStart < span.m_bodyEnd && span.m_bodyEnd <= span.m_end);
    QCOMPARE(source.mid(span.m_start, span.m_end - span.m_start), expected[i].m_full);
    QCOMPARE(source.mid(span.m_bodyStart, span.m_bodyEnd - span.m_bodyStart), expected[i].m_body);
    previousEnd = span.m_end;
  }
  QVERIFY(doc->targetPosition(QStringLiteral("here")) >= 0);
}

void TestAsciiDocEditor::testListReferencesAndAdmonitionBodies() {
  const auto source = QStringLiteral("[NOTE]\nRatio 2:1\n\nTIP: Size 3:2\n\n"
                                     "* link:guide.adoc[Open]\n* image:icon.png[Icon]\n"
                                     "+\n----\nlink:code[Not a link]\n----");
  const auto doc = AsciiDocDocument::parse(source);
  QVERIFY(doc);
  QStringList bodies;
  for (const auto &block : doc->blocks()) {
    if (block.m_kind == adoc::BlockKind::Admonition) {
      bodies.append(source.mid(block.m_bodyStart, block.m_bodyEnd - block.m_bodyStart).trimmed());
    }
  }
  QCOMPARE(bodies, QStringList({QStringLiteral("Ratio 2:1"), QStringLiteral("Size 3:2")}));
  QCOMPARE(doc->inlines().size(), 2);
  QCOMPARE(doc->inlines()[0].m_target, QStringLiteral("guide.adoc"));
  QCOMPARE(doc->inlines()[1].m_target, QStringLiteral("icon.png"));
}

void TestAsciiDocEditor::testSnapshotLifetime() {
  AsciiDocDocumentPtr retained;
  AsciiDocDocumentPtr metadata;
  const QString original = QStringLiteral("= Original\n\nFirst paragraph.");
  const QString latest = QStringLiteral("= Latest\n\nNew paragraph.");
  {
    Fixture f;
    auto &editor = f.m_editor;
    QSignalSpy headings(&editor, &VAsciiDocEditor::headingsUpdated);
    QSignalSpy ready(&editor, &VAsciiDocEditor::documentReady);
    editor.setDocumentRetentionEnabled(true);
    editor.setText(original);
    editor.requestDocument();
    QTRY_VERIFY(!ready.isEmpty() && editor.currentDocument());
    retained = ready.last().at(0).value<AsciiDocDocumentPtr>();
    QVERIFY(retained);
    QCOMPARE(retained->source(), original);
    const auto firstGeneration = ready.last().at(1).toULongLong();
    editor.setDocumentRetentionEnabled(false);
    f.select(original.size());
    f.m_edit->insertPlainText(QStringLiteral(" changed"));
    QVERIFY(!editor.currentDocument());
    editor.requestDocument();
    editor.setText(latest);
    ready.clear();
    headings.clear();
    editor.requestDocument();
    QTRY_VERIFY(editor.currentDocument() && !ready.isEmpty() && !headings.isEmpty());
    metadata = editor.currentDocument();
    QCOMPARE(metadata->source(), latest);
    const auto outline = headings.last().at(0).value<QVector<adoc::HeadingInfo>>();
    QCOMPARE(outline.size(), 1);
    QCOMPARE(outline.first().m_title, QStringLiteral("Latest"));
    for (const auto &emission : ready) {
      const auto published = emission.at(0).value<AsciiDocDocumentPtr>();
      QVERIFY(published);
      QCOMPARE(published->source(), latest);
      QVERIFY(emission.at(1).toULongLong() > firstGeneration);
    }
    // Destroy the editor with a request outstanding; neither caller-owned snapshot depends on it.
    editor.setText(QStringLiteral("= Pending\n\nLast paragraph."));
    editor.requestDocument();
  }
  QVERIFY(retained->renderHtml().contains(QStringLiteral("First paragraph.")));
  QVERIFY(metadata->renderHtml().contains(QStringLiteral("New paragraph.")));
  AsciiDocHtmlOptions options;
  options.m_headingIds = {QStringLiteral("snapshot")};
  for (const auto &snapshot : {retained, metadata}) {
    const auto direct = AsciiDocDocument::parse(snapshot->source());
    QVERIFY(direct);
    const auto result = snapshot->renderHtml(options);
    QVERIFY(result.m_html.contains(QStringLiteral("id=\"snapshot\"")));
    QCOMPARE(result.m_html, direct->renderHtml(options).m_html);
    QCOMPARE(result.m_headingIds, options.m_headingIds);
  }
}

void TestAsciiDocEditor::testReferenceActivation() {
  const QString source = QStringLiteral("= Guide\n:project: Demo\n\n[[start]]\n== Intro\n\n"
                                        "{project} <<start,Go>> xref:start[Back] "
                                        "link:page.adoc[Page] https://example.org[Site] "
                                        "image:leaf.png[Leaf] \\link:ignore.adoc[No]");
  Fixture f;
  auto &editor = f.m_editor;
  QSignalSpy links(&editor, &VAsciiDocEditor::linkActivated);
  QSignalSpy images(&editor, &VAsciiDocEditor::imageActivated);
  editor.setText(source);
  QTRY_VERIFY(editor.currentDocument());
  const auto doc = editor.currentDocument();
  const auto anchor = doc->targetPosition(QStringLiteral("start"));
  QVERIFY(anchor >= 0);
  QVERIFY(editor.activateReferenceAt(source.indexOf(QStringLiteral("<<start")) + 2));
  QCOMPARE(f.m_edit->textCursor().position(), anchor);
  QVERIFY(editor.activateReferenceAt(source.indexOf(QStringLiteral("{project}")) + 1));
  QCOMPARE(f.m_edit->textCursor().blockNumber(), 1);
  QVERIFY(editor.activateReferenceAt(source.indexOf(QStringLiteral("xref:start")) + 5));
  QCOMPARE(f.m_edit->textCursor().position(), anchor);
  QVERIFY(links.isEmpty());
  const int page = source.indexOf(QStringLiteral("page.adoc"));
  QVERIFY(editor.activateReferenceAt(page));
  QVERIFY(editor.activateReferenceAt(source.indexOf(QStringLiteral("example.org"))));
  QVERIFY(editor.activateReferenceAt(source.indexOf(QStringLiteral("leaf.png"))));
  QVERIFY(!editor.activateReferenceAt(source.indexOf(QStringLiteral("ignore.adoc"))));
  QCOMPARE(links.size(), 2);
  QCOMPARE(links[0][0].toString(), QStringLiteral("page.adoc"));
  QCOMPARE(links[1][0].toString(), QStringLiteral("https://example.org"));
  QCOMPARE(images.size(), 1);
  QCOMPARE(images[0][0].toString(), QStringLiteral("leaf.png"));
  f.select(source.size());
  f.m_edit->insertPlainText(QStringLiteral("!"));
  QVERIFY(!editor.activateReferenceAt(page));
  QCOMPARE(links.size(), 2);
  QTRY_VERIFY(editor.currentDocument());
  QVERIFY(editor.activateReferenceAt(page));
  QCOMPARE(links.size(), 3);
}

void TestAsciiDocEditor::testCtrlClick() {
  Fixture f;
  f.show();
  QSignalSpy links(&f.m_editor, &VAsciiDocEditor::linkActivated);
  const auto source = QStringLiteral("Read link:https://example.org/docs[guide].");
  f.m_editor.setText(source);
  QTRY_VERIFY(f.m_editor.currentDocument());
  QTextCursor cursor(f.m_editor.document());
  cursor.setPosition(source.indexOf(QStringLiteral("guide")) + 2);
  const auto point = f.m_edit->cursorRect(cursor).center();
  QTest::mouseClick(f.m_edit->viewport(), Qt::LeftButton, Qt::NoModifier, point);
  QVERIFY(links.isEmpty());
  QTest::mouseClick(f.m_edit->viewport(), Qt::LeftButton, Qt::ControlModifier, point);
  QCOMPARE(links.size(), 1);
  QCOMPARE(links.first().first().toString(), QStringLiteral("https://example.org/docs"));
  QCOMPARE(f.text(), source);
}

void TestAsciiDocEditor::testFormatting_data() {
  QTest::addColumn<int>("action");
  QTest::addColumn<QString>("wrapper");
  QTest::newRow("bold") << int(AsciiDocAction::Bold) << QStringLiteral("*");
  QTest::newRow("italic") << int(AsciiDocAction::Italic) << QStringLiteral("_");
  QTest::newRow("mark") << int(AsciiDocAction::Mark) << QStringLiteral("#");
  QTest::newRow("code") << int(AsciiDocAction::Code) << QStringLiteral("`");
}

void TestAsciiDocEditor::testFormatting() {
  QFETCH(int, action);
  QFETCH(QString, wrapper);
  Fixture f;
  const auto command = static_cast<AsciiDocAction>(action);
  const QString word = QStringLiteral("caf\u00e9");
  f.m_editor.setText(word);
  f.select(0, word.size());
  f.m_editor.setReadOnly(true);
  QVERIFY(!f.m_editor.handleTypeAction(command));
  QCOMPARE(f.text(), word);
  f.m_editor.setReadOnly(false);
  f.select(0, word.size());
  QVERIFY(f.m_editor.handleTypeAction(command));
  // Constrained #...# requires ASCII alphanumeric endpoints in asciiquack.
  const auto marker = command == AsciiDocAction::Mark ? wrapper.repeated(2) : wrapper;
  QCOMPARE(f.text(), marker + word + marker);
  QCOMPARE(f.m_edit->textCursor().selectedText(), word);
  f.m_edit->undo();
  QCOMPARE(f.text(), word);
  f.m_edit->redo();
  QCOMPARE(f.text(), marker + word + marker);
  f.m_editor.setText(QStringLiteral("abc"));
  f.select(1, 1);
  QVERIFY(f.m_editor.handleTypeAction(command));
  QCOMPARE(f.text(), QStringLiteral("a") + wrapper.repeated(2) + QStringLiteral("b") +
                         wrapper.repeated(2) + QStringLiteral("c"));
}

void TestAsciiDocEditor::testBlockActions() {
  using Action = AsciiDocAction;
  Fixture f;
  auto &editor = f.m_editor;
  editor.setText(QStringLiteral("Guide"));
  QVERIFY(editor.handleTypeAction(Action::DocumentTitle));
  QCOMPARE(f.text(), QStringLiteral("= Guide"));
  QVERIFY(editor.handleTypeAction(Action::Section, 2));
  QCOMPARE(f.text(), QStringLiteral("=== Guide"));
  QVERIFY(editor.handleTypeAction(Action::ClearHeading));
  QCOMPARE(f.text(), QStringLiteral("Guide"));

  const auto lines = QStringLiteral("one\ntwo");
  editor.setText(lines);
  f.select(0, lines.size());
  QVERIFY(editor.handleTypeAction(Action::UnorderedList));
  QCOMPARE(f.text(), QStringLiteral("* one\n* two"));
  f.m_edit->undo();
  QCOMPARE(f.text(), lines);
  f.select(0, lines.size());
  QVERIFY(editor.handleTypeAction(Action::OrderedList));
  QCOMPARE(f.text(), QStringLiteral(". one\n. two"));
  f.m_edit->undo();
  f.select(0, lines.size());
  QVERIFY(editor.handleTypeAction(Action::Checklist, false));
  QCOMPARE(f.text(), QStringLiteral("* [ ] one\n* [ ] two"));
  f.m_edit->undo();
  f.select(0, lines.size());
  QVERIFY(editor.handleTypeAction(Action::SourceBlock, QStringLiteral("cpp")));
  QCOMPARE(f.text().trimmed(), QStringLiteral("[source,cpp]\n----\none\ntwo\n----"));
  f.m_edit->undo();
  QCOMPARE(f.text(), lines);
  f.select(0, lines.size());
  QVERIFY(editor.handleTypeAction(Action::Quote));
  QCOMPARE(f.text().trimmed(), QStringLiteral("____\none\ntwo\n____"));
  f.m_edit->undo();
  QCOMPARE(f.text(), lines);

  editor.setText(QString());
  const QStringList link{QStringLiteral("Page"), QStringLiteral("doc.adoc")};
  QVERIFY(editor.handleTypeAction(Action::Link, link));
  QCOMPARE(f.text(), QStringLiteral("link:doc.adoc[Page]"));
  f.m_edit->undo();
  const QStringList image{QStringLiteral("Icon"), QStringLiteral("icon.png")};
  QVERIFY(editor.handleTypeAction(Action::Image, image));
  QCOMPARE(f.text().trimmed(), QStringLiteral("image::icon.png[Icon]"));
  f.m_edit->undo();
  QVERIFY(editor.handleTypeAction(Action::Table, QSize(2, 3)));
  QCOMPARE(f.text().count(QStringLiteral("|===")), 2);
  f.m_edit->undo();
  QVERIFY(f.text().isEmpty());
  editor.setText(QStringLiteral("x+y"));
  f.select(0, 3);
  QVERIFY(editor.handleTypeAction(Action::Stem));
  QCOMPARE(f.text(), QStringLiteral("stem:[x+y]"));
  f.m_edit->undo();
  f.select(0, 3);
  QVERIFY(editor.handleTypeAction(Action::StemBlock));
  QCOMPARE(f.text().trimmed(), QStringLiteral("[stem]\n++++\nx+y\n++++"));
}

void TestAsciiDocEditor::testListKeys() {
  Fixture f;
  f.show();
  f.m_editor.setText(QStringLiteral("* parent\n* child"));
  f.m_edit->moveCursor(QTextCursor::End);
  QTRY_VERIFY(f.m_editor.currentDocument());
  QTest::keyClick(f.m_edit, Qt::Key_Tab);
  QCOMPARE(f.text(), QStringLiteral("* parent\n** child"));
  QTRY_VERIFY(f.m_editor.currentDocument());
  QTest::keyClick(f.m_edit, Qt::Key_Backtab, Qt::ShiftModifier);
  QCOMPARE(f.text(), QStringLiteral("* parent\n* child"));
  f.m_editor.setText(QStringLiteral("* [x] done"));
  f.m_edit->moveCursor(QTextCursor::End);
  QTRY_VERIFY(f.m_editor.currentDocument());
  QTest::keyClick(f.m_edit, Qt::Key_Return);
  QCOMPARE(f.text(), QStringLiteral("* [x] done\n* [ ] "));
  // The caret was already on this line at publication, and typing invalidates
  // the snapshot immediately. Its validated prefix should still be usable.
  const auto longList = QStringLiteral("* item\n").repeated(80) + QStringLiteral("* last");
  f.m_editor.setText(longList);
  f.m_edit->moveCursor(QTextCursor::End);
  QTRY_VERIFY(f.m_editor.currentDocument());
  f.m_edit->insertPlainText(QStringLiteral("!"));
  QTest::keyClick(f.m_edit, Qt::Key_Return);
  QCOMPARE(f.text(), longList + QStringLiteral("!\n* "));
  f.m_editor.setText(QStringLiteral("[source,text]\n----\n* not a list\n----"));
  f.select(f.block(2).position() + f.block(2).text().size());
  QTRY_VERIFY(f.m_editor.currentDocument());
  QTest::keyClick(f.m_edit, Qt::Key_Return);
  QCOMPARE(f.text(), QStringLiteral("[source,text]\n----\n* not a list\n\n----"));
}

void TestAsciiDocEditor::testFolding() {
  Fixture f;
  f.show();
  auto &editor = f.m_editor;
  editor.setText(QStringLiteral("= Guide\n\n== First\n\n[source,cpp]\n----\nint i;\n----\n\n"
                                "== Second\n\nBody"));
  f.select(f.block(2).position());
  QTRY_VERIFY(editor.currentDocument());
  QVERIFY(editor.foldAtCursor());
  QVERIFY(f.block(2).isVisible());
  QVERIFY(!f.block(6).isVisible());
  QVERIFY(f.block(9).isVisible());
  f.m_edit->moveCursor(QTextCursor::End);
  f.m_edit->insertPlainText(QStringLiteral(" changed"));
  QTRY_VERIFY(editor.currentDocument());
  QVERIFY(!f.block(6).isVisible());
  f.select(f.block(2).position());
  QVERIFY(editor.unfoldAtCursor());
  QVERIFY(f.block(6).isVisible());
  f.select(f.block(5).position());
  QVERIFY(editor.foldAtCursor());
  QVERIFY(!f.block(6).isVisible());
  QVERIFY(f.block(9).isVisible());
  f.m_edit->moveCursor(QTextCursor::EndOfBlock);
  QTest::keyClick(f.m_edit, Qt::Key_Return);
  QCOMPARE(f.block(6).text(), QStringLiteral("int i;"));
  QCOMPARE(f.block(7).text(), QStringLiteral("----"));
  QCOMPARE(f.m_edit->textCursor().blockNumber(), 8);
  QCOMPARE(f.block(10).text(), QStringLiteral("== Second"));
}

void TestAsciiDocEditor::testViOpenBelowFold() {
  auto config = makeConfig();
  config->m_textEditorConfig->m_inputMode = InputMode::ViMode;
  Fixture f(config);
  f.show();
  f.m_editor.setText(QStringLiteral("[source,cpp]\n----\nint i;\n----\n\nAfter"));
  f.select(f.block(1).position());
  QTRY_VERIFY(f.m_editor.currentDocument());
  QVERIFY(f.m_editor.foldAtCursor());
  QVERIFY(!f.block(2).isVisible());
  QTest::keyClicks(f.m_edit, "o");
  QCOMPARE(f.m_editor.getEditorMode(), EditorMode::ViModeInsert);
  QCOMPARE(f.m_edit->textCursor().blockNumber(), 4);
  QCOMPARE(f.text(), QStringLiteral("[source,cpp]\n----\nint i;\n----\n\n\nAfter"));
}

void TestAsciiDocEditor::testHighlightAndConcealment() {
  auto config = makeConfig();
  config->m_textEditorConfig->m_syntaxTheme = QStringLiteral("Breeze Light");
  Fixture f(config);
  f.show();
  const QString source =
      QStringLiteral("= Demo\n\n*word*\n\n[source,cpp]\n----\nint x = 42; // note\n----");
  f.m_editor.setText(source);
  f.select(0);
  QCOMPARE(f.m_editor.getSyntax(), QStringLiteral("AsciiDoc"));
  QTRY_VERIFY(f.m_editor.currentDocument());
  QTRY_VERIFY(f.block(6).layout()->formats().size() > 1);
  const auto light = f.block(6).layout()->formats();
  auto width = [&f] {
    QTextCursor cursor(f.block(2));
    const int left = f.m_edit->cursorRect(cursor).left();
    cursor.movePosition(QTextCursor::EndOfBlock);
    return f.m_edit->cursorRect(cursor).left() - left;
  };
  const int fullWidth = width();
  QVERIFY(fullWidth > 0);
  auto dark = makeConfig();
  dark->m_textEditorConfig->m_syntaxTheme = QStringLiteral("Breeze Dark");
  dark->m_concealPreset = MarkdownConcealPreset::Moderate;
  f.m_editor.setConfig(dark);
  QTRY_VERIFY(f.m_editor.currentDocument());
  QTRY_VERIFY(f.block(6).layout()->formats().size() > 1 && f.block(6).layout()->formats() != light);
  QTRY_VERIFY(width() > 0 && width() < fullWidth);
  f.m_editor.setConfig(config);
  QTRY_COMPARE(width(), fullWidth);
  QCOMPARE(f.text(), source);
  QVERIFY(!f.m_editor.document()->isUndoAvailable());
}

void TestAsciiDocEditor::testConcealmentPresets() {
  using Preset = MarkdownConcealPreset;
  Fixture f;
  f.show();
  const auto source =
      QStringLiteral("= Demo\n:folder: assets\n\n**bold** text\n"
                     "link:https://example.org/a-very-long-destination[Label]\n"
                     "<< section , Section >>\nstem:[x+y]\n"
                     "image:{folder}/a-very-long-unicode-\U0001F600-name.png[Alt]\n\n"
                     "image::{folder}/a-very-long-unicode-\U0001F600-name.png[Alt]\n\n"
                     "link:short[]\n\n----\n**literal**\n----\n\n==\tTitle ==\n\nEnd");
  f.m_editor.setText(source);
  f.select(source.size());
  QTRY_VERIFY(f.m_editor.currentDocument());
  const auto width = [&f](int p_line) {
    QTextCursor cursor(f.block(p_line));
    const int left = f.m_edit->cursorRect(cursor).left();
    cursor.movePosition(QTextCursor::EndOfBlock);
    return f.m_edit->cursorRect(cursor).left() - left;
  };
  const auto apply = [&f](std::optional<Preset> p_mode) {
    auto config = makeConfig();
    config->m_concealPreset = p_mode;
    f.m_editor.setConfig(config);
  };
  const int heading = width(0), bold = width(3), link = width(4), xref = width(5);
  const int stem = width(6), image = width(7), block = width(9);
  const int empty = width(11), literal = width(14);
  const int section = width(17);
  const auto sectionMarkersHidden = [&]() {
    QTextCursor cursor(f.block(17));
    const int left = f.m_edit->cursorRect(cursor).left();
    cursor.movePosition(QTextCursor::Right, QTextCursor::MoveAnchor, 3);
    if (f.m_edit->cursorRect(cursor).left() != left) {
      return false;
    }
    cursor.movePosition(QTextCursor::Right, QTextCursor::MoveAnchor, 5);
    return f.m_edit->cursorRect(cursor).left() - left == width(17);
  };
  apply(Preset::Passive);
  QTRY_VERIFY(width(4) < link && width(7) < image && width(9) < block);
  QCOMPARE(width(3), bold);
  QCOMPARE(width(0), heading);
  const int shortened = width(4);
  f.select(source.indexOf(QStringLiteral("example")));
  QTRY_COMPARE(width(4), link);
  f.select(source.size());
  apply(Preset::Moderate);
  QTRY_VERIFY(width(0) < heading && width(3) < bold && width(4) < shortened && width(5) < xref &&
              width(6) < stem);
  QCOMPARE(width(11), empty);
  QCOMPARE(width(14), literal);
  QTRY_VERIFY(sectionMarkersHidden());
  f.select(f.block(17).position() + 4);
  QTRY_COMPARE(width(17), section);
  const int start = f.block(3).position();
  f.select(start);
  QTRY_COMPARE(width(3), bold);
  f.select(start + 8);
  QTRY_COMPARE(width(3), bold);
  apply(Preset::Aggressive);
  QTRY_VERIFY(width(3) < bold);
  f.select(f.block(17).position() + 4);
  QTRY_VERIFY(sectionMarkersHidden());
  f.select(start);
  QCOMPARE(f.m_edit->textCursor().position(), start + 2);
  QTest::keyClick(f.m_edit, Qt::Key_Right);
  QCOMPARE(f.m_edit->textCursor().position(), start + 3);
  f.select(source.indexOf(QStringLiteral("Label")));
  QTRY_COMPARE(width(4), link);
  QCOMPARE(f.text(), source);
  QVERIFY(!f.m_editor.document()->isUndoAvailable());

  // Switch away from persistent markers while the new source is still parsing.
  for (auto mode : {std::optional<Preset>(Preset::Moderate), std::optional<Preset>(Preset::Passive),
                    std::optional<Preset>()}) {
    apply(Preset::Aggressive);
    QTRY_VERIFY(f.m_editor.currentDocument());
    f.select(f.text().size());
    f.m_edit->insertPlainText(QStringLiteral("x"));
    QVERIFY(!f.m_editor.currentDocument());
    const auto before = f.text();
    const int undo = f.m_editor.document()->availableUndoSteps();
    apply(mode);
    QCOMPARE(width(3), bold);
    f.select(start + 1);
    QCOMPARE(f.m_edit->textCursor().position(), start + 1);
    QCOMPARE(f.text(), before);
    QCOMPARE(f.m_editor.document()->availableUndoSteps(), undo);
  }
}

void TestAsciiDocEditor::testConcealmentCleanup() {
  auto config = makeConfig();
  config->m_concealPreset = MarkdownConcealPreset::Aggressive;
  Fixture f(config);
  f.show();
  const auto source = QStringLiteral("**bold** text");
  f.m_editor.setText(source);
  QTRY_VERIFY(f.m_editor.currentDocument());
  const auto removeBody = [&f]() {
    QTextCursor cursor(f.m_editor.document());
    cursor.setPosition(2);
    cursor.setPosition(6, QTextCursor::KeepAnchor);
    cursor.removeSelectedText();
  };
  removeBody();
  QVERIFY(f.m_editor.hasPendingEdits());
  QCOMPARE(f.m_editor.flushPendingEdits(), VAsciiDocEditor::FlushOutcome::Deferred);
  QTRY_VERIFY(!f.m_editor.hasPendingEdits());
  QCOMPARE(f.text(), QStringLiteral(" text"));
  f.m_edit->undo();
  QCOMPARE(f.text(), source);
  f.m_edit->redo();
  QCOMPARE(f.text(), QStringLiteral(" text"));
  f.m_edit->undo();
  QTRY_VERIFY(f.m_editor.currentDocument());
  removeBody();
  f.m_editor.setText(QStringLiteral("**** replacement"));
  QTRY_VERIFY(f.m_editor.currentDocument() && !f.m_editor.hasPendingEdits());
  QCOMPARE(f.text(), QStringLiteral("**** replacement"));
  f.m_editor.setText(source);
  QTRY_VERIFY(f.m_editor.currentDocument());
  removeBody();
  QVERIFY(f.m_editor.hasPendingEdits());
  f.m_editor.setReadOnly(true);
  QTRY_VERIFY(!f.m_editor.hasPendingEdits());
  QCOMPARE(f.m_editor.flushPendingEdits(), VAsciiDocEditor::FlushOutcome::Settled);
  QCOMPARE(f.text(), QStringLiteral("**** text"));
}

void TestAsciiDocEditor::testSemanticTheme() {
  const auto config = makeConfig();
  const auto theme = Theme::createThemeFromContent(QStringLiteral(R"({
    "metadata": {"type":"vtextedit"},
    "editor-styles": {"Text":{"font-size":10}},
    "markdown-syntax-styles": {"H2":{"font-size":18}, "EMPH":{"italic":true},
                               "STRONG":{"bold":true}, "LINK":{"text-color":"#123456"}},
    "asciidoc-editor-styles": {"Text":{"font-size":13}},
    "asciidoc-syntax-styles": {
      "h1":{"font-size":21,"bold":true}, "h2":"@markdown-syntax-styles:H2",
      "strong":{"text-color":"#408052"}, "link":{}, "listmarker":{"text-color":"#804070"},
      "attribute":{"text-color":"#156789"}, "comment":{"italic":true},
      "source":{"font-size":11}, "delimiter":{"text-color":"#321654"},
      "literal":{"text-color":"#853315"}
    }
  })"));
  QVERIFY(theme);
  config->m_textEditorConfig->m_theme = theme;
  config->m_textEditorConfig->m_syntaxTheme = QStringLiteral("Breeze Light");
  Fixture f(config);
  f.show();
  const auto source = QStringLiteral("= Title\n:lang: en\n\n== A _section_\n\n"
                                     "* \U00020000 *word* link:page.adoc[Page]\n\n// comment\n\n"
                                     "....\n*not strong*\n....\n\n[source,cpp]\n----\n"
                                     "int x = 42; // note\n----");
  f.m_editor.setText(source);
  QTRY_VERIFY(f.m_editor.currentDocument());
  const auto format = [&f](int p_line, int p_column) {
    for (const auto &run : f.block(p_line).layout()->formats()) {
      if (p_column >= run.start && p_column < run.start + run.length) {
        return run.format;
      }
    }
    return QTextCharFormat();
  };
  QCOMPARE(f.m_editor.editorFontPointSize(), 13);
  QCOMPARE(theme->editorStyle(Theme::Text).m_fontPointSize, 10);
  QCOMPARE(format(0, 3).fontPointSize(), 21.0);
  QCOMPARE(format(0, 3).fontWeight(), QFont::Bold);
  QCOMPARE(format(1, 2).foreground().color(), QColor("#156789"));
  QCOMPARE(format(3, 7).fontPointSize(), 18.0);
  QVERIFY(format(3, 7).fontItalic());
  QCOMPARE(format(5, 0).foreground().color(), QColor("#804070"));
  QCOMPARE(format(5, 6).foreground().color(), QColor("#408052"));
  QVERIFY(!format(5, 15).hasProperty(QTextFormat::ForegroundBrush));
  QVERIFY(format(7, 3).fontItalic());
  QCOMPARE(format(10, 3).foreground().color(), QColor("#853315"));
  QVERIFY(format(10, 3).fontWeight() < QFont::Bold);
  QCOMPARE(format(14, 0).foreground().color(), QColor("#321654"));
  QCOMPARE(format(15, 0).fontPointSize(), 11.0);
  QVERIFY(f.block(15).layout()->formats().size() > 1);
  const auto prose = f.block(5).layout()->formats();
  const auto code = f.block(15).layout()->formats();
  auto next = makeConfig();
  next->m_textEditorConfig->m_theme = QSharedPointer<Theme>::create();
  *next->m_textEditorConfig->m_theme = *theme;
  next->m_textEditorConfig->m_syntaxTheme = QStringLiteral("Breeze Dark");
  f.m_editor.setConfig(next);
  QCOMPARE(f.block(5).layout()->formats(), prose);
  QVERIFY(f.block(15).layout()->formats() != code);
  f.m_editor.zoom(2);
  QCOMPARE(format(0, 3).fontPointSize(), 23.0);
  QCOMPARE(format(15, 0).fontPointSize(), 13.0);
  auto legacy = makeConfig();
  legacy->m_textEditorConfig->m_theme = Theme::createThemeFromContent(QStringLiteral(R"({
    "metadata":{"type":"vtextedit"}, "editor-styles":{"Text":{"font-size":12}},
    "markdown-syntax-styles":{"H1":{"font-size":19},"STRONG":{"bold":true}}
  })"));
  f.m_editor.setConfig(legacy);
  QCOMPARE(f.m_editor.editorFontPointSize(), 14);
  QCOMPARE(format(0, 3).fontPointSize(), 21.0);
  QCOMPARE(format(5, 6).fontWeight(), QFont::Bold);
  QCOMPARE(f.text(), source);
  QVERIFY(!f.m_editor.document()->isUndoAvailable());
  f.select(0, 2);
  f.m_edit->insertPlainText(QStringLiteral("Plain "));
  QTRY_VERIFY(f.m_editor.currentDocument());
  QVERIFY(!format(0, 6).hasProperty(QTextFormat::FontPointSize));
  f.m_edit->undo();
  QTRY_VERIFY(f.m_editor.currentDocument());
  QCOMPARE(format(0, 3).fontPointSize(), 21.0);
}

void TestAsciiDocEditor::testPreviewResources() {
  QStringList images;
  QStringList blockMath;
  QStringList inlineMath;
  auto config = makeConfig();
  config->m_inplacePreviewSources = AsciiDocEditorConfig::Image | AsciiDocEditorConfig::Stem;
  config->m_imageReader = [&](const QString &p_target) {
    images << p_target;
    return previewImage();
  };
  config->m_stemRenderer = [&](const QString &p_formula, bool p_block) {
    (p_block ? blockMath : inlineMath) << p_formula;
    return previewImage();
  };
  Fixture f(config);
  f.show();
  f.m_editor.setInplacePreviewEnabled(true);
  const QString source =
      QStringLiteral("= Demo\n:imagesdir: art\n:icon: leaf.png\n:stem:\n\n"
                     "image::{icon}[Leaf]\n\nInline image:bud.png[Bud] and stem:[x+y].\n\n"
                     "[stem]\n++++\na+b\n++++\n\n....\nimage:not.png[]\n....");
  f.m_editor.setText(source);
  QTRY_VERIFY(images.contains(QStringLiteral("art/leaf.png")) &&
              images.contains(QStringLiteral("art/bud.png")));
  QTRY_VERIFY(blockMath.contains(QStringLiteral("a+b")) &&
              inlineMath.contains(QStringLiteral("x+y")));
  for (const auto &target : images) {
    QVERIFY(!target.endsWith(QStringLiteral("not.png")));
  }
  QCOMPARE(f.text(), source);
  const auto leaf = f.m_editor.previewAt(source.indexOf(QStringLiteral("Leaf")));
  QVERIFY(leaf.m_widget && !leaf.m_onWidget);
  QCOMPARE(leaf.m_start, source.indexOf(QStringLiteral("image::")));
  QCOMPARE(f.m_editor.previewAt(source.indexOf(QStringLiteral("[Leaf]")) + 6).m_widget,
           leaf.m_widget);
  const int bud = source.indexOf(QStringLiteral("[Bud]"));
  const auto budHit = f.m_editor.previewAt(bud);
  QVERIFY(budHit.m_widget && budHit.m_widget != leaf.m_widget);
  QVERIFY(!f.m_editor.previewAt(bud + 5).m_widget);
  QVERIFY(f.m_editor.previewAt(source.indexOf(QStringLiteral("x+y"))).m_widget);
  // Multi-block stem is auto-folded here: first block matches, hidden body/last do not.
  const int stemOpen = source.indexOf(QStringLiteral("++++\na+b"));
  const int stemClose = source.indexOf(QStringLiteral("++++\n\n...."));
  QVERIFY(f.m_editor.previewAt(stemOpen).m_widget);
  QVERIFY(!f.m_editor.previewAt(source.indexOf(QStringLiteral("a+b"))).m_widget);
  QVERIFY(!f.m_editor.previewAt(stemClose).m_widget);
  f.m_edit->insertPlainText(QStringLiteral("New"));
  QVERIFY(!f.m_editor.previewAt(leaf.m_start).m_widget);
}

void TestAsciiDocEditor::testPreviewFolding() {
  QPointer<QLabel> preview;
  auto config = makeConfig();
  config->m_inplacePreviewSources = AsciiDocEditorConfig::Source;
  Fixture f(config);
  f.show();
  const auto source = QStringLiteral("= Preview\n\n[source,cpp]\n----\nint i;\n----\n\n"
                                     "[source,mermaid]\n----\ngraph LR; A-->B\n----\n\nAfter");
  f.m_editor.setText(source);
  f.select(0);
  QTRY_VERIFY(f.m_editor.currentDocument());
  // Enabling Source alone must not duplicate or auto-fold either listing.
  QVERIFY(f.block(4).isVisible());
  QVERIFY(f.block(9).isVisible());

  config->m_previewFactory = [&](const adoc::Block &p_block, const QString &,
                                 QWidget *p_parent) -> QWidget * {
    if (p_block.m_kind != adoc::BlockKind::Source ||
        p_block.m_language != QStringLiteral("mermaid")) {
      return nullptr;
    }
    preview = new QLabel(QStringLiteral("A \u2192 B"), p_parent);
    return preview;
  };
  f.m_editor.setConfig(config);
  QTRY_VERIFY(preview && preview->isVisible() && !preview->size().isEmpty());
  QVERIFY(f.block(4).isVisible());
  QTRY_VERIFY(!f.block(9).isVisible());
  QVERIFY(f.block(8).isVisible());
  QVERIFY(f.m_edit->viewport()->isAncestorOf(preview));
  const auto location = preview->mapTo(f.m_edit->viewport(), QPoint());
  QVERIFY(f.m_edit->viewport()->rect().intersects(QRect(location, preview->size())));
  const int openPos = f.block(8).position();
  const int body = source.indexOf(QStringLiteral("graph LR"));
  const int closePos = f.block(10).position();
  // Folded: first block matches, hidden body does not, widget matches.
  const auto hit = f.m_editor.previewAt(openPos);
  QCOMPARE(hit.m_widget, preview.data());
  QCOMPARE(hit.m_start, openPos);
  QCOMPARE(hit.m_anchorPos, openPos);
  QVERIFY(!f.m_editor.previewAt(body).m_widget);
  const auto onWidget = f.m_editor.previewAt(
      0, preview->geometry().intersected(f.m_edit->viewport()->rect()).center());
  QVERIFY(onWidget.m_onWidget && onWidget.m_widget == preview);
  QCOMPARE(onWidget.m_start, hit.m_start);
  QCOMPARE(onWidget.m_anchorPos, openPos);
  f.m_editor.setInplacePreviewEnabled(false);
  QTRY_VERIFY(!preview || !preview->isVisible());
  QTRY_VERIFY(f.block(9).isVisible());
  QVERIFY(!f.m_editor.previewAt(openPos).m_widget);

  config->m_autoFoldPreviewedBlocks = false;
  f.m_editor.setConfig(config);
  f.m_editor.setInplacePreviewEnabled(true);
  QTRY_VERIFY(preview && preview->isVisible());
  QVERIFY(f.block(9).isVisible());
  // Unfolded: last block and widget match; first block and body do not.
  QVERIFY(!f.m_editor.previewAt(openPos).m_widget);
  QVERIFY(!f.m_editor.previewAt(body).m_widget);
  const auto unfoldedHit = f.m_editor.previewAt(closePos);
  QCOMPARE(unfoldedHit.m_widget, preview.data());
  QCOMPARE(unfoldedHit.m_start, openPos);
  QCOMPARE(unfoldedHit.m_anchorPos, closePos);
  const auto unfoldedWidget = f.m_editor.previewAt(
      0, preview->geometry().intersected(f.m_edit->viewport()->rect()).center());
  QVERIFY(unfoldedWidget.m_onWidget && unfoldedWidget.m_widget == preview);
  QCOMPARE(unfoldedWidget.m_start, openPos);
  QCOMPARE(unfoldedWidget.m_anchorPos, closePos);
  QCOMPARE(f.text(), source);
}

namespace {
QSharedPointer<AsciiDocEditorConfig> tableConfig() {
  auto config = makeConfig();
  config->m_tableEditingEnabled = true;
  config->m_inplacePreviewSources = AsciiDocEditorConfig::Table;
  return config;
}

QTextTable *tableOf(VTextEdit *p_sheet) {
  return qobject_cast<QTextTable *>(p_sheet->document()->rootFrame()->childFrames().value(0));
}

VTextEdit *visibleSheet(const Fixture &p_fixture) {
  const auto tables =
      p_fixture.m_edit->viewport()->findChildren<VTextEdit *>(QStringLiteral("asciidocTableSheet"));
  for (auto *table : tables) {
    if (table->isVisible() && tableOf(table)) {
      return table;
    }
  }
  return nullptr;
}

QTextCursor cellSelection(VTextEdit *p_sheet, int p_row, int p_column) {
  const auto cell = tableOf(p_sheet)->cellAt(p_row, p_column);
  auto cursor = cell.firstCursorPosition();
  cursor.setPosition(cell.lastPosition(), QTextCursor::KeepAnchor);
  return cursor;
}

QPoint cellPoint(VTextEdit *p_sheet, int p_row, int p_column, int p_offset = 0) {
  auto cursor = tableOf(p_sheet)->cellAt(p_row, p_column).firstCursorPosition();
  cursor.setPosition(cursor.position() + p_offset);
  return p_sheet->cursorRect(cursor).center();
}

// QMenu::exec() runs a nested loop. Always close the popup, even if a check fails
// or triggering an action retires the sheet while the menu is open.
template <typename Operation>
void withTableMenu(VTextEdit *p_sheet, const QPoint &p_pos, Operation p_operation) {
  bool opened = false;
  QTimer timer;
  QTimer::singleShot(2000, &timer, [&]() {
    if (!opened) {
      for (auto *widget : QApplication::topLevelWidgets()) {
        if (auto *menu = qobject_cast<QMenu *>(widget); menu && menu->isVisible()) {
          menu->close();
        }
      }
    }
  });
  QObject::connect(&timer, &QTimer::timeout, [&]() {
    QPointer<QMenu> popup = qobject_cast<QMenu *>(QApplication::activePopupWidget());
    if (!popup) {
      return;
    }
    timer.stop();
    opened = true;
    const auto close = qScopeGuard([&]() {
      if (popup) {
        popup->close();
      }
    });
    auto *menu = popup->findChild<QMenu *>(QStringLiteral("TablePreviewTableMenu"));
    QVERIFY(menu);
    QCOMPARE(popup->actions().value(0), menu->menuAction());
    QVERIFY(!menu->findChild<QAction *>(QStringLiteral("CopyAsMarkdown")));
    p_operation(popup.data(), menu);
  });
  timer.start(5);
  const auto reason =
      p_pos == QPoint(-1, -1) ? QContextMenuEvent::Keyboard : QContextMenuEvent::Mouse;
  QContextMenuEvent event(reason, p_pos, p_sheet->viewport()->mapToGlobal(p_pos));
  QApplication::sendEvent(p_sheet->viewport(), &event);
  QVERIFY(opened);
}

void tableAction(VTextEdit *p_sheet, const QPoint &p_pos, const QString &p_name) {
  withTableMenu(p_sheet, p_pos, [&](QMenu *p_popup, QMenu *p_menu) {
    auto *action = p_menu->findChild<QAction *>(p_name);
    QVERIFY2(action && action->isEnabled(), qPrintable(p_name));
    QVERIFY(!p_popup->actions().contains(action));
    if (p_menu->actions().contains(action)) {
      QTest::mouseClick(p_popup, Qt::LeftButton, {},
                        p_popup->actionGeometry(p_menu->menuAction()).center());
      QTRY_VERIFY(p_menu->isVisible());
      QTest::mouseClick(p_menu, Qt::LeftButton, {}, p_menu->actionGeometry(action).center());
    } else {
      // Alignment entries live one level deeper.
      action->trigger();
    }
  });
}

void verifyDisabled(QMenu *p_menu, const char *p_name) {
  const auto *action = p_menu->findChild<QAction *>(QString::fromLatin1(p_name));
  QVERIFY2(action && !action->isEnabled(), p_name);
}

const adoc::Block *tableBlock(const AsciiDocDocumentPtr &p_doc) {
  for (const auto &block : p_doc->blocks()) {
    if (block.m_kind == adoc::BlockKind::Table) {
      return &block;
    }
  }
  return nullptr;
}

} // namespace

void TestAsciiDocEditor::testPreviewRetry() {
  bool ready = false;
  QStringList reads;
  int attempts = 0;
  QPointer<QLabel> diagram;
  auto config = tableConfig();
  config->m_inplacePreviewSources |= AsciiDocEditorConfig::Image | AsciiDocEditorConfig::Source;
  config->m_imageReader = [&](const QString &p_target) {
    reads.append(p_target);
    return ready || p_target.startsWith(u"ok") ? previewImage() : QImage();
  };
  config->m_previewFactory = [&](const adoc::Block &p_block, const QString &,
                                 QWidget *p_parent) -> QWidget * {
    if (p_block.m_language != QStringLiteral("mermaid")) {
      return nullptr;
    }
    ++attempts;
    if (ready) {
      diagram = new QLabel(QStringLiteral("Diagram"), p_parent);
    }
    return diagram.data();
  };
  Fixture f(config);
  f.show();
  const auto source =
      QStringLiteral("Intro\n\nimage::ok.png[]\n\nInline image:later.png[]\n\n"
                     "|===\n| image:ok-cell.png[] image:cell.png[] | Apple\n|===\n\n"
                     "[mermaid]\n----\ngraph LR; A-->B\n----");
  f.m_editor.setText(source);
  QTRY_VERIFY(visibleSheet(f) && f.m_editor.currentDocument());
  const auto snapshot = f.m_editor.currentDocument();
  QPointer<VTextEdit> sheet = visibleSheet(f);
  QPointer<QLabel> existing =
      f.m_edit->viewport()->findChild<QLabel *>(QStringLiteral("asciidocImagePreview"));
  QVERIFY(existing);
  QCOMPARE(attempts, 1);
  QVERIFY(f.block(13).isVisible());
  QCOMPARE(sheet->document()->toPlainText().count(QChar::ObjectReplacementCharacter), 0);
  {
    int previewCount = 0;
    for (QTextBlock b = sheet->document()->begin(); b.isValid(); b = b.next()) {
      if (const auto data = BlockPreviewData::get(b)) {
        previewCount += data->getPreviewData().size();
      }
    }
    QCOMPARE(previewCount, 1);
  }
  sheet->setFocus();
  sheet->setTextCursor(cellSelection(sheet, 0, 1));
  QTest::keyClicks(sheet, "Pear");
  QVERIFY(f.m_editor.hasPendingEdits());
  reads.clear();
  ready = true;
  f.m_editor.refreshPendingPreviews();
  QCOMPARE(attempts, 2);
  QVERIFY(diagram && existing);
  QVERIFY(!f.block(13).isVisible());
  QCOMPARE(reads, QStringList({QStringLiteral("later.png"), QStringLiteral("cell.png")}));
  QCOMPARE(sheet->document()->toPlainText().count(QChar::ObjectReplacementCharacter), 0);
  {
    int previewCount = 0;
    for (QTextBlock b = sheet->document()->begin(); b.isValid(); b = b.next()) {
      if (const auto data = BlockPreviewData::get(b)) {
        previewCount += data->getPreviewData().size();
      }
    }
    QCOMPARE(previewCount, 2);
  }
  f.m_editor.refreshPendingPreviews();
  QCOMPARE(reads.size(), 2);
  QCOMPARE(attempts, 2);
  QCOMPARE(f.m_editor.currentDocument(), snapshot);
  QCOMPARE(visibleSheet(f), sheet.data());
  QVERIFY(sheet->hasFocus());
  QCOMPARE(cellSelection(sheet, 0, 1).selectedText(), QStringLiteral("Pear"));
  QVERIFY(f.m_editor.hasPendingEdits());
  QCOMPARE(f.text(), source);
  QCOMPARE(f.m_editor.flushPendingEdits(), VAsciiDocEditor::FlushOutcome::Settled);
  QCOMPARE(f.text(), QString(source).replace(QStringLiteral("Apple"), QStringLiteral("Pear")));
}

void TestAsciiDocEditor::testStemDialect() {
  QStringList ascii, tex;
  int legacy = 0;
  bool ready = false;
  auto config = tableConfig();
  config->m_inplacePreviewSources |= AsciiDocEditorConfig::Stem;
  config->m_stemRenderer = [&](const QString &, bool) {
    ++legacy;
    return previewImage();
  };
  config->m_typedStemRenderer = [&](const QString &p_formula, bool p_block, bool p_ascii) {
    (p_ascii ? ascii : tex).append((p_block ? QStringLiteral("block:") : QString()) + p_formula);
    return p_ascii && !ready ? QImage() : previewImage();
  };
  Fixture f(config);
  f.show();
  const auto source = QStringLiteral("= Title\n:stem: asciimath\n\n"
                                     "stem:[inline] latexmath:[tex] asciimath:[ascii]\n\n"
                                     "[stem]\n++++\nblock\n++++\n\n"
                                     "|===\n| latexmath:[same] | stem:[same]\n|===");
  f.m_editor.setText(source);
  QTRY_VERIFY(visibleSheet(f) && f.m_editor.currentDocument());
  QCOMPARE(legacy, 0);
  QCOMPARE(ascii, QStringList({QStringLiteral("block:block"), QStringLiteral("inline"),
                               QStringLiteral("ascii"), QStringLiteral("same")}));
  QCOMPARE(tex, QStringList({QStringLiteral("tex"), QStringLiteral("same")}));
  QCOMPARE(visibleSheet(f)->document()->toPlainText().count(QChar::ObjectReplacementCharacter), 0);
  {
    int previewCount = 0;
    for (QTextBlock b = visibleSheet(f)->document()->begin(); b.isValid(); b = b.next()) {
      if (const auto data = BlockPreviewData::get(b)) {
        previewCount += data->getPreviewData().size();
      }
    }
    QCOMPARE(previewCount, 1);
  }
  ready = true;
  f.m_editor.refreshPendingPreviews();
  QCOMPARE(ascii.size(), 8);
  QCOMPARE(tex.size(), 2);
  QCOMPARE(visibleSheet(f)->document()->toPlainText().count(QChar::ObjectReplacementCharacter), 0);
  {
    int previewCount = 0;
    for (QTextBlock b = visibleSheet(f)->document()->begin(); b.isValid(); b = b.next()) {
      if (const auto data = BlockPreviewData::get(b)) {
        previewCount += data->getPreviewData().size();
      }
    }
    QCOMPARE(previewCount, 2);
  }
  ascii.clear();
  tex.clear();
  f.select(source.indexOf(QStringLiteral("asciimath")), 9);
  f.m_edit->insertPlainText(QStringLiteral("latexmath"));
  QTRY_VERIFY(f.m_editor.currentDocument());
  QVERIFY(ascii.isEmpty());
  QCOMPARE(tex, QStringList({QStringLiteral("block:block"), QStringLiteral("inline"),
                             QStringLiteral("same")}));
  QCOMPARE(legacy, 0);
}

void TestAsciiDocEditor::testPreviewCacheNewline() {
  class HideObserver : public QObject {
  public:
    int m_hides = 0;
    bool eventFilter(QObject *, QEvent *p_event) override {
      if (p_event->type() == QEvent::Hide) {
        ++m_hides;
      }
      return false;
    }
  } observer;
  auto config = tableConfig();
  config->m_concealPreset = MarkdownConcealPreset::Moderate;
  config->m_inplacePreviewSources |=
      AsciiDocEditorConfig::Image | AsciiDocEditorConfig::Stem | AsciiDocEditorConfig::Source;
  int reads = 0;
  int formulas = 0;
  int diagrams = 0;
  QPointer<QLabel> diagram;
  config->m_imageReader = [&](const QString &) {
    ++reads;
    return previewImage();
  };
  config->m_stemRenderer = [&](const QString &, bool) {
    ++formulas;
    return previewImage();
  };
  config->m_previewFactory = [&](const adoc::Block &p_block, const QString &,
                                 QWidget *p_parent) -> QWidget * {
    if (p_block.m_kind != adoc::BlockKind::Source) {
      return nullptr;
    }
    ++diagrams;
    diagram = new QLabel(QStringLiteral("Diagram"), p_parent);
    return diagram;
  };
  Fixture f(config);
  f.show();
  f.m_editor.resize(900, 950);
  const auto source = QStringLiteral("Intro\n\n*word* image:leaf.png[] stem:[x]\n\n"
                                     "|===\n| image:cell.png[] | Tea\n|===\n\n"
                                     "[source,mermaid]\n----\ngraph LR; A-->B\n----\n\nAfter");
  f.m_editor.setText(source);
  QTRY_VERIFY(visibleSheet(f) && diagram && diagram->isVisible());
  QPointer<VTextEdit> sheet = visibleSheet(f);
  const auto originalDiagram = diagram;
  const auto originalRevision = sheet->document()->revision();
  const auto top = diagram->y();
  const auto widthAt = [&f](int p_line) {
    QTextCursor cursor(f.block(p_line));
    const int left = f.m_edit->cursorRect(cursor).left();
    cursor.setPosition(cursor.position() + 6);
    return f.m_edit->cursorRect(cursor).left() - left;
  };
  const int width = widthAt(2);
  QVERIFY(width > 0);
  sheet->installEventFilter(&observer);
  diagram->installEventFilter(&observer);
  QCOMPARE(reads, 2);
  QCOMPARE(formulas, 1);
  QCOMPARE(diagrams, 1);

  f.select(5);
  QTest::keyClick(f.m_edit, Qt::Key_Return);
  QVERIFY(!f.m_editor.currentDocument());
  QVERIFY(sheet && sheet->isReadOnly());
  QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
  QVERIFY(sheet && sheet->isVisible() && originalDiagram && originalDiagram->isVisible());
  QCOMPARE(widthAt(3), width);
  f.m_edit->insertPlainText(QStringLiteral("one\ntwo\n"));
  QTRY_VERIFY(f.m_editor.currentDocument());
  QTRY_VERIFY(diagram && diagram->y() > top);
  QCOMPARE(diagram, originalDiagram);
  QVERIFY(sheet && sheet == visibleSheet(f) && !sheet->isReadOnly());
  QCOMPARE(sheet->document()->revision(), originalRevision);
  QCOMPARE(observer.m_hides, 0);
  QCOMPARE(reads, 2);
  QCOMPARE(formulas, 1);
  QCOMPARE(diagrams, 1);
  QCOMPARE(widthAt(5), width);

  // The retained sheet now edits the rebased table, never its old coordinates.
  const auto before = f.text();
  sheet->setFocus();
  sheet->setTextCursor(cellSelection(sheet, 0, 1));
  QTest::keyClicks(sheet, "Coffee");
  QTest::keyClick(sheet, Qt::Key_Return);
  QCOMPARE(f.text(), QString(before).replace(QStringLiteral("Tea"), QStringLiteral("Coffee")));
  QTRY_VERIFY(f.m_editor.currentDocument());
  QCOMPARE(reads, 2); // A text-only cell commit must not reload the adjacent image.
  QCOMPARE(diagrams, 1);
  QCOMPARE(formulas, 1);
  f.m_edit->undo();
  QCOMPARE(f.text(), before);
  QTRY_VERIFY(f.m_editor.currentDocument() && visibleSheet(f));
  sheet = visibleSheet(f);
  const int previousReads = reads;
  sheet->setFocus();
  sheet->setTextCursor(cellSelection(sheet, 0, 1));
  QTest::keyClicks(sheet, "image:new.png[]");
  QTest::keyClick(sheet, Qt::Key_Return);
  QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
  QCOMPARE(reads, previousReads + 1);
  QTRY_VERIFY(f.m_editor.currentDocument());
  QCOMPARE(reads, previousReads + 1);
  QCOMPARE(sheet->document()->toPlainText().count(QChar::ObjectReplacementCharacter), 0);
  {
    int previewCount = 0;
    for (QTextBlock b = sheet->document()->begin(); b.isValid(); b = b.next()) {
      if (const auto data = BlockPreviewData::get(b)) {
        previewCount += data->getPreviewData().size();
      }
    }
    QCOMPARE(previewCount, 2);
  }
}

void TestAsciiDocEditor::testPreviewCacheDependencies() {
  QStringList reads;
  auto config = tableConfig();
  config->m_inplacePreviewSources |= AsciiDocEditorConfig::Image;
  config->m_imageReader = [&](const QString &p_target) {
    reads.append(p_target);
    return previewImage();
  };
  Fixture f(config);
  f.show();
  const auto source = QStringLiteral("= Guide\n:imagesdir: art\n\nimage::same.png[]\n\n"
                                     "image::same.png[]\n\n|===\n| image:cell.png[] | Two\n|===");
  f.m_editor.setText(source);
  QTRY_VERIFY(f.m_editor.currentDocument() && visibleSheet(f));
  QCOMPARE(reads.count(QStringLiteral("art/same.png")), 2);
  QCOMPARE(reads.count(QStringLiteral("art/cell.png")), 1);
  const auto labels =
      f.m_edit->viewport()->findChildren<QLabel *>(QStringLiteral("asciidocImagePreview"));
  QCOMPARE(labels.size(), 2);
  QPointer<QLabel> second(labels.last());
  reads.clear();
  f.select(source.indexOf(QStringLiteral("same.png")), 4);
  f.m_edit->insertPlainText(QStringLiteral("new"));
  QTRY_VERIFY(f.m_editor.currentDocument());
  QCOMPARE(reads, QStringList({QStringLiteral("art/new.png")}));
  QVERIFY(second && second->isVisible());

  reads.clear();
  f.select(f.text().indexOf(QStringLiteral("art")), 3);
  f.m_edit->insertPlainText(QStringLiteral("assets"));
  QTRY_VERIFY(f.m_editor.currentDocument());
  QCOMPARE(reads.size(), 3);
  QVERIFY(reads.contains(QStringLiteral("assets/new.png")));
  QVERIFY(reads.contains(QStringLiteral("assets/same.png")));
  QVERIFY(reads.contains(QStringLiteral("assets/cell.png")));
  reads.clear();
  f.m_editor.setText(f.text());
  QTRY_VERIFY(f.m_editor.currentDocument());
  QCOMPARE(reads.size(), 3); // A new document is not an edit, even with identical bytes.
  reads.clear();
  f.m_editor.setConfig(config);
  QTRY_COMPARE(reads.size(), 3);
  f.m_editor.setInplacePreviewEnabled(false);
  QTRY_VERIFY(!visibleSheet(f));
}

void TestAsciiDocEditor::testInlineCacheContext() {
  Fixture f;
  const auto link = QStringLiteral("\U00020000 link:page.adoc[Page] [[spot]]");
  f.m_editor.setText(QStringLiteral("Intro\n\n") + link + QStringLiteral("\n\nTail"));
  QTRY_VERIFY(f.m_editor.currentDocument());
  const auto compareFresh = [&]() {
    const auto live = f.m_editor.currentDocument();
    const auto fresh = AsciiDocDocument::parse(f.text());
    QVERIFY(live && fresh);
    QCOMPARE(live->targetPosition(QStringLiteral("spot")),
             fresh->targetPosition(QStringLiteral("spot")));
    QCOMPARE(live->inlines().size(), fresh->inlines().size());
    for (int i = 0; i < live->inlines().size(); ++i) {
      const auto &a = live->inlines().at(i);
      const auto &b = fresh->inlines().at(i);
      QCOMPARE(a.m_start, b.m_start);
      QCOMPARE(a.m_end, b.m_end);
      QCOMPARE(a.m_bodyStart, b.m_bodyStart);
      QCOMPARE(a.m_bodyEnd, b.m_bodyEnd);
      QCOMPARE(a.m_target, b.m_target);
      QCOMPARE(a.m_kind, b.m_kind);
    }
  };
  f.select(7);
  f.m_edit->insertPlainText(link + '\n');
  QTRY_VERIFY(f.m_editor.currentDocument());
  compareFresh();
  f.select(7);
  f.m_edit->insertPlainText(QStringLiteral("----\n"));
  QTRY_VERIFY(f.m_editor.currentDocument());
  compareFresh();
  QVERIFY(f.m_editor.currentDocument()->inlines().isEmpty());
  f.m_edit->undo();
  QTRY_VERIFY(f.m_editor.currentDocument());
  compareFresh();
  // Truncating through the last line turns the preceding link into the
  // unterminated final line. Its ending has no physical newline to compare.
  f.select(f.text().indexOf(QStringLiteral("\n\nTail")), 6);
  f.m_edit->textCursor().removeSelectedText();
  QTRY_VERIFY(f.m_editor.currentDocument());
  QVERIFY(f.text().endsWith(link));
  compareFresh();
}

void TestAsciiDocEditor::testListingCacheRebase() {
  Fixture f;
  f.show();
  const auto code = QStringLiteral("int value = 42; // comment");
  f.m_editor.setText(QStringLiteral("Intro\n\n[source,cpp]\n----\n") + code +
                     QStringLiteral("\n----\n\nTail"));
  QTRY_VERIFY(f.m_editor.currentDocument() && f.block(4).layout()->formats().size() > 1);
  const auto before = f.block(4).layout()->formats();
  f.select(5);
  QTest::keyClick(f.m_edit, Qt::Key_Return);
  QVERIFY(!f.m_editor.currentDocument());
  QCOMPARE(f.block(5).text(), code);
  QCOMPARE(f.block(5).layout()->formats(), before);
  QTRY_VERIFY(f.m_editor.currentDocument());
  QCOMPARE(f.block(5).layout()->formats(), before);
  f.select(f.text().indexOf(QStringLiteral("cpp")), 3);
  f.m_edit->insertPlainText(QStringLiteral("unknown-language"));
  QTRY_VERIFY(f.m_editor.currentDocument());
  QVERIFY(f.block(5).layout()->formats() != before);
  f.m_edit->undo();
  QTRY_VERIFY(f.m_editor.currentDocument());
  QCOMPARE(f.block(5).layout()->formats(), before);
}

void TestAsciiDocEditor::testTableAvailability() {
  auto config = makeConfig();
  config->m_inplacePreviewSources = AsciiDocEditorConfig::Table;
  Fixture f(config);
  f.show();
  const auto source = QStringLiteral("Before\n\n|===\n| Alpha | Beta\n|===\n\nAfter");
  f.m_editor.setText(source);
  QTRY_VERIFY(visibleSheet(f));
  auto *sheet = visibleSheet(f);
  QVERIFY(sheet->isReadOnly());
  sheet->setFocus();
  sheet->setTextCursor(cellSelection(sheet, 0, 0));
  QTest::keyClicks(sheet, "X");
  QTest::keyClick(sheet, Qt::Key_Delete);
  QCOMPARE(f.text(), source);
  QVERIFY(!f.m_editor.handleTypeAction(AsciiDocAction::Bold));
  QCOMPARE(cellSelection(sheet, 0, 0).selectedText(), QStringLiteral("Alpha"));
  f.m_edit->setFocus();
  f.m_editor.setInplacePreviewEnabled(false);
  QTRY_VERIFY(!visibleSheet(f) && f.block(3).isVisible());

  QPointer<QLabel> custom;
  config->m_previewFactory = [&](const adoc::Block &p_block, const QString &,
                                 QWidget *p_parent) -> QWidget * {
    if (p_block.m_kind != adoc::BlockKind::Table) {
      return nullptr;
    }
    custom = new QLabel(QStringLiteral("Custom table"), p_parent);
    return custom;
  };
  f.m_editor.setConfig(config);
  f.m_editor.setInplacePreviewEnabled(true);
  QTRY_VERIFY(custom && custom->isVisible());
  QVERIFY(!visibleSheet(f));
  QCOMPARE(f.text(), source);
  QVERIFY(!f.m_editor.document()->isUndoAvailable());
}

void TestAsciiDocEditor::testTableLimits_data() {
  QTest::addColumn<int>("rows");
  QTest::addColumn<int>("columns");
  QTest::addColumn<bool>("mounted");
  QTest::newRow("300 slots") << 20 << 15 << true;
  QTest::newRow("over 300 slots") << 21 << 15 << false;
  QTest::newRow("over 200 columns") << 1 << 201 << false;
}

void TestAsciiDocEditor::testTableLimits() {
  QFETCH(int, rows);
  QFETCH(int, columns);
  QFETCH(bool, mounted);
  Fixture f(tableConfig());
  f.show();
  const auto row = QStringLiteral("| item ").repeated(columns) + u'\n';
  const auto source =
      QStringLiteral("Before\n\n|===\n") + row.repeated(rows) + QStringLiteral("|===\n\nAfter");
  f.m_editor.setText(source);
  QTRY_VERIFY(f.m_editor.currentDocument());
  const auto doc = f.m_editor.currentDocument();
  const auto *block = tableBlock(doc);
  QVERIFY(block);
  QCOMPARE(block->m_rows.size(), rows);
  QCOMPARE(block->m_rows.first().size(), columns);
  if (mounted) {
    QTRY_VERIFY(visibleSheet(f));
    QCOMPARE(tableOf(visibleSheet(f))->rows(), rows);
    QCOMPARE(tableOf(visibleSheet(f))->columns(), columns);
    QVERIFY(!f.block(3).isVisible());
  } else {
    QVERIFY(!visibleSheet(f));
    for (int line = block->m_firstLine; line <= block->m_lastLine; ++line) {
      QVERIFY(f.block(line).isVisible());
    }
  }
  QCOMPARE(f.text(), source);
  QVERIFY(!f.m_editor.document()->isUndoAvailable());
}

void TestAsciiDocEditor::testTableInsertion() {
  Fixture f(tableConfig());
  f.show();
  const auto prefix = QStringLiteral("Before\n\n");
  f.m_editor.setText(prefix);
  f.select(prefix.size());
  QVERIFY(f.m_editor.handleTypeAction(AsciiDocAction::Table, QSize(2, 3)));
  QCOMPARE(f.m_edit->textCursor().position(), prefix.size());
  QTRY_VERIFY(visibleSheet(f));
  QVERIFY(f.block(2).isVisible());
  QVERIFY(!f.block(3).isVisible());
}

void TestAsciiDocEditor::testTableEditing() {
  Fixture f(tableConfig());
  f.show();
  f.m_editor.setInplacePreviewEnabled(true);
  const QString source =
      QStringLiteral("Before\n\n|===\n| Name | Value\n\n| Apple | 10\n|===\n\nAfter");
  f.m_editor.setText(source);
  QTRY_VERIFY(visibleSheet(f));
  QVERIFY(f.block(2).isVisible());
  QVERIFY(!f.block(3).isVisible());
  auto *sheet = visibleSheet(f);
  QVERIFY(!sheet->isReadOnly());
  QCOMPARE(cellSelection(sheet, 1, 0).selectedText(), QStringLiteral("Apple"));
  sheet->setFocus();
  sheet->setTextCursor(cellSelection(sheet, 1, 0));
  QTest::keyClicks(sheet, "Pear");
  QCOMPARE(f.text(), source);
  const auto edited = QString(source).replace(QStringLiteral("Apple"), QStringLiteral("Pear"));
  QTRY_COMPARE(f.text(), edited);
  f.m_edit->undo();
  QCOMPARE(f.text(), source);
  QTRY_VERIFY(f.m_editor.currentDocument() && visibleSheet(f));
  // A queued change from a retired sheet must not overwrite newer source.
  QPointer<VTextEdit> old = visibleSheet(f);
  old->setFocus();
  old->setTextCursor(cellSelection(old, 1, 0));
  QTest::keyClicks(old, "Pending");
  f.select(0);
  f.m_edit->insertPlainText(QStringLiteral("New "));
  if (old && tableOf(old)) {
    cellSelection(old, 1, 0).insertText(QStringLiteral("Stale"));
    QTest::keyClick(old, Qt::Key_Return);
  }
  QTRY_VERIFY(f.m_editor.currentDocument() && visibleSheet(f));
  const auto replacement = QStringLiteral("New ") + source;
  QCOMPARE(f.text(), replacement);
  old = visibleSheet(f);
  f.m_editor.setReadOnly(true);
  if (old && tableOf(old)) {
    cellSelection(old, 1, 0).insertText(QStringLiteral("Forbidden"));
    QTest::keyClick(old, Qt::Key_Return);
  }
  QCoreApplication::processEvents();
  QCOMPARE(f.text(), replacement);
}

void TestAsciiDocEditor::testPendingEdits() {
  using Outcome = VAsciiDocEditor::FlushOutcome;
  Fixture f(tableConfig());
  f.show();
  const auto source = QStringLiteral("Before\n\n|===\n| Apple | 1\n|===");
  f.m_editor.setText(source);
  QTRY_VERIFY(visibleSheet(f));
  QSignalSpy pending(&f.m_editor, &VAsciiDocEditor::pendingEditsChanged);
  auto *sheet = visibleSheet(f);
  sheet->setFocus();
  sheet->setTextCursor(tableOf(sheet)->cellAt(0, 0).lastCursorPosition());
  QTest::keyClicks(sheet, "s");
  QVERIFY(f.m_editor.hasPendingEdits());
  QCOMPARE(pending.size(), 1);
  QCOMPARE(pending.first().first().toBool(), true);
  QTest::keyClick(sheet, Qt::Key_Z, Qt::ControlModifier);
  QVERIFY(!f.m_editor.hasPendingEdits());
  QCOMPARE(pending.size(), 2);
  QCOMPARE(pending.last().first().toBool(), false);
  QVERIFY(!f.m_editor.document()->isUndoAvailable());

  sheet->setTextCursor(cellSelection(sheet, 0, 0));
  sheet->insertPlainText(QStringLiteral("unsafe|split"));
  QCOMPARE(f.m_editor.flushPendingEdits(), Outcome::Rejected);
  f.m_editor.setInplacePreviewEnabled(false);
  QCOMPARE(visibleSheet(f), sheet);
  f.m_edit->setFocus();
  QCOMPARE(f.m_editor.flushPendingEdits(), Outcome::Rejected);
  QCOMPARE(f.text(), source);
  QCOMPARE(cellSelection(sheet, 0, 0).selectedText(), QStringLiteral("unsafe|split"));
  QVERIFY(f.m_editor.hasPendingEdits());
  sheet->setFocus();
  QTest::keyClick(sheet, Qt::Key_Escape);
  QVERIFY(!f.m_editor.hasPendingEdits());
  QCOMPARE(cellSelection(sheet, 0, 0).selectedText(), QStringLiteral("Apple"));
  QCOMPARE(pending.size(), 4);
  sheet->setFocus();
  sheet->setTextCursor(cellSelection(sheet, 0, 0));
  QTest::keyClicks(sheet, "Pear");
  QCOMPARE(f.text(), source);
  QCOMPARE(f.m_editor.flushPendingEdits(), Outcome::Settled);
  QVERIFY(!f.m_editor.hasPendingEdits());
  QCOMPARE(pending.size(), 6);
  QCOMPARE(f.text(), QString(source).replace(QStringLiteral("Apple"), QStringLiteral("Pear")));
  f.m_edit->undo();
  QCOMPARE(f.text(), source);
}

void TestAsciiDocEditor::testReentrantFlush() {
  using Outcome = VAsciiDocEditor::FlushOutcome;
  Fixture f(tableConfig());
  f.show();
  const auto source = QStringLiteral("Before\n\n|===\n| Apple | 1\n|===");
  f.m_editor.setText(source);
  QTRY_VERIFY(visibleSheet(f));
  QPointer<VTextEdit> sheet = visibleSheet(f);
  sheet->setFocus();
  sheet->setTextCursor(cellSelection(sheet, 0, 0));
  QTest::keyClicks(sheet, "Pear");
  Outcome nested = Outcome::Settled;
  connect(
      f.m_editor.document(), &QTextDocument::contentsChanged, sheet,
      [&]() {
        nested = f.m_editor.flushPendingEdits();
        sheet->insertPlainText(QStringLiteral("s"));
      },
      Qt::SingleShotConnection);
  QCOMPARE(f.m_editor.flushPendingEdits(), Outcome::Deferred);
  QCOMPARE(nested, Outcome::Deferred);
  QVERIFY(f.m_editor.hasPendingEdits());
  QCOMPARE(cellSelection(sheet, 0, 0).selectedText(), QStringLiteral("Pears"));
  QCOMPARE(f.text(), QString(source).replace(QStringLiteral("Apple"), QStringLiteral("Pear")));
  QCOMPARE(f.m_editor.flushPendingEdits(), Outcome::Settled);
  QCOMPARE(f.text(), QString(source).replace(QStringLiteral("Apple"), QStringLiteral("Pears")));
  QVERIFY(!f.m_editor.hasPendingEdits());

  // A competing source edit suspends this binding, never replacing the grid
  // with the new source or allowing the older sheet to write through it.
  QTRY_VERIFY(f.m_editor.currentDocument() && visibleSheet(f) == sheet);
  sheet->setTextCursor(cellSelection(sheet, 0, 0));
  sheet->insertPlainText(QStringLiteral("Pending"));
  // A source writer edits the document, not the visual cursor: the latter is
  // projected onto the delimiter when the preview has folded the row.
  auto competing = f.m_editor.document()->find(QStringLiteral("Pears"));
  QVERIFY(!competing.isNull());
  competing.insertText(QStringLiteral("Other"));
  QCOMPARE(f.m_editor.flushPendingEdits(), Outcome::Deferred);
  QTRY_VERIFY(f.m_editor.currentDocument());
  QCOMPARE(f.m_editor.flushPendingEdits(), Outcome::Rejected);
  QVERIFY(sheet && f.m_editor.hasPendingEdits());
  QCOMPARE(cellSelection(sheet, 0, 0).selectedText(), QStringLiteral("Pending"));
  QTest::keyClick(sheet, Qt::Key_Escape);
  QVERIFY(!f.m_editor.hasPendingEdits());
  QCOMPARE(f.text(), QString(source).replace(QStringLiteral("Apple"), QStringLiteral("Other")));
}

void TestAsciiDocEditor::testPendingInputMethod() {
  using Outcome = VAsciiDocEditor::FlushOutcome;
  Fixture f(tableConfig());
  f.show();
  const auto source = QStringLiteral("Before\n\n|===\n| Apple | 1\n|===");
  f.m_editor.setText(source);
  QTRY_VERIFY(visibleSheet(f));
  QSignalSpy pending(&f.m_editor, &VAsciiDocEditor::pendingEditsChanged);
  auto *sheet = visibleSheet(f);
  sheet->setFocus();
  // A synthetic preedit has no platform IME to commit it. In particular,
  // settling must not commit the unrelated widget which holds focus.
  QInputMethodEvent composing(QStringLiteral("cha"), {});
  QApplication::sendEvent(f.m_edit, &composing);
  QVERIFY(f.m_editor.hasPendingEdits());
  QCOMPARE(f.m_editor.flushPendingEdits(), Outcome::Deferred);
  QInputMethodEvent clear;
  QApplication::sendEvent(f.m_edit, &clear);
  QVERIFY(!f.m_editor.hasPendingEdits());
  QCOMPARE(pending.size(), 2);
  // Clearing the source IME may have suspended the adapter until its parse settles.
  QTRY_VERIFY(f.m_editor.currentDocument() && visibleSheet(f) && !visibleSheet(f)->isReadOnly());
  sheet = visibleSheet(f);
  sheet->setFocus();
  QTRY_VERIFY(sheet->hasFocus());
  sheet->setTextCursor(tableOf(sheet)->cellAt(0, 0).lastCursorPosition());
  QInputMethodEvent cell(QStringLiteral("cha"), {});
  QApplication::sendEvent(sheet, &cell);
  QCOMPARE(sheet->textCursor().block().layout()->preeditAreaText(), QStringLiteral("cha"));
  QVERIFY(f.m_editor.hasPendingEdits());
  QCOMPARE(f.m_editor.flushPendingEdits(), Outcome::Deferred);
  QCOMPARE(f.text(), source);
  QInputMethodEvent commit;
  commit.setCommitString(QStringLiteral("\u8336"), -5, 5);
  QApplication::sendEvent(sheet, &commit);
  QVERIFY(f.m_editor.hasPendingEdits());
  QCOMPARE(f.m_editor.flushPendingEdits(), Outcome::Settled);
  QCOMPARE(f.text(), QString(source).replace(QStringLiteral("Apple"), QStringLiteral("\u8336")));
  QCOMPARE(pending.size(), 4);
  QVERIFY(!f.m_editor.hasPendingEdits());
}

void TestAsciiDocEditor::testTableStyledCommit() {
  Fixture f(tableConfig());
  f.show();
  const auto source = QStringLiteral("Before\n\n[[inventory]]\n.Inventory\n[cols=\"1,1\"]\n"
                                     "|===\n| Name | Description\n\ne|  Same  | Same\n"
                                     "| Same | Same\n|===\n\nAfter");
  f.m_editor.setText(source);
  QTRY_VERIFY(visibleSheet(f));
  auto *sheet = visibleSheet(f);
  sheet->setFocus();
  QVERIFY(!sheet->isReadOnly());
  withTableMenu(sheet, cellPoint(sheet, 1, 0),
                [](QMenu *, QMenu *p_menu) { verifyDisabled(p_menu, "DeleteTable"); });
  sheet->setTextCursor(cellSelection(sheet, 1, 0));
  QTest::keyClicks(sheet, "Pear");
  QTest::keyClick(sheet, Qt::Key_Return);
  const auto changed =
      QString(source).replace(QStringLiteral("e|  Same"), QStringLiteral("e|  Pear"));
  QCOMPARE(f.text(), changed);
  QTRY_VERIFY(f.m_editor.currentDocument() && visibleSheet(f));

  // The cell payload cannot introduce a new field or corrupt the following cell.
  sheet = visibleSheet(f);
  sheet->setFocus();
  sheet->setTextCursor(cellSelection(sheet, 1, 0));
  sheet->insertPlainText(QStringLiteral("unsafe|split"));
  f.m_edit->setFocus();
  QCOMPARE(f.text(), changed);
  f.m_edit->undo();
  QCOMPARE(f.text(), source);
  QVERIFY(!f.m_editor.document()->isUndoAvailable());
}

void TestAsciiDocEditor::testTableHistory() {
  Fixture f(tableConfig());
  f.show();
  const auto source =
      QStringLiteral("Before\n\n|===\n| First | Second\n| Same | Same\n|===\n\nAfter");
  f.m_editor.setText(source);
  f.select(source.indexOf(QStringLiteral("After")), 5);
  QTRY_VERIFY(visibleSheet(f));
  QPointer<VTextEdit> sheet = visibleSheet(f);
  sheet->setFocus();
  sheet->setTextCursor(tableOf(sheet)->cellAt(1, 0).lastCursorPosition());
  QTest::keyClicks(sheet, "x");
  QTest::keyClick(sheet, Qt::Key_Z, Qt::ControlModifier);
  QCOMPARE(cellSelection(sheet, 1, 0).selectedText(), QStringLiteral("Same"));
  QVERIFY(!f.m_editor.document()->isUndoAvailable());

  // Change two identical fields in the same event turn, before a fresh parse can publish.
  QTest::keyClicks(sheet, "1");
  QTest::keyClick(sheet, Qt::Key_Tab);
  const auto first = QString(source).replace(QStringLiteral("Same |"), QStringLiteral("Same1 |"));
  QCOMPARE(f.text(), first);
  QVERIFY(sheet && sheet->hasFocus());
  QCOMPARE(tableOf(sheet)->cellAt(sheet->textCursor()).column(), 1);
  sheet->setTextCursor(cellSelection(sheet, 1, 1));
  QTest::keyClicks(sheet, "Two");
  QTest::keyClick(sheet, Qt::Key_Return);
  const auto second = QString(first).replace(QStringLiteral("Same\n"), QStringLiteral("Two\n"));
  QCOMPARE(f.text(), second);
  QVERIFY(sheet && sheet->hasFocus());
  sheet->setTextCursor(cellSelection(sheet, 1, 1));
  QTRY_VERIFY(f.m_editor.currentDocument());
  QCOMPARE(f.m_editor.currentDocument()->source(), second);
  QVERIFY(sheet && sheet == visibleSheet(f) && sheet->hasFocus());
  QCOMPARE(sheet->textCursor().selectedText(), QStringLiteral("Two"));
  QCOMPARE(f.m_edit->textCursor().selectedText(), QStringLiteral("After"));
  QTest::keyClick(sheet, Qt::Key_Z, Qt::ControlModifier);
  QTRY_COMPARE(f.text(), first);
  f.m_edit->undo();
  QCOMPARE(f.text(), source);
  QVERIFY(!f.m_editor.document()->isUndoAvailable());
  f.m_edit->redo();
  QCOMPARE(f.text(), first);
  f.m_edit->redo();
  QCOMPARE(f.text(), second);
}

void TestAsciiDocEditor::testTablePreviewChanges_data() {
  QTest::addColumn<QString>("operation");
  QTest::newRow("disable") << QStringLiteral("disable");
  QTest::newRow("zoom") << QStringLiteral("zoom");
  QTest::newRow("config") << QStringLiteral("config");
}

void TestAsciiDocEditor::testTablePreviewChanges() {
  QFETCH(QString, operation);
  Fixture f(tableConfig());
  f.show();
  const auto source = QStringLiteral("Before\n\n|===\n| Name | Qty\n| Apple | 1\n|===\n\nAfter");
  f.m_editor.setText(source);
  QTRY_VERIFY(visibleSheet(f));
  auto *sheet = visibleSheet(f);
  sheet->setFocus();
  sheet->setTextCursor(cellSelection(sheet, 1, 0));
  QTest::keyClicks(sheet, "Pear");
  QCOMPARE(f.text(), source);
  if (operation == QStringLiteral("disable")) {
    f.m_editor.setInplacePreviewEnabled(false);
    QTRY_VERIFY(!visibleSheet(f) && f.block(3).isVisible());
  } else if (operation == QStringLiteral("zoom")) {
    f.m_editor.zoom(1);
  } else {
    auto config = tableConfig();
    config->m_textEditorConfig->m_syntaxTheme = QStringLiteral("Breeze Dark");
    f.m_editor.setConfig(config);
  }
  QTRY_COMPARE(f.text(), QString(source).replace(QStringLiteral("Apple"), QStringLiteral("Pear")));
  f.m_edit->undo();
  QCOMPARE(f.text(), source);
  QVERIFY(!f.m_editor.document()->isUndoAvailable());
}

void TestAsciiDocEditor::testTableRendererChangeDuringCommit() {
  int oldCalls = 0;
  int newCalls = 0;
  auto config = tableConfig();
  config->m_inplacePreviewSources |= AsciiDocEditorConfig::Image;
  config->m_imageReader = [&](const QString &) {
    ++oldCalls;
    return previewImage();
  };
  Fixture f(config);
  f.show();
  const auto source = QStringLiteral("Before\n\n|===\n| image:leaf.png[] | Qty\n| Apple | 1\n|===");
  f.m_editor.setText(source);
  QTRY_VERIFY(visibleSheet(f) && oldCalls > 0);
  QPointer<VTextEdit> sheet = visibleSheet(f);
  sheet->setFocus();
  sheet->setTextCursor(cellSelection(sheet, 1, 0));
  QTest::keyClicks(sheet, "Pear");
  auto replacement = tableConfig();
  replacement->m_inplacePreviewSources |= AsciiDocEditorConfig::Image;
  replacement->m_imageReader = [&](const QString &) {
    ++newCalls;
    return previewImage();
  };
  f.m_editor.setConfig(replacement);
  const auto retiredCalls = oldCalls;
  QVERIFY(sheet && sheet->hasFocus());
  sheet->setTextCursor(cellSelection(sheet, 1, 1));
  QTest::keyClicks(sheet, "42");
  QTRY_VERIFY(f.m_editor.currentDocument() && newCalls > 0);
  QTRY_COMPARE(f.text(),
               QString(source).replace(QStringLiteral("Apple | 1"), QStringLiteral("Pear | 42")));
  QTRY_VERIFY(f.m_editor.currentDocument() && visibleSheet(f) == sheet);
  QCOMPARE(oldCalls, retiredCalls);
}

void TestAsciiDocEditor::testTableInputModes_data() {
  QTest::addColumn<int>("mode");
  QTest::newRow("normal") << int(InputMode::NormalMode);
  QTest::newRow("vi") << int(InputMode::ViMode);
  QTest::newRow("vscode") << int(InputMode::VscodeMode);
}

void TestAsciiDocEditor::testTableInputModes() {
  QFETCH(int, mode);
  auto config = tableConfig();
  config->m_textEditorConfig->m_inputMode = static_cast<InputMode>(mode);
  Fixture f(config);
  f.show();
  const auto source = QStringLiteral("Before\n\n|===\n| Name | Qty\n| Apple | 1\n|===\n\nAfter");
  f.m_editor.setText(source);
  QTRY_VERIFY(visibleSheet(f));
  auto *sheet = visibleSheet(f);
  sheet->setFocus();
  QTRY_VERIFY(sheet->hasFocus());
  sheet->setTextCursor(tableOf(sheet)->cellAt(1, 0).firstCursorPosition());
  QVERIFY(sheet->getInputMode());
  if (mode == InputMode::ViMode) {
    QVERIFY(!sheet->inputMethodQuery(Qt::ImEnabled).toBool());
    QTest::keyClick(sheet, Qt::Key_I);
  } else if (mode == InputMode::VscodeMode) {
    QTest::keyClick(sheet, Qt::Key_L, Qt::ControlModifier);
    QCOMPARE(sheet->textCursor().selectedText(), QStringLiteral("Apple"));
    sheet->setTextCursor(tableOf(sheet)->cellAt(1, 0).firstCursorPosition());
  }
  QVERIFY(sheet->inputMethodQuery(Qt::ImEnabled).toBool());
  QTest::keyClicks(sheet, "X");
  QCOMPARE(cellSelection(sheet, 1, 0).selectedText(), QStringLiteral("XApple"));
  QTest::keyClick(sheet, Qt::Key_Escape);
  if (mode == InputMode::ViMode) {
    QVERIFY(sheet->hasFocus());
    QVERIFY(!sheet->inputMethodQuery(Qt::ImEnabled).toBool());
    QCOMPARE(cellSelection(sheet, 1, 0).selectedText(), QStringLiteral("XApple"));
    QTest::keyClicks(sheet, "x");
    QCOMPARE(cellSelection(sheet, 1, 0).selectedText(), QStringLiteral("Apple"));
    QTest::keyClick(sheet, Qt::Key_I);
  } else {
    QCOMPARE(cellSelection(sheet, 1, 0).selectedText(), QStringLiteral("Apple"));
    sheet->setFocus();
    sheet->setTextCursor(tableOf(sheet)->cellAt(1, 0).firstCursorPosition());
  }
  QCOMPARE(f.text(), source);
  QTest::keyClicks(sheet, "Y");
  f.m_edit->setFocus();
  QCOMPARE(f.text(), QString(source).replace(QStringLiteral("Apple"), QStringLiteral("YApple")));
  QVERIFY(f.m_edit->hasFocus());
  f.m_edit->undo();
  QCOMPARE(f.text(), source);
}

void TestAsciiDocEditor::testTableIme() {
  Fixture f(tableConfig());
  f.show();
  const auto source = QStringLiteral("Before\n\n|===\n| Name | Qty\n| Apple | 1\n|===");
  f.m_editor.setText(source);
  QTRY_VERIFY(visibleSheet(f));
  auto *sheet = visibleSheet(f);
  sheet->setFocus();
  QTRY_VERIFY(sheet->hasFocus());
  sheet->setTextCursor(tableOf(sheet)->cellAt(1, 0).lastCursorPosition());
  QCOMPARE(sheet->inputMethodQuery(Qt::ImSurroundingText).toString(), QStringLiteral("Apple"));
  QInputMethodEvent composing(QStringLiteral("cha"), {});
  QApplication::sendEvent(sheet, &composing);
  QCOMPARE(sheet->textCursor().block().layout()->preeditAreaText(), QStringLiteral("cha"));
  QCOMPARE(f.text(), source);
  QInputMethodEvent commit;
  commit.setCommitString(QStringLiteral("\u8336"), -5, 5);
  QApplication::sendEvent(sheet, &commit);
  QCOMPARE(cellSelection(sheet, 1, 0).selectedText(), QStringLiteral("\u8336"));
  QCOMPARE(cellSelection(sheet, 1, 1).selectedText(), QStringLiteral("1"));
  f.m_edit->setFocus();
  QCOMPARE(f.text(), QString(source).replace(QStringLiteral("Apple"), QStringLiteral("\u8336")));
  QTRY_VERIFY(f.m_editor.currentDocument() && visibleSheet(f));
  sheet = visibleSheet(f);
  sheet->setFocus();
  sheet->setTextCursor(tableOf(sheet)->cellAt(1, 0).lastCursorPosition());
  QInputMethodEvent pending(QStringLiteral("pending"), {});
  QApplication::sendEvent(sheet, &pending);
  f.m_editor.setReadOnly(true);
  QTRY_VERIFY(visibleSheet(f) && visibleSheet(f)->isReadOnly());
  sheet = visibleSheet(f);
  QVERIFY(sheet->textCursor().block().layout()->preeditAreaText().isEmpty());
  QInputMethodEvent forbidden;
  forbidden.setCommitString(QStringLiteral("Forbidden"));
  QApplication::sendEvent(sheet, &forbidden);
  QCOMPARE(cellSelection(sheet, 1, 0).selectedText(), QStringLiteral("\u8336"));
  QCOMPARE(f.text(), QString(source).replace(QStringLiteral("Apple"), QStringLiteral("\u8336")));
}

void TestAsciiDocEditor::testTableTextInteraction() {
  Fixture f(tableConfig());
  f.show();
  const auto source = QStringLiteral("Before\n\n|===\n| Item | Quantity\n| Notebooks | 3\n|===");
  f.m_editor.setText(source);
  QTRY_VERIFY(visibleSheet(f));
  auto *sheet = visibleSheet(f);
  QTest::mouseClick(sheet->viewport(), Qt::LeftButton, {}, cellPoint(sheet, 1, 0, 4));
  QVERIFY(sheet->hasFocus());
  QVERIFY(!sheet->textCursor().hasSelection());
  const auto pos = sheet->textCursor().position() - tableOf(sheet)->cellAt(1, 0).firstPosition();
  auto expected = cellSelection(sheet, 1, 0).selectedText();
  QVERIFY(pos > 0 && pos < expected.size());
  expected.insert(pos, QStringLiteral("123"));
  QTest::keyClicks(sheet, "123");
  QCOMPARE(cellSelection(sheet, 1, 0).selectedText(), expected);
  QTest::keyClick(sheet, Qt::Key_Return);
  QTRY_COMPARE(f.text(), QString(source).replace(QStringLiteral("Notebooks"), expected));
  f.m_edit->undo();
  QCOMPARE(f.text(), source);

  QTRY_VERIFY(f.m_editor.currentDocument() && visibleSheet(f));
  sheet = visibleSheet(f);
  QTest::mouseClick(sheet->viewport(), Qt::LeftButton, {}, cellPoint(sheet, 1, 1));
  QVERIFY(sheet->hasFocus());
  QTest::keyClicks(sheet, "4");
  QTest::keyClick(sheet, Qt::Key_Escape);
  QCOMPARE(cellSelection(sheet, 1, 1).selectedText(), QStringLiteral("3"));
  QCOMPARE(f.text(), source);
}

void TestAsciiDocEditor::testTableTextSelection_data() {
  QTest::addColumn<bool>("writable");
  QTest::newRow("writable") << true;
  QTest::newRow("read-only") << false;
}

void TestAsciiDocEditor::testTableTextSelection() {
  QFETCH(bool, writable);
  Fixture f(tableConfig());
  f.show();
  f.m_editor.setReadOnly(!writable);
  const auto source = QStringLiteral("|===\n| One | Two\n| Three | Notebooks\n|===");
  f.m_editor.setText(source);
  QTRY_VERIFY(visibleSheet(f));
  QPointer<VTextEdit> sheet = visibleSheet(f);
  auto *viewport = sheet->viewport();
  const auto start = cellPoint(sheet, 1, 1);
  const auto end = cellPoint(sheet, 1, 1, 4);
  QTest::mousePress(viewport, Qt::LeftButton, {}, start);
  QMouseEvent move(QEvent::MouseMove, end, viewport->mapToGlobal(end), Qt::NoButton, Qt::LeftButton,
                   Qt::NoModifier);
  QApplication::sendEvent(viewport, &move);
  QTest::mouseRelease(viewport, Qt::LeftButton, {}, end);
  QVERIFY(sheet->hasFocus());
  QCOMPARE(sheet->isReadOnly(), !writable);
  const auto selected = sheet->textCursor().selectedText();
  QCOMPARE(selected, QStringLiteral("Note"));
  withTableMenu(sheet, start, [](QMenu *p_popup, QMenu *p_menu) {
    QVERIFY(p_menu->findChild<QAction *>(QStringLiteral("CopyAsAsciiDoc")));
    auto *copy = p_popup->findChild<QAction *>(QStringLiteral("edit-copy"));
    QVERIFY(copy && copy->isEnabled() && p_popup->actions().contains(copy));
  });
  QVERIFY(sheet);
  QCOMPARE(sheet->textCursor().selectedText(), selected);
  QTest::keyClicks(sheet, "X");
  if (writable) {
    const auto text = QStringLiteral("X") + QStringLiteral("Notebooks").mid(selected.size());
    QCOMPARE(cellSelection(sheet, 1, 1).selectedText(), text);
    withTableMenu(sheet, QPoint(-1, -1), [](QMenu *, QMenu *p_menu) {
      verifyDisabled(p_menu, "DeleteTable");
      verifyDisabled(p_menu, "InsertRowAbove");
    });
    QVERIFY(sheet);
    QCOMPARE(cellSelection(sheet, 1, 1).selectedText(), text);
    f.m_edit->setFocus();
    QTRY_COMPARE(f.text(), QString(source).replace(QStringLiteral("Notebooks"), text));
  } else {
    QCOMPARE(cellSelection(sheet, 1, 1).selectedText(), QStringLiteral("Notebooks"));
    QTest::keyClick(sheet, Qt::Key_Escape);
    QTRY_VERIFY(f.m_edit->hasFocus());
    QCOMPARE(f.text(), source);
  }
}

void TestAsciiDocEditor::testTableMenuEdits_data() {
  QTest::addColumn<int>("row");
  QTest::addColumn<int>("column");
  QTest::addColumn<QString>("name");
  QTest::addColumn<QString>("expected");
  QTest::newRow("above") << 1 << 1 << QStringLiteral("InsertRowAbove")
                         << QStringLiteral("| Name | Value\n\n| | \n| Apple | 10\n| Plum | 2+");
  QTest::newRow("below") << 1 << 1 << QStringLiteral("InsertRowBelow")
                         << QStringLiteral("| Name | Value\n\n| Apple | 10\n| | \n| Plum | 2+");
  QTest::newRow("move row down") << 1 << 1 << QStringLiteral("MoveRowDown")
                                 << QStringLiteral("| Name | Value\n\n| Plum | 2+\n| Apple | 10");
  QTest::newRow("move row up") << 2 << 1 << QStringLiteral("MoveRowUp")
                               << QStringLiteral("| Name | Value\n\n| Plum | 2+\n| Apple | 10");
  QTest::newRow("delete row") << 1 << 1 << QStringLiteral("DeleteRow")
                              << QStringLiteral("| Name | Value\n\n| Plum | 2+");
  QTest::newRow("left") << 1 << 1 << QStringLiteral("InsertColumnLeft")
                        << QStringLiteral("| Name | | Value\n\n| Apple | | 10\n| Plum | | 2+");
  QTest::newRow("right") << 1 << 1 << QStringLiteral("InsertColumnRight")
                         << QStringLiteral("| Name | Value | \n\n| Apple | 10 | \n| Plum | 2+ | ");
  QTest::newRow("move col left") << 1 << 1 << QStringLiteral("MoveColumnLeft")
                                 << QStringLiteral(
                                        "| Value | Name \n\n| 10 | Apple \n| 2+ | Plum ");
  QTest::newRow("move col right") << 1 << 0 << QStringLiteral("MoveColumnRight")
                                  << QStringLiteral(
                                         "| Value | Name \n\n| 10 | Apple \n| 2+ | Plum ");
  QTest::newRow("delete column") << 1 << 1 << QStringLiteral("DeleteColumn")
                                 << QStringLiteral("| Name \n\n| Apple \n| Plum ");
  QTest::newRow("clear") << 1 << 1 << QString()
                         << QStringLiteral("| Name | Value\n\n| Apple | \n| Plum | 2+");
  QTest::newRow("delete table") << 1 << 1 << QStringLiteral("DeleteTable") << QString();
}

void TestAsciiDocEditor::testTableMenuEdits() {
  QFETCH(int, row);
  QFETCH(int, column);
  QFETCH(QString, name);
  QFETCH(QString, expected);
  Fixture f(tableConfig());
  f.show();
  const auto source = QStringLiteral("Before\n\n|===\n| Name | Value\n\n| Apple | 10\n| Plum | 2+\n"
                                     "|===\n\nAfter");
  f.m_editor.setText(source);
  QTRY_VERIFY(visibleSheet(f));
  auto *sheet = visibleSheet(f);
  sheet->setFocus();
  sheet->setTextCursor(tableOf(sheet)->cellAt(0, 0).firstCursorPosition());
  if (name.isNull()) {
    sheet->setTextCursor(cellSelection(sheet, row, column));
    QTest::keyClick(sheet, Qt::Key_Delete);
  } else {
    tableAction(sheet, cellPoint(sheet, row, column), name);
  }
  f.m_edit->setFocus();
  const auto result = expected.isNull() ? QStringLiteral("Before\n\n\nAfter")
                                        : QStringLiteral("Before\n\n|===\n") + expected +
                                              QStringLiteral("\n|===\n\nAfter");
  QTRY_COMPARE(f.text(), result);
  QTRY_VERIFY(f.m_editor.currentDocument());
  if (!expected.isNull()) {
    QTRY_VERIFY(visibleSheet(f));
    QVERIFY(!visibleSheet(f)->isReadOnly());
    QCOMPARE(tableOf(visibleSheet(f))->columns(), expected.left(expected.indexOf('\n')).count('|'));
  }
  f.m_edit->undo();
  QCOMPARE(f.text(), source);
}

void TestAsciiDocEditor::testTableMenuGuards() {
  Fixture f(tableConfig());
  f.show();
  const auto source = QStringLiteral("|===\n| Header\n\n| Value\n|===");
  f.m_editor.setText(source);
  QTRY_VERIFY(visibleSheet(f));
  auto *sheet = visibleSheet(f);
  sheet->setFocus();
  withTableMenu(sheet, cellPoint(sheet, 0, 0), [](QMenu *, QMenu *p_menu) {
    verifyDisabled(p_menu, "InsertRowAbove");
    verifyDisabled(p_menu, "MoveRowUp");
    verifyDisabled(p_menu, "MoveRowDown");
    verifyDisabled(p_menu, "MoveColumnLeft");
    verifyDisabled(p_menu, "MoveColumnRight");
    verifyDisabled(p_menu, "DeleteRow");
    verifyDisabled(p_menu, "DeleteColumn");
  });
  sheet->setTextCursor(tableOf(sheet)->cellAt(1, 0).firstCursorPosition());
  withTableMenu(sheet, QPoint(-1, -1), [&](QMenu *, QMenu *p_menu) {
    verifyDisabled(p_menu, "MoveRowUp");
    verifyDisabled(p_menu, "MoveRowDown");
    verifyDisabled(p_menu, "DeleteRow");
    QPointer<QAction> insert = p_menu->findChild<QAction *>(QStringLiteral("InsertRowBelow"));
    QVERIFY(insert && insert->isEnabled());
    f.m_editor.setReadOnly(true);
    if (insert) {
      insert->trigger();
    }
  });
  QCOMPARE(f.text(), source);
  QTRY_VERIFY(visibleSheet(f) && visibleSheet(f)->isReadOnly());
  QCOMPARE(tableOf(visibleSheet(f))->rows(), 2);
  f.m_editor.setReadOnly(false);
  QTRY_VERIFY(visibleSheet(f) && !visibleSheet(f)->isReadOnly());
  const auto decorated = QStringLiteral("[cols=\"1\"]\n\n") + source;
  sheet = visibleSheet(f);
  withTableMenu(sheet, cellPoint(sheet, 1, 0), [&](QMenu *, QMenu *p_menu) {
    QPointer<QAction> remove = p_menu->findChild<QAction *>(QStringLiteral("DeleteTable"));
    QVERIFY(remove && remove->isEnabled());
    f.m_editor.setText(decorated);
    if (remove) {
      remove->trigger();
    }
  });
  QCOMPARE(f.text(), decorated);
  QTRY_VERIFY(f.m_editor.currentDocument() && visibleSheet(f));
  sheet = visibleSheet(f);
  withTableMenu(sheet, cellPoint(sheet, 1, 0), [](QMenu *, QMenu *p_menu) {
    verifyDisabled(p_menu, "InsertColumnRight");
    verifyDisabled(p_menu, "AlignmentCenter");
    verifyDisabled(p_menu, "DeleteTable");
  });
}

void TestAsciiDocEditor::testTableMoveRowAndColumn() {
  // 1. Column move preserves [cols=...] specs and alignments.
  {
    Fixture f(tableConfig());
    f.show();
    const auto source = QStringLiteral("[cols=\"<1,>2\"]\n|===\n| Left | Right\n\n| A | B\n|===");
    f.m_editor.setText(source);
    QTRY_VERIFY(visibleSheet(f));
    auto *sheet = visibleSheet(f);
    sheet->setFocus();
    tableAction(sheet, cellPoint(sheet, 1, 0), QStringLiteral("MoveColumnRight"));
    f.m_edit->setFocus();
    QTRY_COMPARE(f.text(),
                 QStringLiteral("[cols=\">2,<1\"]\n|===\n| Right | Left \n\n| B | A \n|==="));
    f.m_edit->undo();
    QCOMPARE(f.text(), source);
  }

  // 2. Headerless table allows moving row 0 down and row 1 up.
  {
    Fixture f(tableConfig());
    f.show();
    const auto source = QStringLiteral("|===\n| First | 1\n| Second | 2\n|===");
    f.m_editor.setText(source);
    QTRY_VERIFY(visibleSheet(f));
    auto *sheet = visibleSheet(f);
    sheet->setFocus();
    withTableMenu(sheet, cellPoint(sheet, 0, 0), [](QMenu *, QMenu *p_menu) {
      verifyDisabled(p_menu, "MoveRowUp");
      auto *down = p_menu->findChild<QAction *>(QStringLiteral("MoveRowDown"));
      QVERIFY(down && down->isEnabled());
    });
    tableAction(sheet, cellPoint(sheet, 0, 0), QStringLiteral("MoveRowDown"));
    f.m_edit->setFocus();
    QTRY_COMPARE(f.text(), QStringLiteral("|===\n| Second | 2\n| First | 1\n|==="));
    f.m_edit->undo();
    QCOMPARE(f.text(), source);
  }

  // 3. Spans: horizontal colspan blocks column move but allows row move;
  // vertical rowspan blocks row move but allows column move.
  {
    Fixture f(tableConfig());
    f.show();
    const auto source = QStringLiteral("|===\n| H1 | H2 | H3\n\n2+| AB | C\n| D 2+| EF\n|===");
    f.m_editor.setText(source);
    QTRY_VERIFY(visibleSheet(f));
    auto *sheet = visibleSheet(f);
    sheet->setFocus();
    withTableMenu(sheet, cellPoint(sheet, 1, 0), [](QMenu *, QMenu *p_menu) {
      verifyDisabled(p_menu, "MoveColumnRight");
      auto *down = p_menu->findChild<QAction *>(QStringLiteral("MoveRowDown"));
      QVERIFY(down && down->isEnabled());
    });
    tableAction(sheet, cellPoint(sheet, 1, 0), QStringLiteral("MoveRowDown"));
    f.m_edit->setFocus();
    QTRY_COMPARE(f.text(), QStringLiteral("|===\n| H1 | H2 | H3\n\n| D 2+| EF\n2+| AB | C\n|==="));
    f.m_edit->undo();
    QCOMPARE(f.text(), source);
  }
}

void TestAsciiDocEditor::testTableCopyCutPasteRowsAndColumns() {
  // 1. Cut & paste column preserves [cols=...] spec and alignment, and supports undo.
  {
    QGuiApplication::clipboard()->clear();
    Fixture f(tableConfig());
    f.show();
    const auto source = QStringLiteral("[cols=\"<1,>2\"]\n|===\n| Left | Right\n\n| A | B\n|===");
    f.m_editor.setText(source);
    QTRY_VERIFY(visibleSheet(f));
    auto *sheet = visibleSheet(f);
    sheet->setFocus();

    tableAction(sheet, cellPoint(sheet, 1, 1), QStringLiteral("CutColumns"));
    f.m_edit->setFocus();
    QTRY_COMPARE(f.text(), QStringLiteral("[cols=\"<1\"]\n|===\n| Left \n\n| A \n|==="));

    QTRY_VERIFY(visibleSheet(f));
    sheet = visibleSheet(f);
    sheet->setFocus();
    tableAction(sheet, cellPoint(sheet, 1, 0), QStringLiteral("PasteColumnsLeft"));
    f.m_edit->setFocus();
    QTRY_COMPARE(f.text(),
                 QStringLiteral("[cols=\">2,<1\"]\n|===\n| Right | Left \n\n| B | A \n|==="));

    f.m_edit->undo();
    QCOMPARE(f.text(), QStringLiteral("[cols=\"<1\"]\n|===\n| Left \n\n| A \n|==="));
    f.m_edit->undo();
    QCOMPARE(f.text(), source);
  }

  // 2. Multi-row copy/cut/paste + protected header & minimum body row guards.
  {
    QGuiApplication::clipboard()->clear();
    Fixture f(tableConfig());
    f.show();
    const auto source =
        QStringLiteral("|===\n| H1 | H2\n\n| R1A | R1B\n| R2A | R2B\n| R3A | R3B\n|===");
    f.m_editor.setText(source);
    QTRY_VERIFY(visibleSheet(f));
    auto *sheet = visibleSheet(f);
    sheet->setFocus();

    // Header row 0 can be copied, cannot be cut.
    withTableMenu(sheet, cellPoint(sheet, 0, 0), [](QMenu *, QMenu *p_menu) {
      auto *copy = p_menu->findChild<QAction *>(QStringLiteral("CopyRows"));
      QVERIFY(copy && copy->isEnabled());
      verifyDisabled(p_menu, "CutRows");
    });

    // Copy row 1 and paste below row 3.
    tableAction(sheet, cellPoint(sheet, 1, 0), QStringLiteral("CopyRows"));
    tableAction(sheet, cellPoint(sheet, 3, 0), QStringLiteral("PasteRowsBelow"));
    f.m_edit->setFocus();
    QTRY_COMPARE(
        f.text(),
        QStringLiteral(
            "|===\n| H1 | H2\n\n| R1A | R1B\n| R2A | R2B\n| R3A | R3B\n| R1A | R1B\n|==="));
  }

  // 3. AsciiDoc-incompatible Markdown clipboard payload (cell containing '|') is atomically
  //    refused without mutating the grid or source.
  {
    QGuiApplication::clipboard()->clear();
    Fixture f(tableConfig());
    f.show();
    const auto source = QStringLiteral("|===\n| H1 | H2\n\n| A | B\n|===");
    f.m_editor.setText(source);
    QTRY_VERIFY(visibleSheet(f));
    auto *sheet = visibleSheet(f);
    sheet->setFocus();

    auto *badAdocMime = new QMimeData();
    badAdocMime->setData(
        QStringLiteral("application/x-vtextedit-tablepreview-rows"),
        QByteArray("{\"version\":1,\"kind\":\"rows\",\"sourceKind\":\"markdown\","
                   "\"rows\":1,\"cols\":2,\"cells\":[[\"x|y\",\"z\"]],\"spans\":[[[1,1],[1,1]]]}"));
    QGuiApplication::clipboard()->setMimeData(badAdocMime);

    withTableMenu(sheet, cellPoint(sheet, 1, 0), [](QMenu *, QMenu *p_menu) {
      verifyDisabled(p_menu, "PasteRowsAbove");
      verifyDisabled(p_menu, "PasteRowsBelow");
    });
    QCOMPARE(f.text(), source);
  }

  // 4. Cross-table column paste preserves unaligned [cols="1,3e"] spec in an unannotated table.
  {
    QGuiApplication::clipboard()->clear();
    Fixture srcF(tableConfig());
    srcF.show();
    srcF.m_editor.setText(QStringLiteral("[cols=\"1,3e\"]\n|===\n| H1 | H2\n\n| A | B\n|==="));
    QTRY_VERIFY(visibleSheet(srcF));
    auto *srcSheet = visibleSheet(srcF);
    srcSheet->setFocus();
    tableAction(srcSheet, cellPoint(srcSheet, 1, 1), QStringLiteral("CopyColumns"));

    Fixture dstF(tableConfig());
    dstF.show();
    dstF.m_editor.setText(QStringLiteral("|===\n| X1 | X2\n\n| P | Q\n|==="));
    QTRY_VERIFY(visibleSheet(dstF));
    auto *dstSheet = visibleSheet(dstF);
    dstSheet->setFocus();
    tableAction(dstSheet, cellPoint(dstSheet, 1, 1), QStringLiteral("PasteColumnsRight"));
    dstF.m_edit->setFocus();
    QTRY_COMPARE(dstF.text(),
                 QStringLiteral("[cols=\"1,1,3e\"]\n|===\n| X1 | X2 | H2\n\n| P | Q | B\n|==="));
  }
}

void TestAsciiDocEditor::testTableResize() {
  auto runResizeDialog = [](VTextEdit *p_sheet, const QPoint &p_pos,
                            std::function<void(QDialog *)> p_onDialog) {
    withTableMenu(p_sheet, p_pos, [&](QMenu *, QMenu *p_menu) {
      auto *action = p_menu->findChild<QAction *>(QStringLiteral("ResizeTable"));
      QVERIFY(action && action->isEnabled());
      QTimer::singleShot(0, p_sheet, [p_sheet, onDialog = std::move(p_onDialog)]() {
        QPointer<QDialog> modal = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        const auto ensureClosed = qScopeGuard([modal]() {
          if (modal && modal->isVisible()) {
            modal->reject();
          }
        });
        QVERIFY(modal);
        QCOMPARE(modal->objectName(), QStringLiteral("TablePreviewResizeDialog"));
        QCOMPARE(modal->parent(), p_sheet);
        onDialog(modal.data());
        QVERIFY(!modal || !modal->isVisible());
      });
      action->trigger();
    });
  };

  // 1. Grow and shrink an AsciiDoc table with [cols=...], verify source commit & single undo.
  {
    Fixture f(tableConfig());
    f.show();
    const auto source =
        QStringLiteral("[cols=\"<1,>2\"]\n|===\n| Left | Right\n\n| A | B\n| C | D\n|===");
    f.m_editor.setText(source);
    QTRY_VERIFY(visibleSheet(f));
    auto *sheet = visibleSheet(f);
    sheet->setFocus();

    runResizeDialog(sheet, cellPoint(sheet, 1, 0), [](QDialog *p_dlg) {
      auto *rowSpin = p_dlg->findChild<QSpinBox *>(QStringLiteral("RowCountSpinBox"));
      auto *colSpin = p_dlg->findChild<QSpinBox *>(QStringLiteral("ColumnCountSpinBox"));
      QVERIFY(rowSpin && colSpin);
      QCOMPARE(rowSpin->minimum(), 2); // 1 header + at least 1 body row
      QCOMPARE(rowSpin->value(), 3);
      QCOMPARE(colSpin->value(), 2);
      rowSpin->setValue(4);
      colSpin->setValue(3);
      p_dlg->accept();
    });
    f.m_edit->setFocus();
    QTRY_COMPARE(f.text(), QStringLiteral("[cols=\"<1,>2,1\"]\n|===\n| Left | Right | \n\n"
                                          "| A | B | \n| C | D | \n| | | \n|==="));
    f.m_edit->undo();
    QCOMPARE(f.text(), source);

    // Shrink to 2x1.
    QTRY_VERIFY(f.m_editor.currentDocument());
    QTRY_VERIFY(visibleSheet(f) && !visibleSheet(f)->isReadOnly() &&
                tableOf(visibleSheet(f))->rows() == 3 && tableOf(visibleSheet(f))->columns() == 2);
    sheet = visibleSheet(f);
    sheet->setFocus();
    sheet->setTextCursor(tableOf(sheet)->cellAt(1, 0).firstCursorPosition());
    runResizeDialog(sheet, QPoint(-1, -1), [](QDialog *p_dlg) {
      auto *rowSpin = p_dlg->findChild<QSpinBox *>(QStringLiteral("RowCountSpinBox"));
      auto *colSpin = p_dlg->findChild<QSpinBox *>(QStringLiteral("ColumnCountSpinBox"));
      QVERIFY(rowSpin && colSpin);
      rowSpin->setValue(2);
      colSpin->setValue(1);
      p_dlg->accept();
    });
    f.m_edit->setFocus();
    QTRY_COMPARE(f.text(), QStringLiteral("[cols=\"<1\"]\n|===\n| Left \n\n| A \n|==="));
    f.m_edit->undo();
    QCOMPARE(f.text(), source);
  }

  // 2. Header-only AsciiDoc table preserves its current row count as minimum.
  {
    Fixture f(tableConfig());
    f.show();
    const auto source = QStringLiteral("[%header]\n|===\n| H1 | H2\n|===");
    f.m_editor.setText(source);
    QTRY_VERIFY(visibleSheet(f));
    auto *sheet = visibleSheet(f);
    sheet->setFocus();

    runResizeDialog(sheet, cellPoint(sheet, 0, 0), [](QDialog *p_dlg) {
      auto *rowSpin = p_dlg->findChild<QSpinBox *>(QStringLiteral("RowCountSpinBox"));
      QVERIFY(rowSpin);
      QCOMPARE(rowSpin->minimum(), 1);
      QCOMPARE(rowSpin->value(), 1);
      p_dlg->accept();
    });
    f.m_edit->setFocus();
    QCOMPARE(f.text(), source);
  }
  // 3. Pending IME composition disables ResizeTable.
  {
    Fixture f(tableConfig());
    f.show();
    const auto source = QStringLiteral("|===\n| H1 | H2\n\n| A | B\n|===");
    f.m_editor.setText(source);
    QTRY_VERIFY(visibleSheet(f));
    auto *sheet = visibleSheet(f);
    sheet->setFocus();
    QTRY_VERIFY(sheet->hasFocus());
    sheet->setTextCursor(tableOf(sheet)->cellAt(1, 0).lastCursorPosition());
    const QPoint cellPos = cellPoint(sheet, 1, 0);
    QInputMethodEvent preedit(QStringLiteral("nihao"), {});
    QApplication::sendEvent(sheet, &preedit);
    QCOMPARE(sheet->textCursor().block().layout()->preeditAreaText(), QStringLiteral("nihao"));
    withTableMenu(sheet, cellPos,
                  [](QMenu *, QMenu *p_menu) { verifyDisabled(p_menu, "ResizeTable"); });
  }
  // 4. Styled rectangular span in AsciiDoc clipped to smaller span, then to 1x1, with undo.
  {
    Fixture f(tableConfig());
    f.show();
    const auto source = QStringLiteral("|===\n| H1 | H2 | H3\n\n2.2+e| Box | R1\n| R2\n|===");
    f.m_editor.setText(source);
    QTRY_VERIFY(visibleSheet(f));
    auto *sheet = visibleSheet(f);
    sheet->setFocus();
    QCOMPARE(tableOf(sheet)->cellAt(1, 0).columnSpan(), 2);
    QCOMPARE(tableOf(sheet)->cellAt(1, 0).rowSpan(), 2);

    // Clip 3x3 to 3x2: 2.2+e| Box stays 2.2+e| Box (fully covering row 2).
    runResizeDialog(sheet, cellPoint(sheet, 1, 0), [](QDialog *p_dlg) {
      auto *rowSpin = p_dlg->findChild<QSpinBox *>(QStringLiteral("RowCountSpinBox"));
      auto *colSpin = p_dlg->findChild<QSpinBox *>(QStringLiteral("ColumnCountSpinBox"));
      QVERIFY(rowSpin && colSpin);
      rowSpin->setValue(3);
      colSpin->setValue(2);
      p_dlg->accept();
    });
    f.m_edit->setFocus();
    const auto clipped = QStringLiteral("|===\n| H1 | H2 \n\n2.2+e| Box \n|===");
    QTRY_COMPARE(f.text(), clipped);
    QTRY_VERIFY(f.m_editor.currentDocument() && visibleSheet(f) &&
                tableOf(visibleSheet(f))->rows() == 3 && tableOf(visibleSheet(f))->columns() == 2);
    QCOMPARE(tableOf(visibleSheet(f))->cellAt(1, 0).columnSpan(), 2);
    QCOMPARE(tableOf(visibleSheet(f))->cellAt(1, 0).rowSpan(), 2);

    // Clip 3x2 to 2x1: 2.2+e| Box collapses to 1x1 keeping style 'e'.
    sheet = visibleSheet(f);
    sheet->setFocus();
    sheet->setTextCursor(tableOf(sheet)->cellAt(1, 0).firstCursorPosition());
    runResizeDialog(sheet, QPoint(-1, -1), [](QDialog *p_dlg) {
      auto *rowSpin = p_dlg->findChild<QSpinBox *>(QStringLiteral("RowCountSpinBox"));
      auto *colSpin = p_dlg->findChild<QSpinBox *>(QStringLiteral("ColumnCountSpinBox"));
      QVERIFY(rowSpin && colSpin);
      rowSpin->setValue(2);
      colSpin->setValue(1);
      p_dlg->accept();
    });
    f.m_edit->setFocus();
    QTRY_COMPARE(f.text(), QStringLiteral("|===\n| H1 \n\ne| Box \n|==="));
    QTRY_VERIFY(f.m_editor.currentDocument() && visibleSheet(f) &&
                tableOf(visibleSheet(f))->rows() == 2 && tableOf(visibleSheet(f))->columns() == 1);
    QCOMPARE(tableOf(visibleSheet(f))->cellAt(1, 0).columnSpan(), 1);
    QCOMPARE(tableOf(visibleSheet(f))->cellAt(1, 0).rowSpan(), 1);
    f.m_edit->undo();
    QCOMPARE(f.text(), clipped);
    f.m_edit->undo();
    QCOMPARE(f.text(), source);
  }
}

void TestAsciiDocEditor::testTallTableTypingDoesNotScrollToFirstBlock() {
  const auto runCase = [](bool p_caretInEditedCell) {
    auto config = tableConfig();
    config->m_autoFoldPreviewedBlocks = !p_caretInEditedCell;
    Fixture f(config);
    f.m_editor.resize(600, 300);
    f.show();
    QVERIFY(QTest::qWaitForWindowExposed(&f.m_editor));

    QString source = QStringLiteral("Intro\n\n|===\n| Col1 | Col2\n\n");
    for (int i = 0; i < 60; ++i) {
      source += QStringLiteral("| Row %1 | Val %1\n").arg(i);
    }
    source += QStringLiteral("|===\n\nAfter");
    f.m_editor.setText(source);
    auto *vbar = f.m_edit->verticalScrollBar();
    QTRY_VERIFY(f.m_editor.currentDocument());
    QTRY_VERIFY(vbar->maximum() > 400);
    if (p_caretInEditedCell) {
      // When unfolded, the preview sits below the 60 source lines, so scroll it into view first.
      vbar->setValue(vbar->maximum());
      QCoreApplication::processEvents();
    }
    QTRY_VERIFY(visibleSheet(f));
    auto *sheet = visibleSheet(f);

    // Place the underlying source caret either on the table header or inside
    // the exact lower-row cell text that will be replaced.
    QTextCursor srcCursor(f.m_editor.document());
    const int targetPos = p_caretInEditedCell ? source.indexOf(QStringLiteral("Val 39"))
                                              : source.indexOf(QStringLiteral("|==="));
    QVERIFY(targetPos >= 0);
    srcCursor.setPosition(targetPos);
    f.m_edit->setTextCursor(srcCursor);

    // Scroll deep into the tall table so the source caret is off-screen above.
    const int scrolled = qMin(vbar->maximum(), vbar->value() + 600);
    vbar->setValue(scrolled);
    QCoreApplication::processEvents();
    QCOMPARE(vbar->value(), scrolled);

    // Focus the sheet and replace the whole cell at row 40 (Val 39) so the
    // trimmed replacement crosses srcCursor when p_caretInEditedCell is true.
    sheet->setFocus();
    QTRY_VERIFY(sheet->hasFocus());
    sheet->setTextCursor(cellSelection(sheet, 40, 1));
    QTest::keyClicks(sheet, QStringLiteral("Replaced"));
    QTRY_VERIFY(f.text().contains(QStringLiteral("| Row 39 | Replaced\n")));
    QCOMPARE(vbar->value(), scrolled);
    QTRY_VERIFY(f.m_editor.currentDocument());
    QCOMPARE(vbar->value(), scrolled);
  };

  runCase(false);
  runCase(true);
}

void TestAsciiDocEditor::testTableMenuCopy() {
  auto config = makeConfig();
  config->m_inplacePreviewSources = AsciiDocEditorConfig::Table;
  Fixture f(config);
  f.show();
  f.m_editor.setReadOnly(true);
  const auto table = QStringLiteral("|===\n| Header\n\n| <example> & text\n|===");
  f.m_editor.setText(QStringLiteral("Before\n\n") + table);
  QTRY_VERIFY(visibleSheet(f));
  auto *sheet = visibleSheet(f);
  sheet->setFocus();
  sheet->setTextCursor(tableOf(sheet)->cellAt(1, 0).firstCursorPosition());
  auto *clipboard = QApplication::clipboard();
  auto *saved = new QMimeData();
  if (const auto *data = clipboard->mimeData()) {
    for (const auto &format : data->formats()) {
      saved->setData(format, data->data(format));
    }
  }
  const auto restore = qScopeGuard([&]() { clipboard->setMimeData(saved); });
  withTableMenu(sheet, QPoint(-1, -1), [&](QMenu *, QMenu *p_menu) {
    for (auto *action : p_menu->findChildren<QAction *>()) {
      if (!action->isSeparator() && !action->menu() &&
          !action->objectName().startsWith(QStringLiteral("Copy"))) {
        QVERIFY2(!action->isEnabled(), qPrintable(action->objectName()));
      }
    }
    const auto copy = [p_menu](const char *p_name) {
      auto *action = p_menu->findChild<QAction *>(QString::fromLatin1(p_name));
      if (!action || !action->isEnabled()) {
        return false;
      }
      action->trigger();
      return true;
    };
    QVERIFY(!p_menu->findChild<QAction *>(QStringLiteral("CopyCell")));
    QVERIFY(copy("CopyAsAsciiDoc"));
    QCOMPARE(clipboard->text(), table);
    QVERIFY(copy("CopyAsHtml"));
    QVERIFY(clipboard->mimeData()->hasHtml());
    QVERIFY(clipboard->mimeData()->html().contains(QStringLiteral("<th>Header</th>")));
    QVERIFY(clipboard->text().contains(QStringLiteral("<td>&lt;example&gt; &amp; text</td>")));
  });
}

void TestAsciiDocEditor::testTableNestedGuards() {
  Fixture f(tableConfig());
  f.show();
  const auto source =
      QStringLiteral("Before\n\n====\n\n|===\n| Name | Qty\n| Apple | 1\n|===\n\n====\n\nAfter");
  f.m_editor.setText(source);
  QTRY_VERIFY(visibleSheet(f));
  auto *sheet = visibleSheet(f);
  sheet->setFocus();
  withTableMenu(sheet, cellPoint(sheet, 1, 0), [](QMenu *, QMenu *p_menu) {
    verifyDisabled(p_menu, "DeleteRow");
    verifyDisabled(p_menu, "InsertColumnLeft");
    verifyDisabled(p_menu, "AlignmentRight");
    verifyDisabled(p_menu, "DeleteTable");
  });
  sheet->setTextCursor(cellSelection(sheet, 1, 0));
  QTest::keyClicks(sheet, "Pear");
  f.m_edit->setFocus();
  QTRY_COMPARE(f.text(), QString(source).replace(QStringLiteral("Apple"), QStringLiteral("Pear")));
  f.m_edit->undo();
  QCOMPARE(f.text(), source);
}

void TestAsciiDocEditor::testTableHeaderless() {
  Fixture f(tableConfig());
  f.show();
  const auto source = QStringLiteral("Before\n\n|===\n| First | 1\n| Second | 2\n|===\n\nAfter");
  f.m_editor.setText(source);
  QTRY_VERIFY(visibleSheet(f));
  auto *sheet = visibleSheet(f);
  sheet->setFocus();
  const auto first = tableOf(sheet)->cellAt(0, 0).firstCursorPosition();
  QVERIFY(first.charFormat().fontWeight() < QFont::Bold);
  tableAction(sheet, cellPoint(sheet, 0, 0), QStringLiteral("InsertRowAbove"));
  f.m_edit->setFocus();
  QTRY_COMPARE(f.text(),
               QString(source).replace(QStringLiteral("| First"), QStringLiteral("| | \n| First")));
  QTRY_VERIFY(f.m_editor.currentDocument() && visibleSheet(f));
  const auto doc = f.m_editor.currentDocument();
  const auto *block = tableBlock(doc);
  QVERIFY(block);
  QCOMPARE(block->m_headerRows, 0);
  QCOMPARE(block->m_rows.size(), 3);
  f.m_edit->undo();
  QCOMPARE(f.text(), source);
}

void TestAsciiDocEditor::testTableHeaderThemeStyle() {
  const auto makeTheme = [](const QString &p_bg, const QString &p_fg) {
    return Theme::createThemeFromContent(QStringLiteral(R"({
      "metadata": {"type": "vtextedit"},
      "editor-styles": {
        "TableHeader": {
          "background-color": "%1",
          "text-color": "%2",
          "bold": true
        }
      }
    })")
                                             .arg(p_bg, p_fg));
  };
  auto config = tableConfig();
  config->m_textEditorConfig->m_theme =
      makeTheme(QStringLiteral("#e8f0fe"), QStringLiteral("#1a3b5d"));
  Fixture f(config);
  f.show();
  const auto source = QStringLiteral("|===\n| Name | Role\n\n| Alice | Admin\n|===\n");
  f.m_editor.setText(source);
  QTRY_VERIFY(visibleSheet(f));
  auto *sheet = visibleSheet(f);
  auto *table = tableOf(sheet);
  QVERIFY(table);
  QCOMPARE(table->cellAt(0, 0).format().background().color(), QColor("#e8f0fe"));
  QCOMPARE(table->cellAt(0, 1).format().background().color(), QColor("#e8f0fe"));
  QCOMPARE(table->cellAt(1, 0).format().background().style(), Qt::NoBrush);
  const auto headerFrag = table->cellAt(0, 0).firstCursorPosition().block().begin().fragment();
  QCOMPARE(headerFrag.charFormat().foreground().color(), QColor("#1a3b5d"));
  QCOMPARE(headerFrag.charFormat().fontWeight(), int(QFont::Bold));

  // Live theme switch updates the existing table sheet.
  auto next = tableConfig();
  next->m_textEditorConfig->m_theme =
      makeTheme(QStringLiteral("#ddeedd"), QStringLiteral("#224422"));
  f.m_editor.setConfig(next);
  QTRY_VERIFY(visibleSheet(f));
  sheet = visibleSheet(f);
  table = tableOf(sheet);
  QVERIFY(table);
  QTRY_COMPARE(table->cellAt(0, 0).format().background().color(), QColor("#ddeedd"));
  QCOMPARE(table->cellAt(1, 0).format().background().style(), Qt::NoBrush);
  QCOMPARE(table->cellAt(0, 0)
               .firstCursorPosition()
               .block()
               .begin()
               .fragment()
               .charFormat()
               .foreground()
               .color(),
           QColor("#224422"));

  // Headerless table must not receive header background.
  f.m_editor.setText(
      QStringLiteral("[%noheader]\n|===\n| First | Second\n| Third | Fourth\n|===\n"));
  QTRY_VERIFY(visibleSheet(f) && tableOf(visibleSheet(f)) &&
              cellSelection(visibleSheet(f), 0, 0).selectedText() == QStringLiteral("First"));
  table = tableOf(visibleSheet(f));
  QCOMPARE(table->cellAt(0, 0).format().background().style(), Qt::NoBrush);
  QCOMPARE(table->cellAt(1, 0).format().background().style(), Qt::NoBrush);
}

void TestAsciiDocEditor::testTableSpans_data() {
  QTest::addColumn<int>("columns");
  QTest::addColumn<int>("rows");
  QTest::addColumn<QString>("marker");
  QTest::addColumn<QString>("joined");
  QTest::newRow("horizontal") << 2 << 1 << QStringLiteral("2+|") << QStringLiteral("One Two");
  QTest::newRow("vertical") << 1 << 2 << QStringLiteral(".2+|") << QStringLiteral("One Three");
  QTest::newRow("rectangle") << 2 << 2 << QStringLiteral("2.2+|")
                             << QStringLiteral("One Two Three Four");
}

void TestAsciiDocEditor::testTableSpans() {
  QFETCH(int, columns);
  QFETCH(int, rows);
  QFETCH(QString, marker);
  QFETCH(QString, joined);
  Fixture f(tableConfig());
  f.show();
  const auto prefix = QStringLiteral("Before\n\n|===\n| Name | Qty | Memo\n\n");
  const auto suffix = QStringLiteral("\n|===\n\nAfter");
  const auto source = prefix + QStringLiteral("| One | Two | Keep\n| Three | Four | Rest") + suffix;
  f.m_editor.setText(source);
  QTRY_VERIFY(visibleSheet(f));
  auto *sheet = visibleSheet(f);
  sheet->setFocus();
  auto *table = tableOf(sheet);
  auto selection = table->cellAt(0, 0).firstCursorPosition();
  selection.setPosition(table->cellAt(1, 0).lastPosition(), QTextCursor::KeepAnchor);
  sheet->setTextCursor(selection);
  withTableMenu(sheet, cellPoint(sheet, 0, 0),
                [](QMenu *, QMenu *p_menu) { verifyDisabled(p_menu, "MergeCells"); });
  selection = table->cellAt(1, 0).firstCursorPosition();
  selection.setPosition(table->cellAt(rows, columns - 1).lastPosition(), QTextCursor::KeepAnchor);
  sheet->setTextCursor(selection);
  QVERIFY(sheet->textCursor().hasComplexSelection());
  tableAction(sheet, cellPoint(sheet, 1, 0), QStringLiteral("MergeCells"));
  f.m_edit->setFocus();
  QTRY_VERIFY(f.text().startsWith(prefix + marker + u' ' + joined));
  const auto merged = f.text();
  QVERIFY(merged.endsWith(suffix));
  QTRY_VERIFY(f.m_editor.currentDocument() && visibleSheet(f));
  const auto doc = f.m_editor.currentDocument();
  const auto *block = tableBlock(doc);
  QVERIFY(block);
  QCOMPARE(block->m_headerRows, 1);
  QCOMPARE(block->m_rows.size(), 3);
  QVERIFY(!block->m_rows.at(1).isEmpty());
  const auto &origin = block->m_rows.at(1).first();
  QCOMPARE(origin.m_colSpan, columns);
  QCOMPARE(origin.m_rowSpan, rows);
  QCOMPARE(origin.m_text, joined);
  const auto html = doc->renderHtml();
  QCOMPARE(html.contains(QStringLiteral("colspan=\"2\"")), columns == 2);
  QCOMPARE(html.contains(QStringLiteral("rowspan=\"2\"")), rows == 2);
  sheet = visibleSheet(f);
  table = tableOf(sheet);
  QCOMPARE(table->cellAt(1, 0).columnSpan(), columns);
  QCOMPARE(table->cellAt(1, 0).rowSpan(), rows);
  QCOMPARE(cellSelection(sheet, 1, 2).selectedText(), QStringLiteral("Keep"));
  QCOMPARE(cellSelection(sheet, 2, 2).selectedText(), QStringLiteral("Rest"));
  sheet->setFocus();
  tableAction(sheet, cellPoint(sheet, 1, 0), QStringLiteral("SplitCell"));
  f.m_edit->setFocus();
  QTRY_VERIFY(f.text() != merged && f.m_editor.currentDocument() && visibleSheet(f));
  QVERIFY(f.text().startsWith(prefix + QStringLiteral("| ") + joined));
  QVERIFY(!f.text().contains(marker));
  QVERIFY(f.text().endsWith(suffix));
  sheet = visibleSheet(f);
  table = tableOf(sheet);
  QCOMPARE(table->rows(), 3);
  QCOMPARE(table->columns(), 3);
  QCOMPARE(table->cellAt(1, 0).columnSpan(), 1);
  QCOMPARE(table->cellAt(1, 0).rowSpan(), 1);
  QCOMPARE(cellSelection(sheet, 1, 0).selectedText(), joined);
  QCOMPARE(cellSelection(sheet, rows, columns - 1).selectedText(), QString());
  f.m_edit->undo();
  QCOMPARE(f.text(), merged);
  f.m_edit->undo();
  QCOMPARE(f.text(), source);
}

void TestAsciiDocEditor::testTableAlignment_data() {
  QTest::addColumn<QString>("attributes");
  QTest::addColumn<QString>("aligned");
  QTest::newRow("insert cols") << QString() << QStringLiteral("[cols=\"1,^1\"]\n");
  QTest::newRow("preserve widths, styles and header")
      << QStringLiteral("[cols=\"2,3e\",options=\"header\"]\n")
      << QStringLiteral("[cols=\"2,^3e\",options=\"header\"]\n");
}

void TestAsciiDocEditor::testTableAlignment() {
  QFETCH(QString, attributes);
  QFETCH(QString, aligned);
  Fixture f(tableConfig());
  f.show();
  const auto prefix = QStringLiteral("Before \U00020000\n\n");
  const auto body = QStringLiteral("|===\n| Name | Qty\n| Apple | 1\n| Plum | 2\n|===\n\nAfter");
  const auto source = prefix + attributes + body;
  f.m_editor.setText(source);
  QTRY_VERIFY(visibleSheet(f));
  auto *sheet = visibleSheet(f);
  sheet->setFocus();
  tableAction(sheet, cellPoint(sheet, 1, 1), QStringLiteral("AlignmentCenter"));
  f.m_edit->setFocus();
  QTRY_COMPARE(f.text(), prefix + aligned + body);
  QTRY_VERIFY(f.m_editor.currentDocument() && visibleSheet(f));
  const auto doc = f.m_editor.currentDocument();
  const auto *block = tableBlock(doc);
  QVERIFY(block);
  QCOMPARE(block->m_start, prefix.size() + aligned.size());
  QCOMPARE(block->m_headerRows, attributes.isEmpty() ? 0 : 1);
  sheet = visibleSheet(f);
  auto *table = tableOf(sheet);
  for (int row = 0; row < table->rows(); ++row) {
    const auto format = table->cellAt(row, 1).firstCursorPosition().blockFormat();
    QVERIFY(format.alignment().testFlag(Qt::AlignHCenter));
  }
  sheet->setFocus();
  sheet->setTextCursor(cellSelection(sheet, 1, 1));
  QTest::keyClicks(sheet, "42");
  QTest::keyClick(sheet, Qt::Key_Return);
  QCOMPARE(f.text(), prefix + aligned +
                         QString(body).replace(QStringLiteral("| 1\n"), QStringLiteral("| 42\n")));
  f.m_edit->undo();
  QCOMPARE(f.text(), prefix + aligned + body);
  f.m_edit->undo();
  QCOMPARE(f.text(), source);
}

void TestAsciiDocEditor::testTableFormatting_data() {
  QTest::addColumn<int>("action");
  QTest::addColumn<QString>("formatted");
  QTest::newRow("bold") << int(AsciiDocAction::Bold) << QStringLiteral("*word*");
  QTest::newRow("italic") << int(AsciiDocAction::Italic) << QStringLiteral("_word_");
  QTest::newRow("mark") << int(AsciiDocAction::Mark) << QStringLiteral("#word#");
  QTest::newRow("code") << int(AsciiDocAction::Code) << QStringLiteral("`word`");
  QTest::newRow("stem") << int(AsciiDocAction::Stem) << QStringLiteral("stem:[word]");
  QTest::newRow("link") << int(AsciiDocAction::Link) << QStringLiteral("link:page.adoc[word]");
  QTest::newRow("image") << int(AsciiDocAction::Image) << QStringLiteral("image:leaf.png[word]");
}

void TestAsciiDocEditor::testTableFormatting() {
  QFETCH(int, action);
  QFETCH(QString, formatted);
  const auto command = static_cast<AsciiDocAction>(action);
  Fixture f(tableConfig());
  f.show();
  const auto source = QStringLiteral("Before\n\n|===\n| Name | Qty\n| word | 1\n|===\n\nAfter");
  f.m_editor.setText(source);
  f.select(0, 6);
  QTRY_VERIFY(visibleSheet(f));
  QPointer<VTextEdit> sheet = visibleSheet(f);
  sheet->setFocus();
  sheet->setTextCursor(cellSelection(sheet, 1, 0));
  QVERIFY(!f.m_editor.handleTypeAction(AsciiDocAction::SourceBlock));
  QVERIFY(!f.m_editor.handleTypeAction(AsciiDocAction::Table));
  QVariant payload;
  if (command == AsciiDocAction::Link || command == AsciiDocAction::Image) {
    payload = QStringList{QStringLiteral("word"), command == AsciiDocAction::Link
                                                      ? QStringLiteral("page.adoc")
                                                      : QStringLiteral("leaf.png")};
  }
  QVERIFY(f.m_editor.handleTypeAction(command, payload));
  QCOMPARE(cellSelection(sheet, 1, 0).selectedText(), formatted);
  QCOMPARE(cellSelection(sheet, 1, 1).selectedText(), QStringLiteral("1"));
  QCOMPARE(f.m_edit->textCursor().selectedText(), QStringLiteral("Before"));
  if (!payload.isValid()) {
    QCOMPARE(sheet->textCursor().selectedText(), QStringLiteral("word"));
    QVERIFY(f.m_editor.handleTypeAction(command));
    QCOMPARE(cellSelection(sheet, 1, 0).selectedText(), QStringLiteral("word"));
    QVERIFY(f.m_editor.handleTypeAction(command));
    QCOMPARE(cellSelection(sheet, 1, 0).selectedText(), formatted);
  }
  f.m_edit->setFocus();
  QTRY_COMPARE(f.text(), QString(source).replace(QStringLiteral("word"), formatted));
  f.m_edit->undo();
  QCOMPARE(f.text(), source);
}

void TestAsciiDocEditor::testTableInlinePreviews() {
  QStringList images;
  QStringList formulas;
  auto config = tableConfig();
  config->m_textEditorConfig->m_theme = Theme::createThemeFromContent(QStringLiteral(R"({
    "metadata":{"type":"vtextedit"},
    "asciidoc-syntax-styles":{"strong":{"bold":true,"text-color":"#238164"}}
  })"));
  config->m_inplacePreviewSources |= AsciiDocEditorConfig::Image | AsciiDocEditorConfig::Stem;
  config->m_imageReader = [&](const QString &p_target) {
    images << p_target;
    return previewImage();
  };
  config->m_stemRenderer = [&](const QString &p_text, bool p_block) {
    if (!p_block) {
      formulas << p_text;
    }
    return previewImage();
  };
  Fixture f(config);
  f.show();
  const auto source =
      QStringLiteral("= Guide\n:imagesdir: art\n:icon: leaf.png\n:stem:\n\n"
                     "|===\n| Name | Qty\n\n"
                     "| \U00020000 image:{icon}[Leaf] stem:[x+y] word | *bold* plain\n"
                     "| \\image:skip.png[] | \\stem:[skip]\n|===\n\nAfter");
  f.m_editor.setText(source);
  QTRY_VERIFY(visibleSheet(f));
  QPointer<VTextEdit> sheet = visibleSheet(f);
  const auto expected = QStringLiteral("\U00020000 image:{icon}[Leaf] stem:[x+y] word");
  QTRY_COMPARE(cellSelection(sheet, 1, 0).selectedText(), expected);
  QVERIFY(images.contains(QStringLiteral("art/leaf.png")));
  QVERIFY(!images.contains(QStringLiteral("art/skip.png")));
  QVERIFY(formulas.contains(QStringLiteral("x+y")));
  QVERIFY(!formulas.contains(QStringLiteral("skip")));
  QCOMPARE(sheet->document()->toPlainText().count(QChar::ObjectReplacementCharacter), 0);
  {
    int previewCount = 0;
    for (QTextBlock b = sheet->document()->begin(); b.isValid(); b = b.next()) {
      if (const auto data = BlockPreviewData::get(b)) {
        previewCount += data->getPreviewData().size();
      }
    }
    QCOMPARE(previewCount, 2);
  }
  QVERIFY(!f.m_editor.document()->isUndoAvailable());
  auto styled = tableOf(sheet)->cellAt(1, 1).firstCursorPosition();
  styled.setPosition(styled.position() + 3);
  const auto plain = tableOf(sheet)->cellAt(1, 1).lastCursorPosition();
  QVERIFY(styled.charFormat() != plain.charFormat());
  QCOMPARE(styled.charFormat().foreground().color(), QColor("#238164"));
  QVERIFY(styled.charFormat().fontWeight() >= QFont::Bold);

  sheet->setFocus();
  auto cursor = tableOf(sheet)->cellAt(1, 0).lastCursorPosition();
  cursor.setPosition(cursor.position() - 4, QTextCursor::KeepAnchor);
  sheet->setTextCursor(cursor);
  QCOMPARE(sheet->inputMethodQuery(Qt::ImSurroundingText).toString(), expected);
  QVERIFY(f.m_editor.handleTypeAction(AsciiDocAction::Bold));
  QCOMPARE(sheet->textCursor().selectedText(), QStringLiteral("word"));
  QCOMPARE(cellSelection(sheet, 1, 0).selectedText(),
           QString(expected).replace(QStringLiteral("word"), QStringLiteral("*word*")));
  QTRY_COMPARE(f.text(), QString(source).replace(QStringLiteral("word"), QStringLiteral("*word*")));
  QTRY_VERIFY(f.m_editor.currentDocument());
  QVERIFY(sheet && sheet == visibleSheet(f) && sheet->hasFocus());
  QCOMPARE(sheet->textCursor().selectedText(), QStringLiteral("word"));
  QCOMPARE(sheet->document()->toPlainText().count(QChar::ObjectReplacementCharacter), 0);
  {
    int previewCount = 0;
    for (QTextBlock b = sheet->document()->begin(); b.isValid(); b = b.next()) {
      if (const auto data = BlockPreviewData::get(b)) {
        previewCount += data->getPreviewData().size();
      }
    }
    QCOMPARE(previewCount, 2);
  }
  f.m_edit->undo();
  QCOMPARE(f.text(), source);
  QVERIFY(!f.m_editor.document()->isUndoAvailable());
}

void TestAsciiDocEditor::testTableConcealmentPresets() {
  const QString longUrl = QStringLiteral("https://example.org/very/long/asciidoc/destination/path");
  const QString source =
      QStringLiteral("|===\n| **bold** | link:") + longUrl +
      QStringLiteral("[Label] | <<long-target-section-identifier-for-xref,Go>>\n|===");
  auto config = tableConfig();
  config->m_concealPreset = std::nullopt;
  Fixture f(config);
  f.show();
  f.m_editor.setText(source);
  QTRY_VERIFY(visibleSheet(f) && f.m_editor.currentDocument());
  QPointer<VTextEdit> sheet = visibleSheet(f);
  QVERIFY(sheet);
  QVERIFY(!sheet->isCursorProjectionEnabled());

  const auto cellWidth = [&](int p_col) {
    const auto block = tableOf(sheet)->cellAt(0, p_col).firstCursorPosition().block();
    return block.layout() && block.layout()->lineCount() > 0
               ? block.layout()->lineAt(0).naturalTextWidth()
               : qreal(-1);
  };
  const qreal offBoldW = cellWidth(0);
  const qreal offLinkW = cellWidth(1);
  const qreal offXrefW = cellWidth(2);
  QVERIFY(offBoldW > 0 && offLinkW > 0 && offXrefW > 0);

  // Passive: shortens labelled link & xref destinations while keeping **bold** syntax visible.
  auto passiveCfg = tableConfig();
  passiveCfg->m_concealPreset = MarkdownConcealPreset::Passive;
  f.m_editor.setConfig(passiveCfg);
  QTRY_VERIFY(visibleSheet(f) && f.m_editor.currentDocument());
  sheet = visibleSheet(f);
  QVERIFY(!sheet->isCursorProjectionEnabled());
  QCOMPARE(cellWidth(0), offBoldW);
  QVERIFY(cellWidth(1) < offLinkW);
  QVERIFY(cellWidth(2) < offXrefW);

  // Hover tooltip over shortened link destination resolves full URL via
  // TablePreviewSheet::viewportEvent.
  {
    const auto linkCell = tableOf(sheet)->cellAt(0, 1);
    const QRect linkRect = sheet->cursorRect(linkCell.firstCursorPosition());
    const QRect endRect = sheet->cursorRect(linkCell.lastCursorPosition());
    const QPoint hoverPos((linkRect.center().x() + endRect.center().x()) / 2,
                          linkRect.center().y());
    QToolTip::hideText();
    QHelpEvent help(QEvent::ToolTip, hoverPos, sheet->viewport()->mapToGlobal(hoverPos));
    QCoreApplication::sendEvent(sheet->viewport(), &help);
    QVERIFY(QToolTip::text().contains(longUrl));
    QToolTip::hideText();
  }

  // Moderate: hides **bold** syntax when caret is outside, reveals on caret entry.
  auto moderateCfg = tableConfig();
  moderateCfg->m_concealPreset = MarkdownConcealPreset::Moderate;
  f.m_editor.setConfig(moderateCfg);
  QTRY_VERIFY(visibleSheet(f) && f.m_editor.currentDocument());
  sheet = visibleSheet(f);
  QVERIFY(!sheet->isCursorProjectionEnabled());
  // Move caret to col 2 so col 0 is outside caret.
  sheet->setFocus();
  sheet->setTextCursor(tableOf(sheet)->cellAt(0, 2).firstCursorPosition());
  QCoreApplication::processEvents();
  QVERIFY(cellWidth(0) < offBoldW);
  // Move caret inside **bold** -> markers revealed.
  auto insideBold = tableOf(sheet)->cellAt(0, 0).firstCursorPosition();
  insideBold.setPosition(insideBold.position() + 3);
  sheet->setTextCursor(insideBold);
  QCoreApplication::processEvents();
  QCOMPARE(cellWidth(0), offBoldW);

  // Switching Off -> Aggressive with caret parked between opening "**" must normalize
  // the caret out of the hidden delimiter without creating a source edit, and typing
  // must keep the "**" wrapper intact.
  auto offCfg = tableConfig();
  offCfg->m_concealPreset = std::nullopt;
  f.m_editor.setConfig(offCfg);
  QTRY_VERIFY(visibleSheet(f) && f.m_editor.currentDocument());
  sheet = visibleSheet(f);
  sheet->setFocus();
  auto betweenStars = tableOf(sheet)->cellAt(0, 0).firstCursorPosition();
  betweenStars.setPosition(betweenStars.position() + 1); // between first '*' and second '*'
  sheet->setTextCursor(betweenStars);
  auto aggressiveCfg = tableConfig();
  aggressiveCfg->m_concealPreset = MarkdownConcealPreset::Aggressive;
  f.m_editor.setConfig(aggressiveCfg);
  QTRY_VERIFY(visibleSheet(f) && f.m_editor.currentDocument());
  sheet = visibleSheet(f);
  QVERIFY(sheet->isCursorProjectionEnabled());
  QVERIFY(!f.m_editor.hasPendingEdits());
  QCOMPARE(f.text(), source);
  QVERIFY(cellWidth(0) < offBoldW);
  QTest::keyClicks(sheet, QStringLiteral("Z"));
  QVERIFY(cellSelection(sheet, 0, 0).selectedText().startsWith(QStringLiteral("**")));
  QVERIFY(cellSelection(sheet, 0, 0).selectedText().endsWith(QStringLiteral("**")));
  QVERIFY(cellSelection(sheet, 0, 0).selectedText().contains(QStringLiteral("Z")));
  QCOMPARE(cellSelection(sheet, 0, 1).selectedText(),
           QStringLiteral("link:") + longUrl + QStringLiteral("[Label]"));
}

void TestAsciiDocEditor::testTableCellActionTargetMimeRelayCtrlClickAndAutoBrackets() {
  const QString source = QStringLiteral(
      "[[sec]]\n== Target\n\n|===\n| hello | link:https://example.com[Ex] | xref:sec[Go]\n|===\n");
  Fixture f(tableConfig());
  f.show();
  f.m_editor.setText(source);
  QTRY_VERIFY(visibleSheet(f) && f.m_editor.currentDocument());
  auto *sheet = visibleSheet(f);
  QVERIFY(sheet);

  // 1. Auto-brackets syncs onto mounted AsciiDoc table sheet.
  f.m_editor.getTextEdit()->setAutoBracketsEnabled(true);
  f.m_editor.setConfig(tableConfig());
  QTRY_VERIFY(visibleSheet(f) && f.m_editor.currentDocument());
  sheet = visibleSheet(f);
  QVERIFY(sheet->isAutoBracketsEnabled());
  f.m_editor.getTextEdit()->setAutoBracketsEnabled(false);
  f.m_editor.setConfig(tableConfig());
  QTRY_VERIFY(visibleSheet(f) && f.m_editor.currentDocument());
  sheet = visibleSheet(f);
  QVERIFY(!sheet->isAutoBracketsEnabled());

  // 2. beginTableAction captures cell selection and completes after focus leaves sheet.
  sheet->setFocus();
  QTRY_VERIFY(sheet->hasFocus());
  sheet->setTextCursor(cellSelection(sheet, 0, 0));
  QCOMPARE(f.m_editor.focusedPreviewSelectedText(), QStringLiteral("hello"));
  QString selected;
  const quint64 targetId = f.m_editor.beginTableAction(&selected);
  QVERIFY(targetId != 0);
  QCOMPARE(selected, QStringLiteral("hello"));
  f.m_editor.getTextEdit()->setFocus();
  QTRY_VERIFY(f.m_editor.getTextEdit()->hasFocus());
  QVERIFY(f.m_editor.completeTableAction(
      targetId, AsciiDocAction::Link,
      QStringList{QStringLiteral("hello"), QStringLiteral("https://vnote.org")}));
  QVERIFY(!f.m_editor.completeTableAction(
      targetId, AsciiDocAction::Link,
      QStringList{QStringLiteral("dup"), QStringLiteral("https://vnote.org")}));
  QCOMPARE(cellSelection(sheet, 0, 0).selectedText(),
           QStringLiteral("link:https://vnote.org[hello]"));

  // 3. Unfocused MIME relay with image/png bytes targets the receiving sheet.
  QMimeData imageMime;
  imageMime.setData(QStringLiteral("image/png"), QByteArray("PNGDATA"));
  bool sawActiveTarget = false;
  connect(f.m_editor.getTextEdit(), &VTextEdit::canInsertFromMimeDataRequested, &f.m_editor,
          [](const QMimeData *, bool *p_handled, bool *p_allowed) {
            *p_handled = true;
            *p_allowed = true;
          });
  connect(f.m_editor.getTextEdit(), &VTextEdit::insertFromMimeDataRequested, &f.m_editor,
          [&](const QMimeData *, bool *p_handled) {
            sawActiveTarget = f.m_editor.hasActiveTableMimeTarget();
            const quint64 mimeTarget = f.m_editor.beginTableAction();
            QVERIFY(mimeTarget != 0);
            QVERIFY(f.m_editor.completeTableAction(
                mimeTarget, AsciiDocAction::Image,
                QStringList{QStringLiteral("alt"), QStringLiteral("pic.png")}));
            *p_handled = true;
          });
  QPointF dropPos = sheet->cursorRect(tableOf(sheet)->cellAt(0, 0).firstCursorPosition()).center();
  QDragEnterEvent enterEv(dropPos.toPoint(), Qt::CopyAction, &imageMime, Qt::LeftButton,
                          Qt::NoModifier);
  QCoreApplication::sendEvent(sheet->viewport(), &enterEv);
  QVERIFY(enterEv.isAccepted());
  QDropEvent dropEv(dropPos, Qt::CopyAction, &imageMime, Qt::LeftButton, Qt::NoModifier);
  QCoreApplication::sendEvent(sheet->viewport(), &dropEv);
  QVERIFY(sawActiveTarget);
  QVERIFY(cellSelection(sheet, 0, 0).selectedText().contains(QStringLiteral("image:pic.png[alt]")));
  // 4. Ctrl+Click on link emits linkActivated; Ctrl+Click on internal xref jumps to [[sec]].
  QSignalSpy linkSpy(&f.m_editor, &VAsciiDocEditor::linkActivated);
  auto linkCur = tableOf(sheet)->cellAt(0, 1).firstCursorPosition();
  linkCur.setPosition(linkCur.position() + 6);
  QTest::mouseClick(sheet->viewport(), Qt::LeftButton, Qt::ControlModifier,
                    sheet->cursorRect(linkCur).center());
  QCOMPARE(linkSpy.count(), 1);
  QCOMPARE(linkSpy.first().first().toString(), QStringLiteral("https://example.com"));
  QTRY_VERIFY(f.m_editor.currentDocument());
  sheet = visibleSheet(f);
  QVERIFY(sheet);
  {
    // Park the outer cursor on the last block so xref navigation to block 1 (== Target) is
    // nontrivial.
    QTextCursor endCursor(f.m_editor.document());
    endCursor.movePosition(QTextCursor::End);
    f.m_editor.getTextEdit()->setTextCursor(endCursor);
    QVERIFY(f.m_editor.getTextEdit()->textCursor().blockNumber() > 0);
  }

  auto xrefCur = tableOf(sheet)->cellAt(0, 2).firstCursorPosition();
  xrefCur.setPosition(xrefCur.position() + 5);
  QTest::mouseClick(sheet->viewport(), Qt::LeftButton, Qt::ControlModifier,
                    sheet->cursorRect(xrefCur).center());
  QCOMPARE(linkSpy.count(), 1); // internal xref navigates, does not emit linkActivated
  QCOMPARE(f.m_editor.getTextEdit()->textCursor().blockNumber(), 1);
}

void TestAsciiDocEditor::testCommentRuns() {
  const QString source = QStringLiteral("= Doc Title\n"
                                        ":ver: 4.20\n"
                                        "\n"
                                        "== Section One\n"
                                        "\n"
                                        "Hello *bold* and _italic_ and `code` and #marked# text.\n"
                                        "Link https://example.com[Example] end.\n"
                                        "\n"
                                        "Attr {ver} skipped.\n"
                                        "\n"
                                        "* First item\n"
                                        "* Second item\n"
                                        "\n"
                                        "NOTE: Important note.\n"
                                        "\n"
                                        "[source,cpp]\n"
                                        "----\n"
                                        "int x = 1;\n"
                                        "----\n"
                                        "\n"
                                        "|===\n"
                                        "| Same | Same\n"
                                        "| s|s\n"
                                        "|===\n");
  const auto doc = AsciiDocDocument::parse(source);
  QVERIFY(doc);
  const auto result = doc->renderHtml(AsciiDocHtmlOptions{});
  QVERIFY(!result.m_commentRuns.isEmpty());
  QCOMPARE(result.m_commentRuns, doc->commentRuns());

  // Every emitted run must slice back to the exact source characters (or '\n' -> ' ').
  QHash<int, QString> byLine;
  QVector<QPair<int, int>> tableCells;
  int styledCellStart = -1;
  for (const auto &v : result.m_commentRuns) {
    const auto run = v.toArray();
    QVERIFY(run.size() >= 4);
    const int line = run.at(0).toInt();
    const int start = run.at(1).toInt();
    const int end = run.at(2).toInt();
    const QString text = run.at(3).toString();
    QVERIFY(start >= 0 && end > start && end <= source.size());
    const QString raw = source.mid(start, end - start);
    if (raw == QStringLiteral("\n")) {
      QCOMPARE(text, QStringLiteral(" "));
    } else {
      QCOMPARE(raw, text);
    }
    byLine[line] += text;
    if (line == 21) {
      tableCells.append({start, end});
    }
    if (line == 22 && text == QStringLiteral("s") && styledCellStart < 0) {
      styledCellStart = start;
    }
  }
  QCOMPARE(byLine.value(0), QStringLiteral("Doc Title"));
  QCOMPARE(byLine.value(3), QStringLiteral("Section One"));
  // Wrapped two-line paragraph joins onto its starting physical line (5) with a space.
  QCOMPARE(byLine.value(5),
           QStringLiteral("Hello bold and italic and code and marked text. Link Example end."));
  // Expanded attribute paragraph must fail closed.
  QVERIFY(!byLine.contains(8));
  QCOMPARE(byLine.value(10), QStringLiteral("First item"));
  QCOMPARE(byLine.value(11), QStringLiteral("Second item"));
  QCOMPARE(byLine.value(13), QStringLiteral("Important note."));
  QCOMPARE(byLine.value(17), QStringLiteral("int x = 1;"));
  // Duplicate labels in adjacent table cells on the same physical line get distinct offsets.
  QCOMPARE(tableCells.size(), 2);
  QVERIFY(tableCells.at(0).second < tableCells.at(1).first);
  QCOMPARE(source.mid(tableCells.at(0).first, tableCells.at(0).second - tableCells.at(0).first),
           QStringLiteral("Same"));
  QCOMPARE(source.mid(tableCells.at(1).first, tableCells.at(1).second - tableCells.at(1).first),
           QStringLiteral("Same"));
  // Empty cell followed by styled cell `| s|s` must consume the first '|' and
  // anchor to the content 's' AFTER the second '|', not the style spec 's'.
  const int secondPipe = static_cast<int>(source.indexOf(QStringLiteral("s|s"))) + 1;
  QCOMPARE(styledCellStart, secondPipe + 1);
}

void TestAsciiDocEditor::testTableSelectedTextHighlightBidirectional() {
  const auto countHighlightedMatches = [](QTextEdit *p_edit, const QString &p_text,
                                          const QColor &p_bg) {
    int count = 0;
    for (const auto &sel : p_edit->extraSelections()) {
      if (sel.format.background().color() == p_bg && sel.cursor.selectedText() == p_text) {
        ++count;
      }
    }
    return count;
  };

  const QColor bg("#ffee00");
  auto cfg = tableConfig();
  cfg->m_textEditorConfig->m_theme = Theme::createThemeFromContent(QStringLiteral(R"({
    "metadata": {"type": "vtextedit"},
    "editor-styles": {
      "SelectedText": {"background-color": "#ffee00", "text-color": "#111111"}
    }
  })"));

  Fixture f(cfg);
  f.show();
  QVERIFY(QTest::qWaitForWindowActive(&f.m_editor));

  const QString source = QStringLiteral("Intro alpha and beta.\n\n"
                                        "|===\n"
                                        "| H1 | H2\n\n"
                                        "| alpha | beta\n"
                                        "| beta | other\n"
                                        "|===\n\n"
                                        "|===\n"
                                        "| K1 | K2\n\n"
                                        "| alpha | beta\n"
                                        "|===\n");
  f.m_editor.setText(source);

  QTRY_COMPARE(f.m_edit->viewport()->findChildren<QTextEdit *>().size(), 2);
  auto sheets = f.m_edit->viewport()->findChildren<QTextEdit *>();
  QTextEdit *sheet1 = sheets.at(0);
  QTextEdit *sheet2 = sheets.at(1);
  if (sheet1->y() > sheet2->y()) {
    std::swap(sheet1, sheet2);
  }

  // 1. Main editor -> both AsciiDoc table previews.
  f.m_edit->setFocus();
  {
    QTextCursor cur = f.m_edit->textCursor();
    const int pos = source.indexOf(QStringLiteral("alpha"));
    cur.setPosition(pos);
    cur.setPosition(pos + 5, QTextCursor::KeepAnchor);
    f.m_edit->setTextCursor(cur);
  }
  QTRY_COMPARE_WITH_TIMEOUT(countHighlightedMatches(sheet1, QStringLiteral("alpha"), bg), 1, 1500);
  QTRY_COMPARE_WITH_TIMEOUT(countHighlightedMatches(sheet2, QStringLiteral("alpha"), bg), 1, 1500);

  // 2. Focused AsciiDoc table preview -> same table, sibling table, and main editor.
  sheet1->setFocus();
  QTRY_VERIFY(sheet1->hasFocus());
  {
    auto *table1 = sheet1->textCursor().currentTable();
    if (!table1) {
      QTextCursor probe(sheet1->document());
      probe.movePosition(QTextCursor::Start);
      probe.movePosition(QTextCursor::NextCharacter);
      table1 = probe.currentTable();
    }
    QVERIFY(table1);
    QTextCursor c = table1->cellAt(1, 1).firstCursorPosition();
    c.setPosition(c.position() + 4, QTextCursor::KeepAnchor);
    QCOMPARE(c.selectedText(), QStringLiteral("beta"));
    sheet1->setTextCursor(c);
  }
  QTRY_COMPARE_WITH_TIMEOUT(countHighlightedMatches(sheet1, QStringLiteral("beta"), bg), 2, 1500);
  QTRY_COMPARE_WITH_TIMEOUT(countHighlightedMatches(sheet2, QStringLiteral("beta"), bg), 1, 1500);
  QTRY_COMPARE_WITH_TIMEOUT(countHighlightedMatches(f.m_edit, QStringLiteral("beta"), bg), 4, 1500);

  // 3. Unrelated window -> returning to main editor clears sheet selection and external highlight.
  QTextEdit unrelated;
  unrelated.resize(200, 100);
  unrelated.show();
  unrelated.setFocus();
  QTRY_VERIFY(unrelated.hasFocus());
  QCOMPARE(countHighlightedMatches(f.m_edit, QStringLiteral("beta"), bg), 4);

  f.m_editor.activateWindow();
  f.m_edit->setFocus();
  QTRY_VERIFY(f.m_edit->hasFocus());
  QVERIFY(!sheet1->textCursor().hasSelection());
  QTRY_COMPARE_WITH_TIMEOUT(countHighlightedMatches(f.m_edit, QStringLiteral("beta"), bg), 0, 1500);
  QCOMPARE(countHighlightedMatches(sheet1, QStringLiteral("beta"), bg), 0);

  // 4. Retiring the owning table while focus is in an unrelated window clears external highlight.
  sheet1->setFocus();
  QTRY_VERIFY(sheet1->hasFocus());
  {
    QTextCursor probe(sheet1->document());
    probe.movePosition(QTextCursor::NextCharacter);
    auto *table1 = probe.currentTable();
    QVERIFY(table1);
    QTextCursor c = table1->cellAt(1, 1).firstCursorPosition();
    c.setPosition(c.position() + 4, QTextCursor::KeepAnchor);
    sheet1->setTextCursor(c);
  }
  QTRY_COMPARE_WITH_TIMEOUT(countHighlightedMatches(f.m_edit, QStringLiteral("beta"), bg), 4, 1500);
  unrelated.activateWindow();
  unrelated.setFocus();
  QTRY_VERIFY(unrelated.hasFocus());
  f.m_editor.setText(QStringLiteral("Just beta prose now.\n"));
  QTest::qWait(650);
  QCOMPARE(countHighlightedMatches(f.m_edit, QStringLiteral("beta"), bg), 0);
  {
    QTextCursor cur = f.m_edit->textCursor();
    const int pos = f.text().indexOf(QStringLiteral("prose"));
    cur.setPosition(pos);
    cur.setPosition(pos + 5, QTextCursor::KeepAnchor);
    f.m_edit->setTextCursor(cur);
  }
  QTRY_COMPARE_WITH_TIMEOUT(countHighlightedMatches(f.m_edit, QStringLiteral("prose"), bg), 1,
                            1500);
}

QTEST_MAIN(tests::TestAsciiDocEditor)

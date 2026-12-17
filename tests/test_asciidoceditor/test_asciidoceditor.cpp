#include "test_asciidoceditor.h"

#include <QApplication>
#include <QClipboard>
#include <QContextMenuEvent>
#include <QFile>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMimeData>
#include <QMouseEvent>
#include <QPointer>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTextBlock>
#include <QTextDocument>
#include <QTextLayout>

#include <future>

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
}

void TestAsciiDocEditor::testReferenceActivation() {
  const QString source = QStringLiteral("= Guide\n:project: Demo\n\n[[start]]\n== Intro\n\n"
                                        "{project} <<start,Go>> xref:start[Back] "
                                        "link:page.adoc[Page] https://example.org[Site] "
                                        "image:leaf.png[Leaf] \\link:ignore.adoc[No]");
  Fixture f;
  auto &editor = f.m_editor;
  QSignalSpy links(&editor, &VAsciiDocEditor::linkActivated);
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
  QCOMPARE(links.size(), 3);
  QCOMPARE(links[0][0].toString(), QStringLiteral("page.adoc"));
  QCOMPARE(links[1][0].toString(), QStringLiteral("https://example.org"));
  QCOMPARE(links[2][0].toString(), QStringLiteral("leaf.png"));
  // The link's bytes at this position haven't changed, but its snapshot is no longer authoritative.
  f.select(source.size());
  f.m_edit->insertPlainText(QStringLiteral("!"));
  QVERIFY(!editor.activateReferenceAt(page));
  QCOMPARE(links.size(), 3);
  QTRY_VERIFY(editor.currentDocument());
  QVERIFY(editor.activateReferenceAt(page));
  QCOMPARE(links.size(), 4);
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
  dark->m_concealMarkup = true;
  f.m_editor.setConfig(dark);
  QTRY_VERIFY(f.m_editor.currentDocument());
  QTRY_VERIFY(f.block(6).layout()->formats().size() > 1 && f.block(6).layout()->formats() != light);
  QTRY_VERIFY(width() > 0 && width() < fullWidth);
  f.m_editor.setConfig(config);
  QTRY_COMPARE(width(), fullWidth);
  QCOMPARE(f.text(), source);
  QVERIFY(!f.m_editor.document()->isUndoAvailable());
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
  f.m_editor.setInplacePreviewEnabled(false);
  QTRY_VERIFY(!preview || !preview->isVisible());
  QTRY_VERIFY(f.block(9).isVisible());

  config->m_autoFoldPreviewedBlocks = false;
  f.m_editor.setConfig(config);
  f.m_editor.setInplacePreviewEnabled(true);
  QTRY_VERIFY(preview && preview->isVisible());
  QVERIFY(f.block(9).isVisible());
  QCOMPARE(f.text(), source);
}

namespace {
QTableWidget *visibleSheet(const Fixture &p_fixture) {
  const auto tables = p_fixture.m_edit->viewport()->findChildren<QTableWidget *>();
  for (auto *table : tables) {
    if (table->isVisible()) {
      return table;
    }
  }
  return nullptr;
}

} // namespace

void TestAsciiDocEditor::testTableEditing() {
  auto config = makeConfig();
  config->m_tableEditingEnabled = true;
  config->m_inplacePreviewSources = AsciiDocEditorConfig::Table;
  Fixture f(config);
  f.show();
  f.m_editor.setInplacePreviewEnabled(true);
  const QString source =
      QStringLiteral("Before\n\n|===\n| Name | Value\n\n| Apple | 10\n|===\n\nAfter");
  f.m_editor.setText(source);
  QTRY_VERIFY(visibleSheet(f));
  QVERIFY(f.block(2).isVisible());
  QVERIFY(!f.block(3).isVisible());
  auto table = visibleSheet(f);
  QVERIFY(table->editTriggers() != QAbstractItemView::NoEditTriggers);
  QVERIFY(table->item(1, 0));
  QCOMPARE(table->item(1, 0)->text(), QStringLiteral("Apple"));
  table->item(1, 0)->setText(QStringLiteral("Pear"));
  const auto edited = QString(source).replace(QStringLiteral("Apple"), QStringLiteral("Pear"));
  QTRY_COMPARE(f.text(), edited);
  f.m_edit->undo();
  QCOMPARE(f.text(), source);
  QTRY_VERIFY(f.m_editor.currentDocument() && visibleSheet(f));
  // A queued change from a retired sheet must not overwrite newer source.
  QPointer<QTableWidget> old = visibleSheet(f);
  f.select(0);
  f.m_edit->insertPlainText(QStringLiteral("New "));
  if (old && old->item(1, 0)) {
    old->item(1, 0)->setText(QStringLiteral("Stale"));
  }
  QTRY_VERIFY(f.m_editor.currentDocument() && visibleSheet(f));
  const auto replacement = QStringLiteral("New ") + source;
  QCOMPARE(f.text(), replacement);
  old = visibleSheet(f);
  f.m_editor.setReadOnly(true);
  if (old && old->item(1, 0)) {
    old->item(1, 0)->setText(QStringLiteral("Forbidden"));
  }
  QCoreApplication::processEvents();
  QCOMPARE(f.text(), replacement);
}

void TestAsciiDocEditor::testTableTextInteraction() {
  auto config = makeConfig();
  config->m_tableEditingEnabled = true;
  config->m_inplacePreviewSources = AsciiDocEditorConfig::Table;
  Fixture f(config);
  f.show();
  const auto source = QStringLiteral("Before\n\n|===\n| Item | Quantity\n| Notebooks | 3\n|===");
  f.m_editor.setText(source);
  QTRY_VERIFY(visibleSheet(f));
  auto *table = visibleSheet(f);
  const auto rect = table->visualItemRect(table->item(1, 0));
  const auto middle = rect.left() + table->fontMetrics().horizontalAdvance(QStringLiteral("Note"));
  QTest::mouseClick(table->viewport(), Qt::LeftButton, {}, QPoint(middle, rect.center().y()));
  auto *line = qobject_cast<QLineEdit *>(QApplication::focusWidget());
  QVERIFY(line && table->isAncestorOf(line));
  QVERIFY(!line->hasSelectedText());
  const auto pos = line->cursorPosition();
  QVERIFY(pos > 0 && pos < line->text().size());
  auto expected = line->text();
  expected.insert(pos, QStringLiteral("123"));
  QTest::keyClicks(line, "123");
  QCOMPARE(line->text(), expected);
  QTest::keyClick(line, Qt::Key_Return);
  QTRY_COMPARE(f.text(), QString(source).replace(QStringLiteral("Notebooks"), expected));
  f.m_edit->undo();
  QCOMPARE(f.text(), source);

  QTRY_VERIFY(f.m_editor.currentDocument() && visibleSheet(f));
  table = visibleSheet(f);
  QTest::mouseClick(table->viewport(), Qt::LeftButton, {},
                    table->visualItemRect(table->item(1, 1)).center());
  line = qobject_cast<QLineEdit *>(QApplication::focusWidget());
  QVERIFY(line && table->isAncestorOf(line));
  QTest::keyClicks(line, "4");
  QTest::keyClick(line, Qt::Key_Escape);
  QCOMPARE(table->item(1, 1)->text(), QStringLiteral("3"));
  QCOMPARE(f.text(), source);
}

void TestAsciiDocEditor::testTableTextSelection_data() {
  QTest::addColumn<bool>("writable");
  QTest::newRow("writable") << true;
  QTest::newRow("read-only") << false;
}

void TestAsciiDocEditor::testTableTextSelection() {
  QFETCH(bool, writable);
  auto config = makeConfig();
  config->m_tableEditingEnabled = true;
  config->m_inplacePreviewSources = AsciiDocEditorConfig::Table;
  Fixture f(config);
  f.show();
  f.m_editor.setReadOnly(!writable);
  const auto source = QStringLiteral("|===\n| One | Two\n| Three | Notebooks\n|===");
  f.m_editor.setText(source);
  QTRY_VERIFY(visibleSheet(f));
  auto *table = visibleSheet(f);
  auto *viewport = table->viewport();
  const auto rect = table->visualItemRect(table->item(1, 1));
  const QPoint start(rect.left() + 1, rect.center().y());
  const QPoint end(start.x() + table->fontMetrics().horizontalAdvance(QStringLiteral("Note")),
                   start.y());
  QTest::mousePress(viewport, Qt::LeftButton, {}, start);
  QMouseEvent move(QEvent::MouseMove, end, viewport->mapToGlobal(end), Qt::NoButton, Qt::LeftButton,
                   Qt::NoModifier);
  QApplication::sendEvent(viewport, &move);
  QTest::mouseRelease(viewport, Qt::LeftButton, {}, end);
  QPointer<QLineEdit> line = qobject_cast<QLineEdit *>(QApplication::focusWidget());
  QVERIFY(line && table->isAncestorOf(line));
  QCOMPARE(line->isReadOnly(), !writable);
  const auto selected = line->selectedText();
  QVERIFY(!selected.isEmpty() && selected.size() < line->text().size());
  QVERIFY(line->text().startsWith(selected));

  const auto local = line->mapFrom(viewport, start);
  QContextMenuEvent event(QContextMenuEvent::Mouse, local, line->mapToGlobal(local));
  QApplication::sendEvent(line, &event);
  auto *popup = qobject_cast<QMenu *>(QApplication::activePopupWidget());
  QVERIFY(popup);
  auto *tableMenu = popup->actions().first()->menu();
  QVERIFY(tableMenu && tableMenu->findChild<QAction *>(QStringLiteral("CopyAsAsciiDoc")));
  auto *copy = popup->findChild<QAction *>(QStringLiteral("edit-copy"));
  QVERIFY(copy && copy->isEnabled() && popup->actions().contains(copy));
  popup->close();
  QVERIFY(line);
  QCOMPARE(line->selectedText(), selected);
  QTest::keyClicks(line, "X");
  if (writable) {
    const auto text = QStringLiteral("X") + QStringLiteral("Notebooks").mid(selected.size());
    QCOMPARE(line->text(), text);
    QContextMenuEvent keyboard(QContextMenuEvent::Keyboard, QPoint(-1, -1), QPoint(-1, -1));
    QApplication::sendEvent(line, &keyboard);
    auto *dirtyMenu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
    QVERIFY(dirtyMenu);
    const auto *remove = dirtyMenu->findChild<QAction *>(QStringLiteral("DeleteTable"));
    QVERIFY(remove && !remove->isEnabled());
    dirtyMenu->close();
    QVERIFY(line && line->text() == text);
    f.m_edit->setFocus();
    QTRY_COMPARE(f.text(), QString(source).replace(QStringLiteral("Notebooks"), text));
  } else {
    QCOMPARE(line->text(), QStringLiteral("Notebooks"));
    QTest::keyClick(line, Qt::Key_Escape);
    QTRY_VERIFY(!table->isPersistentEditorOpen(table->item(1, 1)));
    QTRY_VERIFY(table->hasFocus());
    QCOMPARE(f.text(), source);
  }
}

namespace {
QMenu *openTableMenu(QTableWidget *p_table, int p_row, int p_column, bool p_keyboard = false) {
  if (p_keyboard) {
    p_table->setCurrentCell(p_row, p_column);
  }
  // Hit the first pixel: subtracting the table frame a second time targets a neighbor.
  const auto pos = p_keyboard ? QPoint(-1, -1)
                              : p_table->visualItemRect(p_table->item(p_row, p_column)).topLeft();
  QContextMenuEvent event(p_keyboard ? QContextMenuEvent::Keyboard : QContextMenuEvent::Mouse, pos,
                          p_table->viewport()->mapToGlobal(pos));
  QApplication::sendEvent(p_table->viewport(), &event);
  return qobject_cast<QMenu *>(QApplication::activePopupWidget());
}
} // namespace

void TestAsciiDocEditor::testTableMenuEdits_data() {
  QTest::addColumn<QString>("name");
  QTest::addColumn<QString>("expected");
  QTest::newRow("above") << QStringLiteral("InsertRowAbove")
                         << QStringLiteral("| Name | Value\n\n| | \n| Apple | 10\n| Plum | 2+");
  QTest::newRow("below") << QStringLiteral("InsertRowBelow")
                         << QStringLiteral("| Name | Value\n\n| Apple | 10\n| | \n| Plum | 2+");
  QTest::newRow("delete row") << QStringLiteral("DeleteRow")
                              << QStringLiteral("| Name | Value\n\n| Plum | 2+");
  QTest::newRow("left") << QStringLiteral("InsertColumnLeft")
                        << QStringLiteral("| Name | | Value\n\n| Apple | | 10\n| Plum | | 2+");
  QTest::newRow("right") << QStringLiteral("InsertColumnRight")
                         << QStringLiteral("| Name | Value | \n\n| Apple | 10 | \n| Plum | 2+ | ");
  QTest::newRow("delete column") << QStringLiteral("DeleteColumn")
                                 << QStringLiteral("| Name \n\n| Apple \n| Plum ");
  QTest::newRow("clear") << QStringLiteral("ClearCell")
                         << QStringLiteral("| Name | Value\n\n| Apple | \n| Plum | 2+");
  QTest::newRow("delete table") << QStringLiteral("DeleteTable") << QString();
}

void TestAsciiDocEditor::testTableMenuEdits() {
  QFETCH(QString, name);
  QFETCH(QString, expected);
  auto config = makeConfig();
  config->m_tableEditingEnabled = true;
  config->m_inplacePreviewSources = AsciiDocEditorConfig::Table;
  Fixture f(config);
  f.show();
  const auto source = QStringLiteral("Before\n\n|===\n| Name | Value\n\n| Apple | 10\n| Plum | 2+\n"
                                     "|===\n\nAfter");
  f.m_editor.setText(source);
  QTRY_VERIFY(visibleSheet(f));
  auto *table = visibleSheet(f);
  table->setCurrentCell(0, 0);
  QPointer<QMenu> menu = openTableMenu(table, 1, 1);
  QVERIFY(menu);
  auto *submenu = menu->actions().first()->menu();
  QVERIFY(submenu && submenu->objectName() == QStringLiteral("AsciiDocTableMenu"));
  auto *action = submenu->findChild<QAction *>(name);
  QVERIFY(action && action->isEnabled() && !menu->actions().contains(action));
  QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(submenu->menuAction()).center());
  QTRY_VERIFY(submenu->isVisible());
  QTest::mouseClick(submenu, Qt::LeftButton, {}, submenu->actionGeometry(action).center());
  const auto result = expected.isNull() ? QStringLiteral("Before\n\n\nAfter")
                                        : QStringLiteral("Before\n\n|===\n") + expected +
                                              QStringLiteral("\n|===\n\nAfter");
  QCOMPARE(f.text(), result);
  QTRY_VERIFY(f.m_editor.currentDocument());
  if (!expected.isNull()) {
    QTRY_VERIFY(visibleSheet(f));
    QVERIFY(visibleSheet(f)->editTriggers() != QAbstractItemView::NoEditTriggers);
    QCOMPARE(visibleSheet(f)->columnCount(), expected.left(expected.indexOf('\n')).count('|'));
  }
  f.m_edit->undo();
  QCOMPARE(f.text(), source);
}

void TestAsciiDocEditor::testTableMenuGuards() {
  auto config = makeConfig();
  config->m_tableEditingEnabled = true;
  config->m_inplacePreviewSources = AsciiDocEditorConfig::Table;
  Fixture f(config);
  f.show();
  const auto source = QStringLiteral("|===\n| Header\n\n| Value\n|===");
  f.m_editor.setText(source);
  QTRY_VERIFY(visibleSheet(f));
  auto *menu = openTableMenu(visibleSheet(f), 0, 0);
  QVERIFY(menu);
  const auto disabled = [&menu](const char *p_name) {
    auto *action = menu->findChild<QAction *>(QString::fromLatin1(p_name));
    return action && !action->isEnabled();
  };
  QVERIFY(disabled("InsertRowAbove"));
  QVERIFY(disabled("DeleteRow"));
  QVERIFY(disabled("DeleteColumn"));
  menu->close();
  menu = openTableMenu(visibleSheet(f), 1, 0, true);
  QVERIFY(menu);
  QVERIFY(disabled("DeleteRow"));
  auto *clear = menu->findChild<QAction *>(QStringLiteral("ClearCell"));
  QVERIFY(clear && clear->isEnabled());
  f.m_editor.setReadOnly(true);
  clear->trigger();
  QCOMPARE(f.text(), source);
  menu->close();
  f.m_editor.setReadOnly(false);
  menu = openTableMenu(visibleSheet(f), 1, 0);
  QVERIFY(menu);
  auto *remove = menu->findChild<QAction *>(QStringLiteral("DeleteTable"));
  QVERIFY(remove && remove->isEnabled());
  const auto decorated = QStringLiteral("[cols=\"1\"]\n\n") + source;
  f.m_editor.setText(decorated);
  remove->trigger();
  QCOMPARE(f.text(), decorated);
  menu->close();
  QTRY_VERIFY(f.m_editor.currentDocument() && visibleSheet(f));
  menu = openTableMenu(visibleSheet(f), 1, 0);
  QVERIFY(menu);
  QVERIFY(disabled("InsertColumnRight"));
  QVERIFY(disabled("DeleteTable"));
  menu->close();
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
  auto *menu = openTableMenu(visibleSheet(f), 1, 0, true);
  QVERIFY(menu);
  auto *clipboard = QApplication::clipboard();
  auto *saved = new QMimeData();
  if (const auto *data = clipboard->mimeData()) {
    for (const auto &format : data->formats()) {
      saved->setData(format, data->data(format));
    }
  }
  const auto restore = qScopeGuard([&]() { clipboard->setMimeData(saved); });
  auto *submenu = menu->actions().first()->menu();
  QVERIFY(submenu);
  for (auto *action : submenu->actions()) {
    if (!action->isSeparator() && !action->objectName().startsWith(QStringLiteral("Copy"))) {
      QVERIFY(!action->isEnabled());
    }
  }
  const auto copy = [submenu](const char *p_name) {
    auto *action = submenu->findChild<QAction *>(QString::fromLatin1(p_name));
    if (!action || !action->isEnabled()) {
      return false;
    }
    action->trigger();
    return true;
  };
  QVERIFY(copy("CopyCell"));
  QCOMPARE(clipboard->text(), QStringLiteral("<example> & text"));
  QVERIFY(copy("CopyAsAsciiDoc"));
  QCOMPARE(clipboard->text(), table);
  QVERIFY(copy("CopyAsHtml"));
  QVERIFY(clipboard->mimeData()->hasHtml());
  QVERIFY(clipboard->mimeData()->html().contains(QStringLiteral("<th>Header</th>")));
  QVERIFY(clipboard->text().contains(QStringLiteral("<td>&lt;example&gt; &amp; text</td>")));
  menu->close();
}

QTEST_MAIN(tests::TestAsciiDocEditor)

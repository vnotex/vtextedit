#include "test_markdowneditor.h"

#include <QAbstractItemView>
#include <QAbstractTextDocumentLayout>
#include <QApplication>
#include <QBuffer>
#include <QClipboard>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QHelpEvent>
#include <QImage>
#include <QInputMethodEvent>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMimeData>
#include <QPainter>
#include <QPixmap>
#include <QScopeGuard>
#include <QScopedValueRollback>
#include <QScrollBar>
#include <QSharedPointer>
#include <QShortcut>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextEdit>
#include <QTextLayout>
#include <QTimer>
#include <QToolTip>
#include <QWheelEvent>

#include <QtMath>
#include <cmark.h>

#include <KSyntaxHighlighting/Repository>
#include <KSyntaxHighlighting/Theme>

#include <climits>
#include <memory>

#include <history.h>
#include <inputmode/abstractinputmode.h>
#include <katevi/globalstate.h>
#include <katevi/interface/kateviinputmode.h>
#include <macros.h>
#include <mappings.h>
#include <vtextedit/markdowneditorconfig.h>
#include <vtextedit/markdownhighlighter.h>
#include <vtextedit/markdownutils.h>
#include <vtextedit/previewmgr.h>
#include <vtextedit/previewwidget.h>
#include <vtextedit/syntaxhighlighting.h>
#include <vtextedit/texteditorconfig.h>
#include <vtextedit/texteditutils.h>
#include <vtextedit/theme.h>
#include <vtextedit/vmarkdowneditor.h>
#include <vtextedit/vtextedit.h>

// Only the inline busy-state observer is used; no private layout symbol is linked.
#include <markdowneditor/textdocumentlayout.h>

using namespace tests;
using namespace vte;

namespace {
QSharedPointer<MarkdownEditorConfig> makeConfig() {
  auto editorConfig = QSharedPointer<TextEditorConfig>::create();
  editorConfig->m_inputMode = InputMode::NormalMode;
  return QSharedPointer<MarkdownEditorConfig>::create(editorConfig);
}

// A VMarkdownEditor with the text set and the cursor placed at @p_block /
// @p_positionInBlock (a negative position means end of block).
class Fixture {
public:
  explicit Fixture(const QString &p_text, int p_block = -1, int p_positionInBlock = -1,
                   const QSharedPointer<MarkdownEditorConfig> &p_config = makeConfig())
      : m_editor(p_config, QSharedPointer<TextEditorParameters>::create(), nullptr) {
    m_editor.setText(p_text);
    auto doc = m_editor.document();
    const int blockNumber = p_block < 0 ? doc->blockCount() - 1 : p_block;
    const auto block = doc->findBlockByNumber(blockNumber);
    QTextCursor cursor(doc);
    const int inBlock =
        p_positionInBlock < 0 ? block.length() - 1 : qMin(p_positionInBlock, block.length() - 1);
    cursor.setPosition(block.position() + inBlock);
    edit()->setTextCursor(cursor);
  }

  VTextEdit *edit() const { return m_editor.getTextEdit(); }

  VMarkdownEditor *editor() { return &m_editor; }

  QString text() const { return m_editor.document()->toPlainText(); }

  QString blockText(int p_blockNumber) const {
    return m_editor.document()->findBlockByNumber(p_blockNumber).text();
  }

  // Document position of the end of block @p_blockNumber.
  int blockEnd(int p_blockNumber) const {
    const auto block = m_editor.document()->findBlockByNumber(p_blockNumber);
    return block.position() + block.length() - 1;
  }

  void pressReturn() { QTest::keyClick(edit(), Qt::Key_Return); }

  void pressShiftReturn() { QTest::keyClick(edit(), Qt::Key_Return, Qt::ShiftModifier); }

  void pressCtrlReturn() { QTest::keyClick(edit(), Qt::Key_Return, Qt::ControlModifier); }

  void moveTo(int p_blockNumber) {
    const auto block = m_editor.document()->findBlockByNumber(p_blockNumber);
    QTextCursor cursor(m_editor.document());
    cursor.setPosition(block.position() + block.length() - 1);
    edit()->setTextCursor(cursor);
  }

  // Select from (@p_startBlock, @p_startCol) to (@p_endBlock, @p_endCol).
  void select(int p_startBlock, int p_startCol, int p_endBlock, int p_endCol) {
    auto doc = m_editor.document();
    const auto startBlock = doc->findBlockByNumber(p_startBlock);
    const auto endBlock = doc->findBlockByNumber(p_endBlock);
    QTextCursor cursor(doc);
    cursor.setPosition(startBlock.position() + p_startCol);
    cursor.setPosition(endBlock.position() + p_endCol, QTextCursor::KeepAnchor);
    edit()->setTextCursor(cursor);
  }

  // Select the whole document content.
  void selectAll() {
    auto doc = m_editor.document();
    QTextCursor cursor(doc);
    cursor.setPosition(0);
    cursor.setPosition(blockEnd(doc->blockCount() - 1), QTextCursor::KeepAnchor);
    edit()->setTextCursor(cursor);
  }

  // Bump the document time stamp without changing the block structure, so the
  // existing parse result becomes stale but stays structurally usable.
  void makeAstStale() {
    auto cursor = edit()->textCursor();
    cursor.insertText(QStringLiteral("x"));
    edit()->setTextCursor(cursor);
  }

  // Wait until the asynchronous parse has produced a result matching the
  // current document state.
  void waitForFreshAst(int p_blockNumber) {
    auto highlighter = m_editor.getHighlighter();
    QTRY_VERIFY_WITH_TIMEOUT(highlighter->getBlockContext(p_blockNumber).m_fresh, 5000);
  }

  // BlockContext can be fresh from a sliced fast parse. List ownership requires
  // a full publication, which updateHighlight also republishes when current.
  void waitForFreshListAst() {
    auto highlighter = m_editor.getHighlighter();
    QSignalSpy publication(highlighter, &MarkdownHighlighter::previewElementsUpdated);
    highlighter->updateHighlight();
    QTRY_VERIFY_WITH_TIMEOUT(!publication.isEmpty(), 5000);
  }

private:
  VMarkdownEditor m_editor;
};

const QString c_highlightSource =
    QStringLiteral("```cpp\nint value = 1;\n```\n\n$$\n\\alpha + 1\n$$\n\nNote");

QSharedPointer<MarkdownEditorConfig>
makeHighlightConfig(const QString &p_theme = QString(),
                    const QString &p_mathSyntax = QStringLiteral("LaTeX")) {
  auto config = makeConfig();
  config->m_textEditorConfig->m_syntaxTheme = p_theme;
  config->m_mathHighlightSyntax = p_mathSyntax;
  config->m_inplacePreviewSources = MarkdownEditorConfig::NoInplacePreview;
  return config;
}

bool writeHighlightTheme(const QString &p_path, const QColor &p_code, const QColor &p_math) {
  const QJsonObject json{
      {QStringLiteral("metadata"),
       QJsonObject{{QStringLiteral("name"), p_path}, {QStringLiteral("revision"), 1}}},
      {QStringLiteral("text-styles"),
       QJsonObject{
           {QStringLiteral("Normal"), QJsonObject{{QStringLiteral("text-color"), p_math.name()}}},
           {QStringLiteral("DataType"),
            QJsonObject{{QStringLiteral("text-color"), p_code.name()}}}}}};
  const auto data = QJsonDocument(json).toJson();
  QFile file(p_path);
  return file.open(QIODevice::WriteOnly) && file.write(data) == data.size();
}

QColor highlightForeground(Fixture &p_fixture, int p_block, int p_column = 0) {
  const auto block = p_fixture.editor()->document()->findBlockByNumber(p_block);
  if (block.isValid() && block.layout()) {
    for (const auto &range : block.layout()->formats()) {
      if (range.start <= p_column && p_column < range.start + range.length &&
          range.format.hasProperty(QTextFormat::ForegroundBrush)) {
        return range.format.foreground().color();
      }
    }
  }
  return QColor();
}

void waitForHighlight(Fixture &p_fixture) {
  auto highlighter = p_fixture.editor()->getHighlighter();
  QSignalSpy completed(highlighter, &MarkdownHighlighter::highlightCompleted);
  highlighter->updateHighlight();
  QTRY_VERIFY_WITH_TIMEOUT(!completed.isEmpty(), 5000);
}
} // namespace

void TestMarkdownEditor::testSharedCompletion_data() {
  QTest::addColumn<int>("inputMode");
  QTest::newRow("normal") << int(InputMode::NormalMode);
  QTest::newRow("vi-insert") << int(InputMode::ViMode);
}

void TestMarkdownEditor::testSharedCompletion() {
  QFETCH(int, inputMode);
  auto config = makeConfig();
  config->m_textEditorConfig->m_inputMode = InputMode(inputMode);
  Fixture f(QStringLiteral("apple apricot\n"), 1, 0, config);
  auto *editor = f.editor();
  editor->resize(600, 300);
  editor->show();
  editor->activateWindow();
  QApplication::setActiveWindow(editor);
  f.edit()->setFocus();
  QTRY_VERIFY(f.edit()->hasFocus());
  if (inputMode == InputMode::ViMode)
    QTest::keyClick(f.edit(), Qt::Key_I);
  QTest::keyClicks(f.edit(), "ap");
  QTest::keyClick(f.edit(), Qt::Key_N, Qt::ControlModifier);
  QTRY_VERIFY(editor->isCompletionActive());
  auto *popup = qobject_cast<QAbstractItemView *>(QApplication::activePopupWidget());
  QVERIFY(popup);
  QCOMPARE(popup->currentIndex().data().toString(), QStringLiteral("apple"));
  QTest::keyClick(popup, Qt::Key_Return);
  QCOMPARE(f.blockText(1), QStringLiteral("apple"));

  QTest::keyClicks(f.edit(), " #Work/a");
  auto prefix = f.edit()->textCursor();
  prefix.setPosition(prefix.position() - 7, QTextCursor::KeepAnchor);
  const QStringList candidates{QStringLiteral("#work/alpha"), QStringLiteral("#work/atlas")};
  const QRect anchor(80, 50, 200, 20);
  editor->showCompletion(candidates, prefix, anchor);
  QCOMPARE(QApplication::activePopupWidget(), popup);
  QCOMPARE(popup->model()->rowCount(), 2);
  const auto firstX = popup->x();
  QTest::keyClick(popup, Qt::Key_Escape);
  QVERIFY(!editor->isCompletionActive());
  QCOMPARE(f.blockText(1), QStringLiteral("apple #Work/a"));
  if (inputMode == InputMode::ViMode)
    QCOMPARE(editor->getEditorMode(), EditorMode::ViModeInsert);
  editor->showCompletion(candidates, prefix, anchor.translated(60, 0));
  QTRY_VERIFY(editor->isCompletionActive());
  QVERIFY(qAbs(popup->x() - firstX - 60) <= 1);
  {
    Fixture other(QStringLiteral("inactive"));
    other.editor()->completionNext(false);
    other.editor()->completionExecute();
    other.editor()->abortCompletion();
  }
  QCoreApplication::processEvents();
  QVERIFY(editor->isCompletionActive());
  QCOMPARE(popup->currentIndex().data().toString(), candidates.first());
  QTest::keyClick(popup, Qt::Key_N, Qt::ControlModifier);
  QCOMPARE(popup->currentIndex().data().toString(), candidates.last());
  QTest::keyClick(popup, Qt::Key_P, Qt::ControlModifier);
  QTest::keyClick(popup, Qt::Key_Return);
  QCOMPARE(f.blockText(1), QStringLiteral("apple #work/alpha"));
  QTest::keyClicks(f.edit(), " ap");
  QTest::keyClick(f.edit(), Qt::Key_P, Qt::ControlModifier);
  QTRY_VERIFY(editor->isCompletionActive());
  QCOMPARE(QApplication::activePopupWidget(), popup);
  QCOMPARE(popup->currentIndex().data().toString(), QStringLiteral("apple"));
  editor->abortCompletion();

  if (inputMode == InputMode::ViMode) {
    // Ctrl+O at a non-final column changes mode without moving the caret.
    auto caret = f.edit()->textCursor();
    const auto position = caret.position();
    caret.insertText(QStringLiteral(" tail"));
    caret.setPosition(position);
    f.edit()->setTextCursor(caret);
    caret.setPosition(position - 2, QTextCursor::KeepAnchor);
    editor->showCompletion({QStringLiteral("apples")}, caret);
    QVERIFY(editor->isCompletionActive());
    QTest::keyClick(popup, Qt::Key_O, Qt::ControlModifier);
    QCOMPARE(editor->getEditorMode(), EditorMode::ViModeNormal);
    QCOMPARE(f.edit()->textCursor().position(), position);
    QVERIFY(!editor->isCompletionActive());
    editor->completionExecute();
    QCOMPARE(f.blockText(1), QStringLiteral("apple #work/alpha ap tail"));
  }
}

void TestMarkdownEditor::testCompletionFollowsWrappedPrefix() {
  auto config = makeConfig();
  config->m_textEditorConfig->m_wrapMode = WrapMode::WrapAnywhere;
  Fixture f(QStringLiteral("#"), 0, 1, config);
  f.editor()->resize(320, 360);
  f.editor()->show();
  f.editor()->activateWindow();
  QApplication::setActiveWindow(f.editor());
  f.edit()->setFocus();
  QTRY_VERIFY(f.edit()->hasFocus());
  auto prefix = f.edit()->textCursor();
  prefix.setPosition(0, QTextCursor::KeepAnchor);
  const auto stem = QStringLiteral("#") + QString(100, QLatin1Char('w'));
  auto anchor = f.edit()->cursorRect().translated(12, 4);
  anchor.setWidth(180);
  f.editor()->showCompletion({stem + "a", stem + "b"}, prefix, anchor, true);
  auto *popup = qobject_cast<QAbstractItemView *>(QApplication::activePopupWidget());
  QVERIFY(popup);
  const auto initialY = f.edit()->cursorRect().y();
  const auto initialOffset = popup->y() - initialY;
  const auto width = popup->width();
  for (int i = 0; i < 100 && f.edit()->cursorRect().y() == initialY; ++i) {
    QTest::keyClick(popup, Qt::Key_W);
  }
  QVERIFY(f.edit()->cursorRect().y() > initialY);
  QVERIFY(f.editor()->isCompletionActive());
  QCOMPARE(popup->width(), width);
  QTRY_VERIFY(qAbs(popup->y() - f.edit()->cursorRect().y() - initialOffset) <= 1);
  f.editor()->abortCompletion();
}

void TestMarkdownEditor::testHashtagCompletionPrefix() {
  Fixture fixture(QStringLiteral("---\ntags: #\n---\n#\n##\n# Heading\n前，#工作\n#work/\n#12\n"
                                 "\\#work\nword#work\nhttps://example.org/#work\n`#work`\n"
                                 "[link](#work)\n```\n#\n#work\n```\n#work-next\n\n"
                                 "[ref]: #\n[digits]: #12\n[path]: #project/"));
  waitForHighlight(fixture);
  const auto prefix = [&](int p_line, int p_back = 0) {
    QTextCursor cursor(fixture.editor()->document());
    cursor.setPosition(fixture.blockEnd(p_line) - p_back);
    return fixture.editor()->getHighlighter()->hashtagPrefix(cursor);
  };
  QCOMPARE(prefix(3), QStringLiteral("#"));
  QCOMPARE(prefix(6), QStringLiteral("#工作"));
  QCOMPARE(prefix(7), QStringLiteral("#work/"));
  QCOMPARE(prefix(8), QStringLiteral("#12"));
  for (const int line : {1, 4, 5, 9, 10, 11, 15, 16, 20, 21, 22})
    QVERIFY2(prefix(line).isEmpty(), qPrintable(fixture.blockText(line)));
  QVERIFY(prefix(12, 1).isEmpty());
  QVERIFY(prefix(13, 1).isEmpty());
  QVERIFY(prefix(18, 2).isEmpty());
  QCOMPARE(prefix(18), QStringLiteral("#work-next"));
  fixture.makeAstStale();
  QVERIFY(prefix(18).isEmpty());
  QVERIFY(MarkdownHighlighter::isHashtagName(QStringLiteral("工作/2026")));
  for (const auto &name : {"", "#name", "two words", "work//next", "a/", "123"}) {
    QVERIFY(!MarkdownHighlighter::isHashtagName(QString::fromLatin1(name)));
  }
}

void TestMarkdownEditor::testDefaultNativeHighlighting() {
  QTemporaryDir dir;
  QVERIFY(dir.isValid());
  const QColor typeColor(QStringLiteral("#315cb7")), commentColor(QStringLiteral("#238151"));
  const QString themePath = dir.filePath(QStringLiteral("native.theme"));
  const QJsonObject json{
      {QStringLiteral("metadata"),
       QJsonObject{{QStringLiteral("name"), QStringLiteral("Default native test")},
                   {QStringLiteral("revision"), 1}}},
      {QStringLiteral("text-styles"),
       QJsonObject{{QStringLiteral("Normal"),
                    QJsonObject{{QStringLiteral("text-color"), QStringLiteral("#101010")}}},
                   {QStringLiteral("DataType"),
                    QJsonObject{{QStringLiteral("text-color"), typeColor.name()}}},
                   {QStringLiteral("Comment"),
                    QJsonObject{{QStringLiteral("text-color"), commentColor.name()}}}}}};
  QFile file(themePath);
  QVERIFY(file.open(QIODevice::WriteOnly));
  const auto data = QJsonDocument(json).toJson();
  QCOMPARE(file.write(data), qint64(data.size()));
  file.close();

  auto config = makeConfig();
  config->m_textEditorConfig->m_syntaxTheme = themePath;
  config->m_inplacePreviewSources = MarkdownEditorConfig::NoInplacePreview;
  const QString source = QStringLiteral("```cpp\nint value = 1; /* comment\ncontinued */\n```\n");
  // No repository setup or backend selection: exercise ordinary default construction.
  Fixture fixture(source, 4, 0, config);
  fixture.editor()->setSpellCheckEnabled(false);
  const auto doc = fixture.editor()->document();
  const bool modified = doc->isModified();
  const int undoSteps = doc->availableUndoSteps(), redoSteps = doc->availableRedoSteps();
  QTRY_COMPARE_WITH_TIMEOUT(highlightForeground(fixture, 1), typeColor, 5000);
  QTRY_COMPARE_WITH_TIMEOUT(highlightForeground(fixture, 2), commentColor, 5000);
  QCOMPARE(fixture.text(), source);
  QCOMPARE(doc->isModified(), modified);
  QCOMPARE(doc->availableUndoSteps(), undoSteps);
  QCOMPARE(doc->availableRedoSteps(), redoSteps);
}

void TestMarkdownEditor::testNativeSelectionMetadataSurvivesRelayout() {
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const auto path = directory.filePath(QStringLiteral("selection.theme"));
  QFile file(path);
  QVERIFY(file.open(QIODevice::WriteOnly));
  const QByteArray theme = R"({"metadata":{"name":"Native layout metadata","revision":1},
    "text-styles":{"Normal":{"text-color":"#315cb7",
      "selected-text-color":"#123456","selected-background-color":"#abcdef"},
      "DataType":{"text-color":"#238151","selected-text-color":"#123456",
      "selected-background-color":"#abcdef"}}})";
  QCOMPARE(file.write(theme), qint64(theme.size()));
  file.close();
  Fixture fixture(c_highlightSource, 1, 0, makeHighlightConfig(path));
  fixture.editor()->setSpellCheckEnabled(false);
  auto document = fixture.editor()->document();
  const auto sourceFormat = [&](int p_block) {
    const auto block = document->findBlockByNumber(p_block);
    for (const auto &range : block.layout()->formats()) {
      if (range.start == 0 && range.length > 0) {
        return range.format;
      }
    }
    return QTextCharFormat();
  };
  QTRY_COMPARE_WITH_TIMEOUT(sourceFormat(1).foreground().color(), QColor("#238151"), 5000);
  QTRY_COMPARE_WITH_TIMEOUT(sourceFormat(5).foreground().color(), QColor("#315cb7"), 5000);
  fixture.select(1, 0, 1, 3);
  const auto cursor = fixture.edit()->textCursor();
  const bool modified = document->isModified();
  const int undoSteps = document->availableUndoSteps(), redoSteps = document->availableRedoSteps();
  for (const int width : {420, 640}) {
    fixture.editor()->resize(width, 320);
    document->markContentsDirty(0, document->characterCount());
    (void)document->documentLayout()->documentSize();
    // Relayout strips transient concealment formats, not native syntax ranges.
    QTRY_COMPARE_WITH_TIMEOUT(sourceFormat(1).foreground().color(), QColor("#238151"), 5000);
    QTRY_COMPARE_WITH_TIMEOUT(sourceFormat(5).foreground().color(), QColor("#315cb7"), 5000);
    for (const int block : {1, 5}) {
      const auto format = sourceFormat(block);
      QCOMPARE(format.property(SyntaxHighlighting::SelectedForeground).value<QColor>(),
               QColor("#123456"));
      QCOMPARE(format.property(SyntaxHighlighting::SelectedBackground).value<QColor>(),
               QColor("#abcdef"));
    }
  }
  QCOMPARE(fixture.text(), c_highlightSource);
  QCOMPARE(document->isModified(), modified);
  QCOMPARE(document->availableUndoSteps(), undoSteps);
  QCOMPARE(document->availableRedoSteps(), redoSteps);
  QCOMPARE(fixture.edit()->textCursor().position(), cursor.position());
  QCOMPARE(fixture.edit()->textCursor().anchor(), cursor.anchor());
}

void TestMarkdownEditor::testNativeSyntaxNameFallback() {
  QTemporaryDir dir;
  QVERIFY(dir.isValid());
  const QString themePath = dir.filePath(QStringLiteral("names.theme"));
  QFile themeFile(themePath);
  QVERIFY(themeFile.open(QIODevice::WriteOnly));
  const QByteArray theme = R"({"metadata":{"name":"Syntax names","revision":1},
    "text-styles":{"Normal":{"text-color":"#101010"},
                   "Keyword":{"text-color":"#315cb7"},
                   "Comment":{"text-color":"#238151"}}})";
  QCOMPARE(themeFile.write(theme), qint64(theme.size()));
  themeFile.close();

  auto config = makeHighlightConfig();
  config->m_textEditorConfig->m_syntaxTheme = themePath;
  // Typst has no *.typst extension. Uppercase *.C selects C++, not the language named C.
  // The indented fence also exercises unindent before PlantUML's firstNonSpace comment.
  const QString source =
      QStringLiteral("```typst\n// source\n```\n\n```C\nnamespace example {}\n```\n\n"
                     "  ```plantuml\n    ' actual comment\n  ```\n");
  Fixture fixture(source, 11, 0, config);
  fixture.editor()->setSpellCheckEnabled(false);
  QTRY_COMPARE_WITH_TIMEOUT(highlightForeground(fixture, 1), QColor("#238151"), 5000);
  QTRY_COMPARE_WITH_TIMEOUT(highlightForeground(fixture, 5), QColor("#315cb7"), 5000);
  QTRY_COMPARE_WITH_TIMEOUT(highlightForeground(fixture, 9, 4), QColor("#238151"), 5000);
  QCOMPARE(fixture.text(), source);
}

void TestMarkdownEditor::testDiagramSyntaxBoundaries_data() {
  using ST = KSyntaxHighlighting::Theme;
  QTest::addColumn<QString>("language");
  QTest::addColumn<QString>("code");
  QTest::addColumn<QList<int>>("lines");
  QTest::addColumn<QStringList>("tokens");
  QTest::addColumn<QList<int>>("styles");

  QTest::newRow("plantuml-comments-and-strings")
      << QStringLiteral("plantuml")
      << QStringLiteral("participant \"Alice \\\"Admin\\\"\" as Alice\n"
                        "Alice <--> Bob : class isn't /' a comment\n"
                        "  ' actual comment\n/' block\ncomment '/ Alice -> Bob : resumed")
      << QList<int>{0, 0, 1, 1, 2, 3, 4, 4}
      << QStringList{"participant", "Admin", "<-->", "class", "actual", "block", "comment", "Alice"}
      << QList<int>{ST::Keyword, ST::String,  ST::Operator, ST::String,
                    ST::Comment, ST::Comment, ST::Comment,  ST::Variable};
  QTest::newRow("plantuml-multiline-prose")
      << QStringLiteral("plantuml")
      << QStringLiteral("note right of Widget\n' class /' ordinary note text\nend note\n"
                        "title\nclass isn't /' a comment\nend title\nclass Other\n"
                        ":class isn't /' a comment\nstill ordinary prose;\nstop")
      << QList<int>{1, 2, 4, 5, 6, 7, 8, 9}
      << QStringList{"class", "end", "class", "end", "class", "class", "ordinary", "stop"}
      << QList<int>{ST::String,  ST::Keyword, ST::String, ST::Keyword,
                    ST::Keyword, ST::String,  ST::String, ST::ControlFlow};
  QTest::newRow("flowchart-label-to-statement")
      << QStringLiteral("flowchart")
      << QStringLiteral("cond=>condition: operation yes\nstill parallel prose\n"
                        "next=>operation: Next\ncontinued label\n"
                        "cond(true@linear, right)->next\n"
                        "next=>end: Finished|approved:>https://example.org/a->b\n"
                        "cond@>next({\"stroke\":\"red})@>\",\"stroke-width\":6})")
      << QList<int>{0, 0, 1, 2, 3, 4, 4, 4, 5, 5, 6, 6}
      << QStringList{"condition", "operation", "parallel", "operation", "continued", "true",
                     "linear",    "right",     "approved", "https",     "stroke",    "red"}
      << QList<int>{ST::DataType,  ST::String,  ST::String,   ST::DataType,
                    ST::String,    ST::Keyword, ST::String,   ST::Keyword,
                    ST::Attribute, ST::String,  ST::DataType, ST::String};
  QTest::newRow("wavedrom-keys-comments-and-nesting")
      << QStringLiteral("wavedrom")
      << QStringLiteral(
             "{ signal: [\n['group', {name: 'clk', wave: \"p...\", phase: -0.5,}],\n"
             "], /* retained\ncomment */ \"config\": {hscale: 2, enabled: true,},\n"
             "head: {text: \"https://host/*literal*/ \\\"title\\\"\"},\n// line comment\n}")
      << QList<int>{0, 1, 1, 1, 1, 2, 3, 3, 3, 3, 4, 5}
      << QStringList{"signal",  "group",  "name",   "p...", "-0.5",        "retained",
                     "comment", "config", "hscale", "true", "/*literal*/", "line comment"}
      << QList<int>{ST::DataType, ST::String,   ST::DataType, ST::String,
                    ST::Float,    ST::Comment,  ST::Comment,  ST::DataType,
                    ST::DataType, ST::Constant, ST::String,   ST::Comment};
  QTest::newRow("wavedrom-unfinished-string-recovery")
      << QStringLiteral("wavedrom")
      << QStringLiteral("{name: 'unfinished\n, wave: \"p...\",\ntext: 'continued\\\n"
                        "// literal',\nperiod: 2}")
      << QList<int>{0, 1, 1, 3, 4}
      << QStringList{"unfinished", "wave", "p...", "// literal", "period"}
      << QList<int>{ST::String, ST::DataType, ST::String, ST::String, ST::DataType};
}

void TestMarkdownEditor::testDiagramSyntaxBoundaries() {
  QFETCH(QString, language);
  QFETCH(QString, code);
  QFETCH(QList<int>, lines);
  QFETCH(QStringList, tokens);
  QFETCH(QList<int>, styles);
  KSyntaxHighlighting::Repository repository;
  const auto theme = repository.theme(QStringLiteral("Default"));
  QVERIFY(theme.isValid());
  auto config = makeHighlightConfig();
  config->m_textEditorConfig->m_syntaxTheme = QStringLiteral("Default");
  const QString source = QStringLiteral("```%1\n%2\n```\n").arg(language, code);
  Fixture fixture(source, -1, 0, config);
  fixture.editor()->setSpellCheckEnabled(false);
  const auto doc = fixture.editor()->document();
  const bool modified = doc->isModified();
  const int undoSteps = doc->availableUndoSteps(), redoSteps = doc->availableRedoSteps();
  const auto sourceLines = code.split(QLatin1Char('\n'));
  for (int i = 0; i < tokens.size(); ++i) {
    const int column = sourceLines.at(lines.at(i)).indexOf(tokens.at(i));
    QVERIFY(column >= 0);
    const QColor expected = QColor::fromRgb(
        theme.textColor(static_cast<KSyntaxHighlighting::Theme::TextStyle>(styles.at(i))));
    QTRY_COMPARE_WITH_TIMEOUT(highlightForeground(fixture, lines.at(i) + 1, column), expected,
                              5000);
  }
  QCOMPARE(fixture.text(), source);
  QCOMPARE(doc->isModified(), modified);
  QCOMPARE(doc->availableUndoSteps(), undoSteps);
  QCOMPARE(doc->availableRedoSteps(), redoSteps);
}

void TestMarkdownEditor::testHighlightPaletteRefreshPreservesState() {
  const QColor oldCode(QStringLiteral("#a32d21")), oldMath(QStringLiteral("#a16d13"));
  const QColor newCode(QStringLiteral("#238151")), newMath(QStringLiteral("#315cb7"));
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const auto oldTheme = directory.filePath(QStringLiteral("old.theme"));
  const auto newTheme = directory.filePath(QStringLiteral("new.theme"));
  QVERIFY(writeHighlightTheme(oldTheme, oldCode, oldMath));
  QVERIFY(writeHighlightTheme(newTheme, newCode, newMath));
  Fixture fixture(c_highlightSource, 0, 0, makeHighlightConfig(oldTheme));
  fixture.editor()->setSpellCheckEnabled(false);
  QTRY_COMPARE_WITH_TIMEOUT(highlightForeground(fixture, 1), oldCode, 5000);
  QTRY_COMPARE_WITH_TIMEOUT(highlightForeground(fixture, 5), oldMath, 5000);

  auto doc = fixture.editor()->document();
  QTextCursor edit(doc);
  edit.movePosition(QTextCursor::End);
  edit.beginEditBlock();
  edit.insertText(QStringLiteral(" A"));
  edit.endEditBlock();
  edit.beginEditBlock();
  edit.insertText(QStringLiteral(" B"));
  edit.endEditBlock();
  doc->undo();
  waitForHighlight(fixture);
  fixture.select(5, 6, 1, 0); // Keep the direction of a cross-block selection.
  const auto cursor = fixture.edit()->textCursor();
  const auto text = fixture.text();
  const int undoSteps = doc->availableUndoSteps();
  const int redoSteps = doc->availableRedoSteps();
  QVERIFY(doc->isModified());
  QVERIFY(doc->isUndoAvailable());
  QVERIFY(doc->isRedoAvailable());

  const auto highlighter = fixture.editor()->getHighlighter();
  highlighter->setDocumentRetentionEnabled(true);
  highlighter->requestDocument();
  QTRY_VERIFY_WITH_TIMEOUT(highlighter->currentDocument(), 5000);
  const auto parsed = highlighter->currentDocument();
  const auto generation = highlighter->documentGeneration();
  fixture.editor()->setConfig(makeHighlightConfig(newTheme));
  QTRY_COMPARE_WITH_TIMEOUT(highlightForeground(fixture, 1), newCode, 5000);
  QTRY_COMPARE_WITH_TIMEOUT(highlightForeground(fixture, 5), newMath, 5000);
  QCOMPARE(fixture.text(), text);
  QCOMPARE(fixture.edit()->textCursor().anchor(), cursor.anchor());
  QCOMPARE(fixture.edit()->textCursor().position(), cursor.position());
  QCOMPARE(fixture.edit()->textCursor().selectedText(), cursor.selectedText());
  QVERIFY(doc->isModified());
  QCOMPARE(doc->availableUndoSteps(), undoSteps);
  QCOMPARE(doc->availableRedoSteps(), redoSteps);

  QCOMPARE(highlighter->currentDocument(), parsed);
  QCOMPARE(highlighter->documentGeneration(), generation);
  fixture.editor()->setConfig(makeHighlightConfig(newTheme));
  waitForHighlight(fixture);
  QCOMPARE(highlighter->currentDocument(), parsed);
  QCOMPARE(highlightForeground(fixture, 1), newCode);
  QCOMPARE(highlightForeground(fixture, 5), newMath);

  doc->redo();
  QCOMPARE(fixture.text(), c_highlightSource + QStringLiteral(" A B"));
  doc->undo();
  QCOMPARE(fixture.text(), text);
  doc->undo();
  QCOMPARE(fixture.text(), c_highlightSource);
  doc->redo();
  QCOMPARE(fixture.text(), text);

  // A saved document with both histories available must stay saved, too.
  waitForHighlight(fixture);
  fixture.select(1, 0, 1, 3);
  const auto cleanCursor = fixture.edit()->textCursor();
  doc->setModified(false);
  const int cleanUndoSteps = doc->availableUndoSteps();
  const int cleanRedoSteps = doc->availableRedoSteps();
  fixture.editor()->setConfig(makeHighlightConfig(oldTheme));
  QTRY_COMPARE_WITH_TIMEOUT(highlightForeground(fixture, 1), oldCode, 5000);
  QTRY_COMPARE_WITH_TIMEOUT(highlightForeground(fixture, 5), oldMath, 5000);
  QCOMPARE(fixture.text(), text);
  QCOMPARE(fixture.edit()->textCursor().anchor(), cleanCursor.anchor());
  QCOMPARE(fixture.edit()->textCursor().position(), cleanCursor.position());
  QVERIFY(!doc->isModified());
  QCOMPARE(doc->availableUndoSteps(), cleanUndoSteps);
  QCOMPARE(doc->availableRedoSteps(), cleanRedoSteps);
  doc->redo();
  QCOMPARE(fixture.text(), c_highlightSource + QStringLiteral(" A B"));
}

void TestMarkdownEditor::testMathSyntaxRefreshPreservesState() {
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const auto path = directory.filePath(QStringLiteral("math.theme"));
  QFile file(path);
  QVERIFY(file.open(QIODevice::WriteOnly));
  const QByteArray theme = R"({"metadata":{"name":"Math syntax","revision":1},
    "text-styles":{"Normal":{"text-color":"#a32d21"}},
    "custom-styles":{"Typst":{"Math":{"text-color":"#238151"}}}})";
  QCOMPARE(file.write(theme), qint64(theme.size()));
  file.close();
  const QString source = QStringLiteral("$$\n\\alpha + 1\n$$\n\ninline $x$ and $$y$$\n\n"
                                        "  $$\n  \\alpha + 1\n  $$\n");
  Fixture fixture(source, 1, 2, makeHighlightConfig(path));
  fixture.editor()->setSpellCheckEnabled(false);
  const QColor latex("#a32d21"), typst("#238151");
  QTRY_COMPARE_WITH_TIMEOUT(highlightForeground(fixture, 1), latex, 5000);
  const auto document = fixture.editor()->document();
  const auto cursor = fixture.edit()->textCursor();
  const auto undo = document->availableUndoSteps();
  const auto redo = document->availableRedoSteps();
  const auto modified = document->isModified();
  const auto highlighter = fixture.editor()->getHighlighter();
  highlighter->setDocumentRetentionEnabled(true);
  highlighter->requestDocument();
  QTRY_VERIFY_WITH_TIMEOUT(highlighter->currentDocument(), 5000);
  const auto parsed = highlighter->currentDocument();
  fixture.editor()->setConfig(makeHighlightConfig(path, QStringLiteral("Typst")));
  QTRY_COMPARE_WITH_TIMEOUT(highlightForeground(fixture, 1), typst, 5000);
  // Inline and parser-unindented formulas must not receive display-block tokens.
  QVERIFY(highlightForeground(fixture, 4, 8) != typst);
  QVERIFY(highlightForeground(fixture, 7, 2) != typst);
  QCOMPARE(highlighter->currentDocument(), parsed);
  QCOMPARE(fixture.text(), source);
  QCOMPARE(fixture.edit()->textCursor().position(), cursor.position());
  QCOMPARE(fixture.edit()->textCursor().anchor(), cursor.anchor());
  QCOMPARE(document->availableUndoSteps(), undo);
  QCOMPARE(document->availableRedoSteps(), redo);
  QCOMPARE(document->isModified(), modified);
  fixture.editor()->setConfig(makeHighlightConfig(path));
  QTRY_COMPARE_WITH_TIMEOUT(highlightForeground(fixture, 1), latex, 5000);
  // A later parse must also miss the retired Typst-format cache.
  QTextCursor edit(document);
  edit.movePosition(QTextCursor::End);
  edit.insertText(QStringLiteral("Note"));
  waitForHighlight(fixture);
  QCOMPARE(highlightForeground(fixture, 1), latex);
}

void TestMarkdownEditor::testHighlightPalettesAreEditorLocal() {
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const QColor firstColor("#a32d21"), secondColor("#315cb7"), replacement("#238151");
  const auto firstTheme = directory.filePath(QStringLiteral("first.theme"));
  const auto secondTheme = directory.filePath(QStringLiteral("second.theme"));
  QVERIFY(writeHighlightTheme(firstTheme, firstColor, firstColor));
  QVERIFY(writeHighlightTheme(secondTheme, secondColor, secondColor));
  Fixture first(c_highlightSource, 0, 0, makeHighlightConfig(firstTheme));
  Fixture second(c_highlightSource, 0, 0, makeHighlightConfig(secondTheme));
  first.editor()->setSpellCheckEnabled(false);
  second.editor()->setSpellCheckEnabled(false);
  QTRY_COMPARE_WITH_TIMEOUT(highlightForeground(first, 1), firstColor, 5000);
  QTRY_COMPARE_WITH_TIMEOUT(highlightForeground(first, 5), firstColor, 5000);
  QTRY_COMPARE_WITH_TIMEOUT(highlightForeground(second, 1), secondColor, 5000);
  QTRY_COMPARE_WITH_TIMEOUT(highlightForeground(second, 5), secondColor, 5000);

  // Replacing a file at the same selector must invalidate code and math caches.
  QVERIFY(writeHighlightTheme(secondTheme, replacement, replacement));
  second.editor()->setConfig(makeHighlightConfig(secondTheme));
  QTRY_COMPARE_WITH_TIMEOUT(highlightForeground(second, 1), replacement, 5000);
  QTRY_COMPARE_WITH_TIMEOUT(highlightForeground(second, 5), replacement, 5000);
  QTextCursor edit(first.editor()->document());
  edit.setPosition(first.editor()->document()->findBlockByNumber(1).position());
  edit.insertText(QStringLiteral(" "));
  edit.setPosition(first.editor()->document()->findBlockByNumber(5).position());
  edit.insertText(QStringLiteral(" "));
  waitForHighlight(first);
  QTRY_COMPARE_WITH_TIMEOUT(highlightForeground(first, 1, 1), firstColor, 5000);
  QTRY_COMPARE_WITH_TIMEOUT(highlightForeground(first, 5, 1), firstColor, 5000);
  QCOMPARE(highlightForeground(second, 5), replacement);
}

void TestMarkdownEditor::testKSyntaxThemeRefreshesCachedCode() {
  QTemporaryDir dir;
  QVERIFY(dir.isValid());
  const QColor firstColor(QStringLiteral("#a32d21")), secondColor(QStringLiteral("#238151"));
  const QString firstPath = dir.filePath(QStringLiteral("first.theme"));
  const QString secondPath = dir.filePath(QStringLiteral("second.theme"));
  const auto writeTheme = [](const QString &p_path, const QColor &p_color) {
    const QJsonObject json{
        {QStringLiteral("metadata"),
         QJsonObject{{QStringLiteral("name"), p_path}, {QStringLiteral("revision"), 1}}},
        {QStringLiteral("text-styles"),
         QJsonObject{{QStringLiteral("Normal"),
                      QJsonObject{{QStringLiteral("text-color"), p_color.name()}}},
                     {QStringLiteral("DataType"),
                      QJsonObject{{QStringLiteral("text-color"), p_color.name()}}}}}};
    const QByteArray data = QJsonDocument(json).toJson();
    QFile file(p_path);
    return file.open(QIODevice::WriteOnly) && file.write(data) == data.size();
  };
  QVERIFY(writeTheme(firstPath, firstColor));
  QVERIFY(writeTheme(secondPath, secondColor));
  auto config = makeHighlightConfig();
  config->m_textEditorConfig->m_syntaxTheme = firstPath;
  Fixture fixture(QStringLiteral("```cpp\nint value = 1;\n```\n\nNote"), 4, -1, config);
  fixture.editor()->setSpellCheckEnabled(false);
  QTRY_COMPARE_WITH_TIMEOUT(highlightForeground(fixture, 1), firstColor, 5000);
  const QString text = fixture.text();

  auto replacement = makeHighlightConfig();
  replacement->m_textEditorConfig->m_syntaxTheme = secondPath;
  fixture.editor()->setConfig(replacement);
  QTRY_COMPARE_WITH_TIMEOUT(highlightForeground(fixture, 1), secondColor, 5000);
  QCOMPARE(fixture.text(), text);

  // Same syntax format ID on new source also has to use the new FormatCache.
  QTextCursor edit(fixture.editor()->document());
  edit.setPosition(fixture.editor()->document()->findBlockByNumber(1).position() + 4);
  edit.insertText(QStringLiteral("new_"));
  waitForHighlight(fixture);
  QCOMPARE(highlightForeground(fixture, 1), secondColor);
  fixture.editor()->setConfig(config);
  QTRY_COMPARE_WITH_TIMEOUT(highlightForeground(fixture, 1), firstColor, 5000);
}

void TestMarkdownEditor::testPlainEditorSharesSyntaxPolicy() {
  QTemporaryDir directory;
  QVERIFY(directory.isValid());
  const auto path = directory.filePath(QStringLiteral("plain.theme"));
  QVERIFY(writeHighlightTheme(path, QColor("#238151"), QColor("#315cb7")));
  auto config = QSharedPointer<TextEditorConfig>::create();
  config->m_syntaxTheme = path;
  config->m_inputMode = InputMode::NormalMode;
  VTextEditor editor(config, QSharedPointer<TextEditorParameters>::create());
  editor.setSpellCheckEnabled(false);
  editor.setSyntax(QStringLiteral("C++"));
  const QString source = QStringLiteral("int value = 1;");
  editor.setText(source);
  auto document = editor.document();
  const auto undo = document->availableUndoSteps();
  const auto redo = document->availableRedoSteps();
  const auto modified = document->isModified();
  const auto cursor = editor.getTextEdit()->textCursor();
  SyntaxHighlighting context(SyntaxHighlighting::resolveTheme(path));
  const auto expected = context.highlight(source, QStringLiteral("cpp"));
  QVERIFY(!expected.tokens.isEmpty());
  const auto firstFormat = [&]() {
    const auto ranges = document->firstBlock().layout()->formats();
    return ranges.isEmpty() ? QTextCharFormat() : ranges.first().format;
  };
  QTRY_COMPARE_WITH_TIMEOUT(firstFormat(),
                            expected.styles[expected.tokens.first().styleIndex].format, 5000);
  QVERIFY(writeHighlightTheme(path, QColor("#a32d21"), QColor("#315cb7")));
  editor.setConfig(config);
  QTRY_COMPARE_WITH_TIMEOUT(firstFormat().foreground().color(), QColor("#a32d21"), 5000);
  QCOMPARE(document->toPlainText(), source);
  QCOMPARE(document->availableUndoSteps(), undo);
  QCOMPARE(document->availableRedoSteps(), redo);
  QCOMPARE(document->isModified(), modified);
  QCOMPARE(editor.getTextEdit()->textCursor().position(), cursor.position());
  QCOMPARE(editor.getTextEdit()->textCursor().anchor(), cursor.anchor());
}

void TestMarkdownEditor::testKSyntaxThemeFileSnapshot() {
  QTemporaryDir dir;
  QVERIFY(dir.isValid());
  KSyntaxHighlighting::Repository repository;
  const QColor expected(QStringLiteral("#315cb7"));
  const QString path = dir.filePath(QStringLiteral("snapshot.theme"));
  const auto writeFile = [](const QString &p_path, const QByteArray &p_data) {
    QFile file(p_path);
    return file.open(QIODevice::WriteOnly) && file.write(p_data) == p_data.size();
  };
  const QJsonObject json{
      {QStringLiteral("metadata"), QJsonObject{{QStringLiteral("name"), QStringLiteral("Snapshot")},
                                               {QStringLiteral("revision"), 1}}},
      {QStringLiteral("text-styles"),
       QJsonObject{{QStringLiteral("Normal"),
                    QJsonObject{{QStringLiteral("text-color"), expected.name()}}}}}};
  QVERIFY(writeFile(path, QJsonDocument(json).toJson()));
  const auto theme = repository.themeFromFile(path);
  QVERIFY(theme.isValid());
  // File themes are snapshots, not lazy reads on the first color lookup.
  QVERIFY(QFile::remove(path));
  QCOMPARE(theme.textColor(KSyntaxHighlighting::Theme::Normal), expected.rgb());

  const QString malformedPath = dir.filePath(QStringLiteral("malformed.theme"));
  QVERIFY(writeFile(malformedPath,
                    QByteArrayLiteral("{\"metadata\": {\"name\": \"Malformed\", \"revision\": 1},"
                                      "\"text-styles\": }")));
  // Valid metadata cannot make an otherwise malformed theme valid.
  QVERIFY(!repository.themeFromFile(malformedPath).isValid());
}

void TestMarkdownEditor::testShiftWheelScroll_data() {
  QTest::addColumn<bool>("markdown");
  QTest::addColumn<bool>("inverted");
  QTest::newRow("text") << false << false;
  QTest::newRow("markdown") << true << false;
  QTest::newRow("text-natural") << false << true;
  QTest::newRow("markdown-natural") << true << true;
}

void TestMarkdownEditor::testShiftWheelScroll() {
  QFETCH(bool, markdown);
  QFETCH(bool, inverted);
  auto config = makeConfig();
  config->m_inplacePreviewSources = MarkdownEditorConfig::NoInplacePreview;
  auto paras = QSharedPointer<TextEditorParameters>::create();
  std::unique_ptr<VTextEditor> editor;
  if (markdown) {
    editor.reset(new VMarkdownEditor(config, paras, nullptr));
  } else {
    editor.reset(new VTextEditor(config->m_textEditorConfig, paras, nullptr));
  }
  editor->setSpellCheckEnabled(false);
  editor->resize(480, 240);
  auto edit = editor->getTextEdit();
  edit->setLineWrapMode(QTextEdit::NoWrap);
  editor->setText((QString(300, QLatin1Char('x')) + QLatin1Char('\n')).repeated(60));
  editor->show();
  QVERIFY(QTest::qWaitForWindowExposed(editor.get()));
  auto horizontal = edit->horizontalScrollBar();
  auto vertical = edit->verticalScrollBar();
  QTRY_VERIFY(horizontal->maximum() > horizontal->pageStep() * 2);
  QTRY_VERIFY(vertical->maximum() > vertical->pageStep() * 2);
  const int start = horizontal->maximum() / 2;
  const int top = vertical->maximum() / 2;
  auto resetScroll = [&]() {
    horizontal->setValue(start);
    vertical->setValue(top);
  };
  auto wheel = [&](const QPoint &p_angle, const QPoint &p_pixel,
                   Qt::KeyboardModifiers p_modifiers) {
    const QPoint pos = edit->viewport()->rect().center();
    QWheelEvent event(pos, edit->viewport()->mapToGlobal(pos), p_pixel, p_angle, Qt::NoButton,
                      p_modifiers, Qt::NoScrollPhase, inverted);
    QApplication::sendEvent(edit->viewport(), &event);
    return event.isAccepted();
  };

  // Match a native horizontal notch, not Qt's Shift-modified page step.
  resetScroll();
  QVERIFY(wheel(QPoint(-120, 0), QPoint(), Qt::NoModifier));
  const int right = horizontal->value();
  QVERIFY(right > start);
  resetScroll();
  QVERIFY(wheel(QPoint(0, -120), QPoint(), Qt::ShiftModifier));
  QCOMPARE(horizontal->value(), right);
  QCOMPARE(vertical->value(), top);
  QVERIFY(wheel(QPoint(0, 120), QPoint(), Qt::ShiftModifier));
  QCOMPARE(horizontal->value(), start);
  QCOMPARE(vertical->value(), top);

  // Native horizontal gestures remain horizontal with Shift held.
  QVERIFY(wheel(QPoint(-120, 0), QPoint(), Qt::ShiftModifier));
  QCOMPARE(horizontal->value(), right);
  QCOMPARE(vertical->value(), top);

  // High-resolution angle deltas accumulate just like a complete notch.
  resetScroll();
  for (int idx = 0; idx < 120; ++idx) {
    QVERIFY(wheel(QPoint(0, -1), QPoint(), Qt::ShiftModifier));
  }
  QVERIFY(qAbs(horizontal->value() - right) <= 1);
  QCOMPARE(vertical->value(), top);

  // Pixel deltas are already signed for natural scrolling, and take precedence.
  resetScroll();
  QVERIFY(wheel(QPoint(), QPoint(0, -17), Qt::ShiftModifier));
  QCOMPARE(horizontal->value(), start + 17);
  QVERIFY(wheel(QPoint(0, 120), QPoint(0, 9), Qt::ShiftModifier));
  QCOMPARE(horizontal->value(), start + 8);
  QVERIFY(wheel(QPoint(), QPoint(-5, 0), Qt::ShiftModifier));
  QCOMPARE(horizontal->value(), start + 13);
  QCOMPARE(vertical->value(), top);

  resetScroll();
  QVERIFY(!wheel(QPoint(0, -120), QPoint(), Qt::ControlModifier | Qt::ShiftModifier));
  QCOMPARE(horizontal->value(), start);
  QCOMPARE(vertical->value(), top);
  QVERIFY(wheel(QPoint(0, -120), QPoint(), Qt::NoModifier));
  QCOMPARE(horizontal->value(), start);
  QVERIFY(vertical->value() > top);

  // At either edge, Shift must not become vertical scrolling.
  vertical->setValue(top);
  horizontal->setValue(horizontal->maximum());
  QVERIFY(wheel(QPoint(0, -120), QPoint(), Qt::ShiftModifier));
  QCOMPARE(horizontal->value(), horizontal->maximum());
  QCOMPARE(vertical->value(), top);
  horizontal->setValue(0);
  QVERIFY(wheel(QPoint(0, 120), QPoint(), Qt::ShiftModifier));
  QCOMPARE(horizontal->value(), 0);
  QCOMPARE(vertical->value(), top);

  editor->setText(QStringLiteral("short\n").repeated(100));
  QTRY_COMPARE(horizontal->maximum(), 0);
  QTRY_VERIFY(vertical->maximum() > 0);
  vertical->setValue(vertical->maximum() / 2);
  const int noOverflowTop = vertical->value();
  QVERIFY(wheel(QPoint(0, -120), QPoint(), Qt::ShiftModifier));
  QCOMPARE(horizontal->value(), 0);
  QCOMPARE(vertical->value(), noOverflowTop);
}

namespace {
const QString c_concealTypingSource =
    QStringLiteral("**Bold text** *Italic text* ***Bold and italic text*** "
                   "~~Strikethrough text~~ `Inline code` $f(x)=y$ ");

static QSharedPointer<MarkdownEditorConfig> makeConcealConfig(bool p_vi = false) {
  auto textConfig = QSharedPointer<TextEditorConfig>::create();
  textConfig->m_theme = QSharedPointer<Theme>::create(*TextEditorConfig::defaultTheme());
  textConfig->m_inputMode = p_vi ? InputMode::ViMode : InputMode::NormalMode;
  textConfig->m_lineNumberType = VTextEditor::LineNumberType::None;
  auto config = QSharedPointer<MarkdownEditorConfig>::create(textConfig);
  // The default theme is shared by unrelated fixtures. Never mutate that instance.
  auto &textStyle = textConfig->m_theme->editorStyle(Theme::Text);
  textStyle.m_fontFamily = QStringLiteral("Arial");
  textStyle.m_fontPointSize = 14;
  config->m_inplacePreviewSources = MarkdownEditorConfig::NoInplacePreview;
  config->m_autoFoldPreviewedBlocksEnabled = false;
  config->m_autoNumberOrderedListsEnabled = false;
  config->m_autoFormatTableSourceEnabled = false;
  return config;
}

static void waitForConcealPublication(Fixture &p_fixture) {
  auto highlighter = p_fixture.editor()->getHighlighter();
  QObject receiver;
  int publications = 0;
  // A fast BlockContext is insufficient. This signal is emitted only for a
  // full result matching the current source, including an empty range vector.
  QObject::connect(highlighter, &MarkdownHighlighter::concealRangesUpdated, &receiver,
                   [&publications](TimeStamp, const md::ConcealRanges &) { ++publications; });
  highlighter->updateHighlight();
  QTRY_VERIFY_WITH_TIMEOUT(publications > 0, 5000);
  // Full publication precedes the queued rehighlight/idle layout passes.
  QTest::qWait(100);
}

static void setConcealCursor(Fixture &p_fixture, int p_position) {
  QTextCursor cursor(p_fixture.editor()->document());
  cursor.setPosition(p_position);
  p_fixture.edit()->setTextCursor(cursor);
  // Deliberately synchronous: editing tests inspect invalidation before a parse.
}

static QImage renderConcealEditor(Fixture &p_fixture) {
  auto editor = p_fixture.editor();
  auto edit = p_fixture.edit();
  editor->setSpellCheckEnabled(false);
  if (!editor->isVisible()) {
    editor->resize(900, 480);
    editor->show();
    if (!QTest::qWaitForWindowExposed(editor)) {
      return QImage();
    }
  }
  // Preserve subsequent explicit sizes for wrapping and scrolling scenarios.
  editor->activateWindow();
  QApplication::setActiveWindow(editor);
  edit->setFocus();
  QTest::qWait(20);
  auto viewport = edit->viewport();
  const qreal dpr = viewport->devicePixelRatioF();
  QImage image(qCeil(viewport->width() * dpr), qCeil(viewport->height() * dpr),
               QImage::Format_ARGB32_Premultiplied);
  image.setDevicePixelRatio(dpr);
  image.fill(Qt::transparent);
  viewport->render(&image);
  return image;
}

static qreal concealConfigRangeWidth(Fixture &p_fixture, int p_start, int p_end) {
  auto doc = p_fixture.editor()->document();
  const auto block = doc->findBlock(p_start);
  doc->documentLayout()->blockBoundingRect(block);
  const auto line = block.layout()->lineForTextPosition(p_start - block.position());
  if (!line.isValid() || line.textStart() + line.textLength() < p_end - block.position()) {
    return -1;
  }
  return line.cursorToX(p_end - block.position()) - line.cursorToX(p_start - block.position());
}

static qreal concealConfigExpectedWidth(Fixture &p_fixture, int p_start, int p_end,
                                        const QString &p_display) {
  auto config = makeConcealConfig();
  *config->m_textEditorConfig = p_fixture.editor()->getConfig();
  config->m_textEditorConfig->m_theme =
      QSharedPointer<Theme>::create(*config->m_textEditorConfig->m_theme);
  config->m_textEditorConfig->m_inputMode = InputMode::NormalMode;
  config->m_concealRules.clear();
  const auto source = p_fixture.text();
  const auto displayed = source.left(p_start) + p_display + source.mid(p_end);
  qreal expected;
  {
    // Keep Markdown syntax fonts, font fallback and source context identical;
    // only the source spelling and automatic concealment differ.
    Fixture reference(displayed, -1, -1, config);
    renderConcealEditor(reference);
    waitForConcealPublication(reference);
    expected = concealConfigRangeWidth(reference, p_start, p_start + p_display.size());
  }
  p_fixture.editor()->activateWindow();
  p_fixture.edit()->setFocus();
  return expected;
}

static void concealConfigVerifyWidth(Fixture &p_fixture, int p_start, int p_end,
                                     const QString &p_display) {
  const qreal actual = concealConfigRangeWidth(p_fixture, p_start, p_end);
  const qreal expected = concealConfigExpectedWidth(p_fixture, p_start, p_end, p_display);
  QVERIFY2(qAbs(actual - expected) < 1.0,
           qPrintable(QStringLiteral("source [%1,%2): width %3, expected %4 for %5")
                          .arg(p_start)
                          .arg(p_end)
                          .arg(actual)
                          .arg(expected)
                          .arg(p_display)));
}

static QRectF concealConfigViewportRange(Fixture &p_fixture, int p_start, int p_end) {
  QTextCursor cursor(p_fixture.editor()->document());
  cursor.setPosition(p_start);
  const auto start = p_fixture.edit()->cursorRect(cursor);
  cursor.setPosition(p_end);
  const auto end = p_fixture.edit()->cursorRect(cursor);
  return QRectF(start.left(), start.top(), end.left() - start.left(), start.height());
}

static int concealConfigColorCount(const QImage &p_image, const QRectF &p_rect,
                                   const QColor &p_color, const QColor &p_background = QColor()) {
  const qreal dpr = p_image.devicePixelRatio();
  const auto pixels =
      QRect(QPoint(qCeil(p_rect.left() * dpr), qCeil(p_rect.top() * dpr)),
            QPoint(qCeil(p_rect.right() * dpr) - 1, qCeil(p_rect.bottom() * dpr) - 1))
          .intersected(p_image.rect());
  const int foreground[] = {p_color.red(), p_color.green(), p_color.blue()};
  const int background[] = {p_background.red(), p_background.green(), p_background.blue()};
  int strongest = 0;
  for (int channel = 1; channel < 3; ++channel) {
    if (qAbs(foreground[channel] - background[channel]) >
        qAbs(foreground[strongest] - background[strongest])) {
      strongest = channel;
    }
  }
  const int contrast = qAbs(foreground[strongest] - background[strongest]);
  int count = 0;
  for (int y = pixels.top(); !pixels.isEmpty() && y <= pixels.bottom(); ++y) {
    for (int x = pixels.left(); x <= pixels.right(); ++x) {
      const auto pixel = p_image.pixelColor(x, y);
      if (pixel == p_color) {
        ++count;
      } else if (p_background.isValid() && contrast > 0) {
        // Small glyphs may have no solid ink pixel. Subpixel antialiasing blends each
        // channel separately, but each must stay between the expected ink and background.
        const int sample[] = {pixel.red(), pixel.green(), pixel.blue()};
        bool matches = qAbs(sample[strongest] - background[strongest]) >= contrast * 0.1;
        for (int channel = 0; matches && channel < 3; ++channel) {
          matches = sample[channel] >= qMin(foreground[channel], background[channel]) &&
                    sample[channel] <= qMax(foreground[channel], background[channel]);
        }
        count += matches;
      }
    }
  }
  return count;
}

static QSharedPointer<Theme> concealConfigTheme(const QColor &p_foreground = QColor(),
                                                const QColor &p_background = QColor()) {
  const QJsonObject text{{QStringLiteral("font-family"), QStringLiteral("Arial")},
                         {QStringLiteral("font-size"), 14},
                         {QStringLiteral("text-color"), QStringLiteral("#202020")},
                         {QStringLiteral("background-color"), QStringLiteral("#ffffff")}};
  QJsonObject editorStyles{{QStringLiteral("Text"), text}};
  if (p_foreground.isValid() || p_background.isValid()) {
    QJsonObject concealed;
    if (p_foreground.isValid()) {
      concealed.insert(QStringLiteral("text-color"), p_foreground.name());
    }
    if (p_background.isValid()) {
      concealed.insert(QStringLiteral("background-color"), p_background.name());
    }
    editorStyles.insert(QStringLiteral("ConcealedText"), concealed);
  }
  const QJsonObject json{
      {QStringLiteral("metadata"),
       QJsonObject{{QStringLiteral("type"), QStringLiteral("vtextedit")}}},
      {QStringLiteral("editor-styles"), editorStyles},
      {QStringLiteral("markdown-syntax-styles"),
       QJsonObject{{QStringLiteral("LINK"),
                    QJsonObject{{QStringLiteral("text-color"), QStringLiteral("#174db5")}}},
                   {QStringLiteral("IMAGE"),
                    QJsonObject{{QStringLiteral("text-color"), QStringLiteral("#773388")}}},
                   {QStringLiteral("REFERENCE"),
                    QJsonObject{{QStringLiteral("text-color"), QStringLiteral("#946000")}}}}}};
  return Theme::createThemeFromContent(
      QString::fromUtf8(QJsonDocument(json).toJson(QJsonDocument::Compact)));
}

static void concealConfigSaveImage(const QImage &p_image, const QString &p_name) {
  const auto path = qEnvironmentVariable("VTE_CONCEAL_TEST_IMAGE_DIR");
  if (path.isEmpty()) {
    return;
  }
  QVERIFY(QDir().mkpath(path));
  QVERIFY(p_image.save(QDir(path).filePath(p_name), "PNG"));
}
} // namespace

void TestMarkdownEditor::testMarkBackgroundOnCursorLine_data() {
  QTest::addColumn<bool>("conceal");
  QTest::newRow("ordinary-source") << false;
  QTest::newRow("concealed-source-and-url") << true;
}

void TestMarkdownEditor::testMarkBackgroundOnCursorLine() {
  QFETCH(bool, conceal);
  const QColor markBackground(QStringLiteral("#ffee52"));
  const QColor cursorBackground(QStringLiteral("#c8d8f8"));
  const QColor cursorForeground(QStringLiteral("#162c52"));
  const QColor compactBackground(QStringLiteral("#d4f0de"));
  const QColor compactForeground(QStringLiteral("#2352a7"));
  const QColor overlayBackground(QStringLiteral("#ee88cc"));
  const QJsonObject json{
      {QStringLiteral("metadata"),
       QJsonObject{{QStringLiteral("type"), QStringLiteral("vtextedit")}}},
      {QStringLiteral("editor-styles"),
       QJsonObject{{QStringLiteral("Text"),
                    QJsonObject{{QStringLiteral("font-family"), QStringLiteral("Arial")},
                                {QStringLiteral("font-size"), 14},
                                {QStringLiteral("text-color"), QStringLiteral("#202020")},
                                {QStringLiteral("background-color"), QStringLiteral("#ffffff")}}},
                   {QStringLiteral("CursorLine"),
                    QJsonObject{{QStringLiteral("background-color"), cursorBackground.name()},
                                {QStringLiteral("text-color"), cursorForeground.name()}}},
                   {QStringLiteral("ConcealedText"),
                    QJsonObject{{QStringLiteral("background-color"), compactBackground.name()},
                                {QStringLiteral("text-color"), compactForeground.name()}}}}},
      {QStringLiteral("markdown-syntax-styles"),
       QJsonObject{{QStringLiteral("MARK"),
                    QJsonObject{{QStringLiteral("background-color"), markBackground.name()}}}}}};
  auto config = makeConcealConfig();
  config->m_textEditorConfig->m_theme = Theme::createThemeFromContent(
      QString::fromUtf8(QJsonDocument(json).toJson(QJsonDocument::Compact)));
  QVERIFY(config->m_textEditorConfig->m_theme);
  if (conceal) {
    config->m_concealRules.set(MarkdownConcealElement::LinkUrl);
    config->m_concealRules.set(MarkdownConcealElement::MarkMarkers, MarkdownConcealHideSyntax{});
  } else {
    config->m_concealRules.clear();
  }
  const auto source =
      QStringLiteral("prefix [link](abcdefghijklmnopqrstuvwxyz) ==marked== suffix\nother line");
  const int markStart = source.indexOf(QStringLiteral("==marked=="));
  const int contentStart = markStart + 2;
  const int contentEnd = contentStart + 6;
  const int urlStart = source.indexOf(QStringLiteral("abcdefghijklmnopqrstuvwxyz"));
  const int urlEnd = urlStart + 26;
  Fixture f(source, -1, -1, config);
  QVERIFY(!renderConcealEditor(f).isNull());
  waitForConcealPublication(f);
  auto *doc = f.editor()->document();
  doc->clearUndoRedoStacks();
  doc->setModified(false);

  // Off-line, revealed, and re-concealed while the caret remains in the same block.
  for (int position : {int(source.size()), contentStart + 2, 2}) {
    setConcealCursor(f, position);
    const auto image = renderConcealEditor(f);
    QVERIFY(concealConfigColorCount(image, concealConfigViewportRange(f, contentStart, contentEnd),
                                    markBackground) > 10);
    const bool activeLine = position < f.blockEnd(0);
    if (activeLine) {
      QVERIFY(concealConfigColorCount(image, concealConfigViewportRange(f, 0, 6),
                                      cursorBackground) > 10);
    }
    const qreal markerWidth = concealConfigRangeWidth(f, markStart, contentStart);
    if (conceal && position != contentStart + 2) {
      QVERIFY(qAbs(markerWidth) < 0.1);
    } else {
      QVERIFY(markerWidth > 1);
    }
    if (conceal) {
      for (const auto &part :
           {qMakePair(urlStart, urlStart + 5), qMakePair(urlStart + 5, urlEnd - 12),
            qMakePair(urlEnd - 12, urlEnd)}) {
        const auto rect = concealConfigViewportRange(f, part.first, part.second);
        QVERIFY(concealConfigColorCount(image, rect, compactBackground) > 10);
        QVERIFY(concealConfigColorCount(image, rect,
                                        activeLine ? cursorForeground : compactForeground,
                                        compactBackground) > 0);
      }
    }
  }

  // Real text selection must still win, with unselected marked text retaining yellow.
  QTextCursor selection(doc);
  selection.setPosition(contentStart);
  selection.setPosition(contentStart + 3, QTextCursor::KeepAnchor);
  f.edit()->setTextCursor(selection);
  auto image = renderConcealEditor(f);
  const auto selectionBackground = f.edit()->palette().color(QPalette::Active, QPalette::Highlight);
  QVERIFY(concealConfigColorCount(image,
                                  concealConfigViewportRange(f, contentStart, contentStart + 3),
                                  selectionBackground) > 10);
  QVERIFY(concealConfigColorCount(image,
                                  concealConfigViewportRange(f, contentStart + 3, contentEnd),
                                  markBackground) > 10);

  // A non-cursor full-width overlay retains normal overlay precedence.
  setConcealCursor(f, 2);
  auto extras = f.edit()->extraSelections();
  QTextEdit::ExtraSelection overlay;
  overlay.cursor = f.edit()->textCursor();
  overlay.format.setProperty(QTextFormat::FullWidthSelection, true);
  overlay.format.setBackground(overlayBackground);
  extras.append(overlay);
  f.edit()->setExtraSelections(extras);
  image = renderConcealEditor(f);
  const auto markedRect = concealConfigViewportRange(f, contentStart, contentEnd);
  QVERIFY(concealConfigColorCount(image, markedRect, overlayBackground) > 10);
  QCOMPARE(concealConfigColorCount(image, markedRect, markBackground), 0);
  QCOMPARE(f.text(), source);
  QVERIFY(!doc->isModified());
  QVERIFY(!doc->isUndoAvailable());
}

void TestMarkdownEditor::testWhitespaceHighlightSkipsLineBreaks() {
  auto config = makeConfig();
  config->m_textEditorConfig->m_highlightWhitespace = true;
  Fixture f(QString(), 0, 0, config);
  f.editor()->show();
  QTest::keyClicks(f.edit(), "line words");
  f.pressReturn();
  f.pressReturn();
  f.pressReturn();

  // Include real whitespace so the check waits for the delayed highlights to appear.
  f.edit()->insertPlainText(QStringLiteral("a\tb  \nend\t\nlast"));
  const auto highlightedText = [&f]() {
    QStringList matches;
    for (const auto &selection : f.edit()->extraSelections()) {
      if (selection.cursor.hasSelection()) {
        matches.append(selection.cursor.selectedText());
      }
    }
    matches.sort();
    return matches;
  };
  QTRY_COMPARE(highlightedText(),
               QStringList({QStringLiteral("\t"), QStringLiteral("\t"), QStringLiteral("  ")}));
}

void TestMarkdownEditor::testConcealHoverToolTip() {
  // HTML src can contain literal markup and repeated spaces: neither may be interpreted
  // or collapsed by the tooltip's rich-text renderer.
  const auto destination = QStringLiteral("abc  defghijklmnopqrstuvwxyz<b>&amp;");
  const auto source = QStringLiteral("prefix <img src=\"%1\" alt=\"offline\">\n\ncursor elsewhere")
                          .arg(destination);
  auto config = makeConcealConfig();
  config->m_concealRules.set(MarkdownConcealElement::ImageUrl);
  Fixture f(source, -1, -1, config);
  f.editor()->setSpellCheckEnabled(false);
  f.editor()->resize(900, 480);
  f.editor()->show();
  QVERIFY(QTest::qWaitForWindowExposed(f.editor()));
  waitForConcealPublication(f);

  struct ToolTipCleanup {
    ~ToolTipCleanup() { QToolTip::hideText(); }
  } cleanup;

  auto cursor = f.edit()->textCursor();
  cursor.movePosition(QTextCursor::PreviousWord, QTextCursor::KeepAnchor);
  f.edit()->setTextCursor(cursor);
  const int start = source.indexOf(destination);
  const int end = start + destination.size();
  const int revision = f.editor()->document()->revision();
  const auto block = f.editor()->document()->findBlock(start);
  f.editor()->document()->documentLayout()->blockBoundingRect(block);
  const auto compactRect = concealConfigViewportRange(f, start, end);
  auto viewport = f.edit()->viewport();
  const auto hover = [viewport](const QPoint &p_point) {
    QHelpEvent event(QEvent::ToolTip, p_point, viewport->mapToGlobal(p_point));
    QApplication::sendEvent(viewport, &event);
  };
  // Hover the retained prefix, the concealed marker, and the retained suffix.
  // Sample the suffix strictly before the last character so fractional-width
  // glyph rounding cannot land outside the final character's bounding box.
  for (const auto &point : {concealConfigViewportRange(f, start, start + 5).center(),
                            concealConfigViewportRange(f, start + 5, end - 12).center(),
                            concealConfigViewportRange(f, end - 12, end - 1).center()}) {
    QToolTip::hideText();
    QTRY_VERIFY(QToolTip::text().isEmpty());
    hover(point.toPoint());
    QTextDocument tooltip;
    tooltip.setHtml(QToolTip::text());
    QCOMPARE(tooltip.toPlainText(), destination);
    QCOMPARE(f.text(), source);
    QCOMPARE(f.editor()->document()->revision(), revision);
    QCOMPARE(f.edit()->textCursor().position(), cursor.position());
    QCOMPARE(f.edit()->textCursor().anchor(), cursor.anchor());
    QCOMPARE(concealConfigViewportRange(f, start, end), compactRect);
  }

  hover(QPoint(viewport->width() - 5, qRound(compactRect.center().y())));
  QTRY_VERIFY(QToolTip::text().isEmpty());

  setConcealCursor(f, start + 5);
  f.editor()->document()->documentLayout()->blockBoundingRect(block);
  hover(concealConfigViewportRange(f, start + 5, start + 6).center().toPoint());
  QTRY_VERIFY(QToolTip::text().isEmpty());
}

void TestMarkdownEditor::testConcealMarkdownConfig() {
  const auto compact = QStringLiteral("abcde\u00b7\u00b7\u00b7opqrstuvwxyz");
  const auto alphabet = QStringLiteral("abcdefghijklmnopqrstuvwxyz");
  struct ThresholdCase {
    QString m_payload;
    QString m_display;
    int m_threshold;
  };
  const auto combining = QStringLiteral("e\u0301");
  const auto supplementary = QStringLiteral("\U0001f600");
  const auto dots = QStringLiteral("\u00b7\u00b7\u00b7");
  const ThresholdCase cases[] = {
      {alphabet.left(20), alphabet.left(20), 20},
      {alphabet.left(21), QStringLiteral("abcde") + dots + QStringLiteral("jklmnopqrstu"), 20},
      // UTF-16 length and code-point length must not substitute for graphemes.
      {combining.repeated(20), combining.repeated(20), 20},
      {combining.repeated(21), combining.repeated(5) + dots + combining.repeated(12), 20},
      {supplementary.repeated(20), supplementary.repeated(20), 20},
      {supplementary.repeated(21), supplementary.repeated(5) + dots + supplementary.repeated(12),
       20},
      {alphabet.left(19), alphabet.left(19), 0},
      {alphabet.left(20), alphabet.left(20), 0},
      {alphabet.left(21), QStringLiteral("abcde") + dots + QStringLiteral("jklmnopqrstu"), 0},
      {combining.repeated(20), combining.repeated(20), -7},
      {combining.repeated(21), combining.repeated(5) + dots + combining.repeated(12), -7}};
  for (const auto &item : cases) {
    auto config = makeConcealConfig();
    config->m_concealRules.set(MarkdownConcealElement::LinkUrl,
                               MarkdownConcealShortenDestination{item.m_threshold});
    const auto source = QStringLiteral("[x](") + item.m_payload + QStringLiteral(") tail\noutside");
    Fixture fixture(source, 1, 0, config);
    QVERIFY(!renderConcealEditor(fixture).isNull());
    waitForConcealPublication(fixture);
    concealConfigVerifyWidth(fixture, 4, 4 + item.m_payload.size(), item.m_display);
    QCOMPARE(fixture.text(), source);
    QVERIFY(!fixture.editor()->document()->isUndoAvailable());
    QVERIFY(!fixture.editor()->document()->isRedoAvailable());
  }

  auto config = makeConcealConfig();
  const auto source = QStringLiteral("[link](") + alphabet + QStringLiteral(") tail\n\n![image](") +
                      alphabet + QStringLiteral(") tail\n\n[ref]: ") + alphabet +
                      QStringLiteral(" \"title\"\n\n[use][ref]\n\noutside");
  Fixture fixture(source, -1, -1, config);
  QVERIFY(!renderConcealEditor(fixture).isNull());
  auto doc = fixture.editor()->document();
  // Preserve real undo AND redo history through all loaded-document reconfiguration.
  auto cursor = fixture.edit()->textCursor();
  cursor.beginEditBlock();
  cursor.insertText(QStringLiteral(" retained"));
  cursor.endEditBlock();
  cursor.beginEditBlock();
  cursor.insertText(QStringLiteral(" undone"));
  cursor.endEditBlock();
  fixture.edit()->undo();
  setConcealCursor(fixture, doc->characterCount() - 1);
  waitForConcealPublication(fixture);
  QVERIFY(doc->isUndoAvailable());
  QVERIFY(doc->isRedoAvailable());
  const auto preservedSource = fixture.text();
  const int characterCount = doc->characterCount();
  const int undoSteps = doc->availableUndoSteps();
  const int redoSteps = doc->availableRedoSteps();
  const bool modified = doc->isModified();
  QVector<int> sourceRevisions;
  for (auto block = doc->begin(); block.isValid(); block = block.next()) {
    sourceRevisions.append(block.revision());
  }
  auto verifySourceUnchanged = [&]() {
    QCOMPARE(fixture.text(), preservedSource);
    QCOMPARE(doc->characterCount(), characterCount);
    QCOMPARE(doc->availableUndoSteps(), undoSteps);
    QCOMPARE(doc->availableRedoSteps(), redoSteps);
    QCOMPARE(doc->isModified(), modified);
    QVector<int> current;
    for (auto block = doc->begin(); block.isValid(); block = block.next()) {
      current.append(block.revision());
    }
    // QTextDocument::revision also counts explicit syntax rehighlighting.
    QCOMPARE(current, sourceRevisions);
  };
  struct KindCase {
    MarkdownConcealElement m_kind;
    int m_start;
  };
  const KindCase kinds[] = {
      {MarkdownConcealElement::LinkUrl, static_cast<int>(source.indexOf(alphabet))},
      {MarkdownConcealElement::ImageUrl,
       static_cast<int>(source.indexOf(alphabet, source.indexOf(alphabet) + 1))},
      {MarkdownConcealElement::ReferenceUrl, static_cast<int>(source.lastIndexOf(alphabet))}};
  // Without opt-in, every authored destination remains fully visible.
  for (const auto &item : kinds) {
    concealConfigVerifyWidth(fixture, item.m_start, item.m_start + alphabet.size(), alphabet);
    config->m_concealRules.set(item.m_kind);
  }
  fixture.editor()->setConfig(config);
  waitForConcealPublication(fixture);
  verifySourceUnchanged();
  const auto all = config->m_concealRules;
  // Opt-in shortens destinations, not labels/titles.
  for (const auto &item : kinds) {
    concealConfigVerifyWidth(fixture, item.m_start, item.m_start + alphabet.size(), compact);
  }
  for (const auto &disabled : kinds) {
    config->m_concealRules = all;
    config->m_concealRules.remove(disabled.m_kind);
    fixture.editor()->setConfig(config);
    waitForConcealPublication(fixture);
    for (const auto &item : kinds) {
      concealConfigVerifyWidth(fixture, item.m_start, item.m_start + alphabet.size(),
                               item.m_kind == disabled.m_kind ? alphabet : compact);
    }
    verifySourceUnchanged();
  }
  config->m_concealRules.clear();
  fixture.editor()->setConfig(config);
  // Clearing is synchronous; no parse or source edit is needed to disable it.
  for (const auto &item : kinds) {
    concealConfigVerifyWidth(fixture, item.m_start, item.m_start + alphabet.size(), alphabet);
  }
  waitForConcealPublication(fixture);
  verifySourceUnchanged();
  config->m_concealRules = all;
  for (int threshold : {26, 25}) {
    for (const auto &kind : kinds) {
      config->m_concealRules.set(kind.m_kind, MarkdownConcealShortenDestination{threshold});
    }
    fixture.editor()->setConfig(config);
    waitForConcealPublication(fixture);
    for (const auto &item : kinds) {
      concealConfigVerifyWidth(fixture, item.m_start, item.m_start + alphabet.size(),
                               threshold == 26 ? alphabet : compact);
    }
    verifySourceUnchanged();
  }

  const QColor firstForeground(QStringLiteral("#ce1464"));
  const QColor firstBackground(QStringLiteral("#e0fbd5"));
  const QColor secondForeground(QStringLiteral("#147a42"));
  const QColor secondBackground(QStringLiteral("#fbd5ed"));
  const int start = kinds[0].m_start;
  const int end = start + alphabet.size();
  const QPair<QColor, QColor> styles[] = {{firstForeground, firstBackground},
                                          {secondForeground, secondBackground}};
  for (const auto &style : styles) {
    config->m_textEditorConfig->m_theme = concealConfigTheme(style.first, style.second);
    QVERIFY(config->m_textEditorConfig->m_theme);
    fixture.editor()->setConfig(config);
    waitForConcealPublication(fixture);
    const auto image = renderConcealEditor(fixture);
    QVERIFY(!image.isNull());
    concealConfigVerifyWidth(fixture, start, end, compact);
    // Inspect each retained end AND the dots, not merely a colored overlay elsewhere.
    for (const auto &part :
         {qMakePair(start, start + 5), qMakePair(start + 5, end - 12), qMakePair(end - 12, end)}) {
      const auto rect = concealConfigViewportRange(fixture, part.first, part.second);
      QVERIFY(rect.width() > 0);
      QVERIFY(concealConfigColorCount(image, rect, style.first, style.second) > 0);
      QVERIFY(concealConfigColorCount(image, rect, style.second) > 0);
      if (style.first == secondForeground) {
        QCOMPARE(concealConfigColorCount(image, rect, firstForeground), 0);
        QCOMPARE(concealConfigColorCount(image, rect, firstBackground), 0);
      }
    }
    verifySourceUnchanged();
  }
  concealConfigSaveImage(renderConcealEditor(fixture), QStringLiteral("conceal-config-styled.png"));
  setConcealCursor(fixture, start);
  auto revealed = renderConcealEditor(fixture);
  concealConfigVerifyWidth(fixture, start, end, alphabet);
  const QColor sourceForeground(QStringLiteral("#174db5"));
  auto rect = concealConfigViewportRange(fixture, start, end);
  QVERIFY(concealConfigColorCount(revealed, rect, sourceForeground, QColor(Qt::white)) > 0);
  QCOMPARE(concealConfigColorCount(revealed, rect, secondBackground), 0);
  setConcealCursor(fixture, doc->characterCount() - 1);

  // A real custom theme omitting ConcealedText inherits source syntax color;
  // neither a previous theme's overlay nor a conceal-specific background survives.
  config->m_textEditorConfig->m_theme = concealConfigTheme();
  QVERIFY(config->m_textEditorConfig->m_theme);
  fixture.editor()->setConfig(config);
  waitForConcealPublication(fixture);
  const auto omitted = renderConcealEditor(fixture);
  QVERIFY(!omitted.isNull());
  concealConfigVerifyWidth(fixture, start, end, compact);
  for (const auto &part :
       {qMakePair(start, start + 5), qMakePair(start + 5, end - 12), qMakePair(end - 12, end)}) {
    rect = concealConfigViewportRange(fixture, part.first, part.second);
    QVERIFY(concealConfigColorCount(omitted, rect, sourceForeground, QColor(Qt::white)) > 0);
    QVERIFY(concealConfigColorCount(omitted, rect, QColor(Qt::white)) > 0);
    QCOMPARE(concealConfigColorCount(omitted, rect, secondForeground), 0);
    QCOMPARE(concealConfigColorCount(omitted, rect, secondBackground), 0);
  }
  verifySourceUnchanged();
  // History still performs the authored edits, not any display transformation.
  fixture.edit()->redo();
  QCOMPARE(fixture.text(), preservedSource + QStringLiteral(" undone"));
  fixture.edit()->undo();
  QCOMPARE(fixture.text(), preservedSource);
  fixture.edit()->undo();
  QCOMPARE(fixture.text(), source);
}

void TestMarkdownEditor::testConcealPresets() {
  const QString url = QStringLiteral("abcdefghijklmnopqrstuvwxyz");
  const QString compact = QStringLiteral("abcde\u00b7\u00b7\u00b7opqrstuvwxyz");
  struct Marker {
    QString opening;
    QString body;
    QString closing;
    int start = 0;
  };
  QVector<Marker> markers{
      {QStringLiteral("### "), QStringLiteral("Heading"), QStringLiteral(" ###")},
      {QStringLiteral("*"), QStringLiteral("italic"), QStringLiteral("*")},
      {QStringLiteral("**"), QStringLiteral("bold"), QStringLiteral("**")},
      {QStringLiteral("~~"), QStringLiteral("strike"), QStringLiteral("~~")},
      {QStringLiteral("=="), QStringLiteral("mark"), QStringLiteral("==")},
      {QStringLiteral("`"), QStringLiteral("code"), QStringLiteral("`")},
      {QStringLiteral("$"), QStringLiteral("x + y"), QStringLiteral("$")}};
  QString source;
  for (auto &marker : markers) {
    marker.start = source.size();
    source += marker.opening + marker.body + marker.closing + QStringLiteral("\n\n");
  }
  const int link = source.size();
  source +=
      QStringLiteral("[label](%1)\n\n![image](%1)\n\n<img src=\"%1\">\n\n[ref]: %1\n\noutside")
          .arg(url);
  const int linkUrl = source.indexOf(url, link);
  const int imageUrl = source.indexOf(url, linkUrl + url.size());
  const int htmlUrl = source.indexOf(url, imageUrl + url.size());
  const int referenceUrl = source.indexOf(url, htmlUrl + url.size());
  auto config = makeConcealConfig();
  config->m_concealRules.set(MarkdownConcealElement::StrongMarkers, MarkdownConcealHideSyntax{});
  config->m_concealRules.set(MarkdownConcealElement::ImageUrl,
                             MarkdownConcealShortenDestination{0, 1, 2, QStringLiteral("<>")});
  Fixture f(source, -1, -1, config);
  QVERIFY(!renderConcealEditor(f).isNull());
  waitForConcealPublication(f);
  concealConfigVerifyWidth(f, imageUrl, imageUrl + url.size(), QStringLiteral("a<>yz"));
  auto *doc = f.editor()->document();
  auto cursor = f.edit()->textCursor();
  cursor.beginEditBlock();
  cursor.insertText(QStringLiteral(" retained"));
  cursor.endEditBlock();
  cursor.beginEditBlock();
  cursor.insertText(QStringLiteral(" undone"));
  cursor.endEditBlock();
  f.edit()->undo();
  cursor = f.edit()->textCursor();
  cursor.movePosition(QTextCursor::End);
  cursor.movePosition(QTextCursor::PreviousWord, QTextCursor::KeepAnchor);
  f.edit()->setTextCursor(cursor);
  const auto savedSelection = f.edit()->textCursor();
  const QString savedSource = f.text();
  const int undoSteps = doc->availableUndoSteps(), redoSteps = doc->availableRedoSteps();
  const bool modified = doc->isModified();
  QVERIFY(doc->isUndoAvailable());
  QVERIFY(doc->isRedoAvailable());
  const auto verifySource = [&]() {
    QCOMPARE(f.text(), savedSource);
    QCOMPARE(doc->isModified(), modified);
    QCOMPARE(doc->availableUndoSteps(), undoSteps);
    QCOMPARE(doc->availableRedoSteps(), redoSteps);
  };
  for (auto preset : {MarkdownConcealPreset::Aggressive, MarkdownConcealPreset::Moderate,
                      MarkdownConcealPreset::Passive, MarkdownConcealPreset::Moderate,
                      MarkdownConcealPreset::Aggressive}) {
    config->m_concealRules.setPreset(preset);
    f.editor()->setConfig(config);
    waitForConcealPublication(f);
    QCOMPARE(f.edit()->textCursor().position(), savedSelection.position());
    QCOMPARE(f.edit()->textCursor().anchor(), savedSelection.anchor());
    const bool aggressive = preset == MarkdownConcealPreset::Aggressive;
    const bool passive = preset == MarkdownConcealPreset::Passive;
    for (const auto &marker : markers) {
      const int body = marker.start + marker.opening.size();
      const int closing = body + marker.body.size();
      const int end = closing + marker.closing.size();
      const auto verifyMarkers = [&](bool p_hidden) {
        if (p_hidden) {
          QVERIFY(qAbs(concealConfigRangeWidth(f, marker.start, body)) < 0.1);
          QVERIFY(qAbs(concealConfigRangeWidth(f, closing, end)) < 0.1);
        } else {
          QVERIFY(concealConfigRangeWidth(f, marker.start, body) > 1);
          QVERIFY(concealConfigRangeWidth(f, closing, end) > 1);
        }
      };
      // Moderate conceals away from the group, but reveals both markers throughout
      // its content and at either side of each marker. Passive never conceals them.
      setConcealCursor(f, savedSelection.position());
      verifyMarkers(!passive);
      for (int position : {marker.start, marker.start + 1, body, body + 1, closing, end - 1, end}) {
        setConcealCursor(f, position);
        if (!aggressive) {
          QCOMPARE(f.edit()->textCursor().position(), position);
        }
        verifyMarkers(aggressive);
        setConcealCursor(f, savedSelection.position());
        verifyMarkers(!passive);
      }
    }
    f.edit()->setTextCursor(savedSelection);
    if (!passive) {
      QVERIFY(qAbs(concealConfigRangeWidth(f, link, link + 1)) < 0.1);
      QVERIFY(qAbs(concealConfigRangeWidth(f, linkUrl, linkUrl + url.size())) < 0.1);
    } else {
      QVERIFY(concealConfigRangeWidth(f, link, link + 1) > 1);
      concealConfigVerifyWidth(f, linkUrl, linkUrl + url.size(), compact);
    }
    setConcealCursor(f, link + 2);
    QVERIFY(concealConfigRangeWidth(f, link, link + 1) > 1);
    concealConfigVerifyWidth(f, linkUrl, linkUrl + url.size(), passive ? compact : url);
    for (int start : {linkUrl, imageUrl, htmlUrl, referenceUrl}) {
      setConcealCursor(f, start + 1);
      concealConfigVerifyWidth(f, start, start + url.size(), url);
    }
    f.edit()->setTextCursor(savedSelection);
    for (int start : {imageUrl, htmlUrl, referenceUrl}) {
      concealConfigVerifyWidth(f, start, start + url.size(), compact);
    }
    verifySource();
    // Per-kind overrides remain supported, but the next preset must reset their options.
    config->m_concealRules.set(MarkdownConcealElement::ReferenceUrl,
                               MarkdownConcealShortenDestination{0, 1, 2, QStringLiteral("<>")});
    f.editor()->setConfig(config);
    waitForConcealPublication(f);
    concealConfigVerifyWidth(f, referenceUrl, referenceUrl + url.size(), QStringLiteral("a<>yz"));
    verifySource();
  }
  config->m_concealRules.clear();
  f.editor()->setConfig(config);
  waitForConcealPublication(f);
  for (const auto &marker : markers) {
    QVERIFY(concealConfigRangeWidth(f, marker.start, marker.start + marker.opening.size()) > 1);
  }
  for (int start : {linkUrl, imageUrl, htmlUrl, referenceUrl}) {
    concealConfigVerifyWidth(f, start, start + url.size(), url);
  }
  QCOMPARE(f.edit()->textCursor().position(), savedSelection.position());
  QCOMPARE(f.edit()->textCursor().anchor(), savedSelection.anchor());
  verifySource();
  f.edit()->redo();
  QCOMPARE(f.text(), savedSource + QStringLiteral(" undone"));
  f.edit()->undo();
  QCOMPARE(f.text(), savedSource);
}

void TestMarkdownEditor::testConcealEmptyElements_data() {
  QTest::addColumn<QString>("element");
  QTest::addColumn<int>("kind");
  const auto add = [](const char *p_name, const QString &p_element, MarkdownConcealElement p_kind) {
    QTest::newRow(p_name) << p_element << int(p_kind);
  };
  add("heading-space", QStringLiteral("# "), MarkdownConcealElement::HeadingMarkers);
  add("heading-bare", QStringLiteral("###"), MarkdownConcealElement::HeadingMarkers);
  add("heading-closing", QStringLiteral("###   ###"), MarkdownConcealElement::HeadingMarkers);
  add("heading-unicode", QStringLiteral("# \u2003"), MarkdownConcealElement::HeadingMarkers);
  add("link-empty", QStringLiteral("[](https://aa.com)"), MarkdownConcealElement::LinkSyntax);
  add("link-in-paragraph", QStringLiteral("before [](https://aa.com) after"),
      MarkdownConcealElement::LinkSyntax);
  add("link-whitespace", QStringLiteral("[ \t\u2003](https://aa.com)"),
      MarkdownConcealElement::LinkSyntax);
  add("code-whitespace", QStringLiteral("` \t `"), MarkdownConcealElement::InlineCodeMarkers);
}

void TestMarkdownEditor::testConcealEmptyElements() {
  QFETCH(QString, element);
  QFETCH(int, kind);
  const QString source = element + QStringLiteral("\n\noutside");
  for (bool persistent : {false, true}) {
    auto config = makeConcealConfig();
    config->m_concealRules.set(static_cast<MarkdownConcealElement>(kind),
                               MarkdownConcealHideSyntax{persistent});
    Fixture f(source, -1, -1, config);
    QVERIFY(!renderConcealEditor(f).isNull());
    waitForConcealPublication(f);
    auto *doc = f.editor()->document();
    const int revision = doc->revision();
    for (int position : {int(source.size()), 0, int(element.size()), int(source.size())}) {
      setConcealCursor(f, position);
      QCOMPARE(f.edit()->textCursor().position(), position);
      concealConfigVerifyWidth(f, 0, element.size(), element);
    }
    QCOMPARE(f.text(), source);
    QCOMPARE(doc->revision(), revision);
    QVERIFY(!doc->isUndoAvailable());
  }
}

void TestMarkdownEditor::testConcealEmptyBodyEdits() {
  auto config = makeConcealConfig();
  config->m_concealRules.set(MarkdownConcealElement::HeadingMarkers,
                             MarkdownConcealHideSyntax{true});
  Fixture f(QStringLiteral("# \n\noutside"), -1, -1, config);
  QVERIFY(!renderConcealEditor(f).isNull());
  waitForConcealPublication(f);
  QVERIFY(concealConfigRangeWidth(f, 0, 2) > 1);
  setConcealCursor(f, 2);
  QTest::keyClicks(f.edit(), QStringLiteral("x"), Qt::NoModifier, 0);
  QVERIFY(qAbs(concealConfigRangeWidth(f, 0, 2)) < 0.1);
  f.select(0, 2, 0, 3);
  QTest::keyClicks(f.edit(), QStringLiteral(" "), Qt::NoModifier, 0);
  QCOMPARE(f.text(), QStringLiteral("#  \n\noutside"));
  QVERIFY(concealConfigRangeWidth(f, 0, 2) > 1);
  setConcealCursor(f, f.text().size());
  QVERIFY(concealConfigRangeWidth(f, 0, 2) > 1);
  waitForConcealPublication(f);
  QVERIFY(concealConfigRangeWidth(f, 0, 2) > 1);
  f.edit()->undo();
  QCOMPARE(f.text(), QStringLiteral("# x\n\noutside"));
  waitForConcealPublication(f);
  QVERIFY(qAbs(concealConfigRangeWidth(f, 0, 2)) < 0.1);
  f.edit()->redo();
  QCOMPARE(f.text(), QStringLiteral("#  \n\noutside"));
  waitForConcealPublication(f);
  QVERIFY(concealConfigRangeWidth(f, 0, 2) > 1);
}

void TestMarkdownEditor::testConcealSyntaxRules_data() {
  QTest::addColumn<int>("kind");
  QTest::addColumn<QString>("opening");
  QTest::addColumn<QString>("body");
  QTest::addColumn<QString>("closing");
  const auto add = [](const char *p_name, MarkdownConcealElement p_kind, const QString &p_opening,
                      const QString &p_body, const QString &p_closing) {
    QTest::newRow(p_name) << int(p_kind) << p_opening << p_body << p_closing;
  };
  add("emphasis", MarkdownConcealElement::EmphasisMarkers, QStringLiteral("_"),
      QStringLiteral("italic"), QStringLiteral("_"));
  add("strong", MarkdownConcealElement::StrongMarkers, QStringLiteral("**"), QStringLiteral("bold"),
      QStringLiteral("**"));
  add("strike", MarkdownConcealElement::StrikethroughMarkers, QStringLiteral("~~"),
      QStringLiteral("deleted"), QStringLiteral("~~"));
  add("mark", MarkdownConcealElement::MarkMarkers, QStringLiteral("=="), QStringLiteral("marked"),
      QStringLiteral("=="));
  add("code", MarkdownConcealElement::InlineCodeMarkers, QStringLiteral("``"),
      QStringLiteral("a ` b"), QStringLiteral("``"));
  add("link", MarkdownConcealElement::LinkSyntax, QStringLiteral("["), QStringLiteral("label"),
      QStringLiteral("](abcdefghijklmnopqrstuvwxyz \"title\")"));
  add("heading", MarkdownConcealElement::HeadingMarkers, QStringLiteral("### "),
      QStringLiteral("1.2 Heading"), QStringLiteral(" ###"));
  add("inline-formula", MarkdownConcealElement::InlineFormulaMarkers, QStringLiteral("$"),
      QStringLiteral("x + y"), QStringLiteral("$"));
  add("display-inline-formula", MarkdownConcealElement::InlineFormulaMarkers, QStringLiteral("$$"),
      QStringLiteral("x + y"), QStringLiteral("$$"));
}

void TestMarkdownEditor::testConcealSyntaxRules() {
  QFETCH(int, kind);
  QFETCH(QString, opening);
  QFETCH(QString, body);
  QFETCH(QString, closing);
  const auto source = opening + body + closing + QStringLiteral("\n\noutside");
  const int closingStart = opening.size() + body.size();
  const int elementEnd = closingStart + closing.size();
  auto config = makeConcealConfig();
  config->m_concealRules.clear();
  Fixture f(source, -1, -1, config);
  QVERIFY(!renderConcealEditor(f).isNull());
  waitForConcealPublication(f);
  QVERIFY(concealConfigRangeWidth(f, 0, opening.size()) > 1);
  QVERIFY(concealConfigRangeWidth(f, closingStart, elementEnd) > 1);
  auto *doc = f.editor()->document();
  doc->clearUndoRedoStacks();
  doc->setModified(false);
  config->m_concealRules.set(static_cast<MarkdownConcealElement>(kind),
                             MarkdownConcealHideSyntax{});
  f.editor()->setConfig(config);
  waitForConcealPublication(f);
  QVERIFY(qAbs(concealConfigRangeWidth(f, 0, opening.size())) < 0.1);
  QVERIFY(qAbs(concealConfigRangeWidth(f, closingStart, elementEnd)) < 0.1);
  QVERIFY(concealConfigRangeWidth(f, opening.size(), closingStart) > 1);

  // The visible interior and both source boundaries restore the complete group.
  for (int position : {0, int(opening.size() + 1), elementEnd}) {
    setConcealCursor(f, position);
    QVERIFY(concealConfigRangeWidth(f, 0, opening.size()) > 1);
    QVERIFY(concealConfigRangeWidth(f, closingStart, elementEnd) > 1);
    setConcealCursor(f, source.size());
    QVERIFY(qAbs(concealConfigRangeWidth(f, 0, opening.size())) < 0.1);
    QVERIFY(qAbs(concealConfigRangeWidth(f, closingStart, elementEnd)) < 0.1);
  }
  f.selectAll();
  QCOMPARE(f.edit()->selectedText().replace(QChar::ParagraphSeparator, QLatin1Char('\n')), source);
  QVERIFY(qAbs(concealConfigRangeWidth(f, 0, opening.size())) < 0.1);
  f.edit()->copy();
  QCOMPARE(QApplication::clipboard()->text(), source);
  QCOMPARE(f.text(), source);
  QVERIFY(!doc->isModified());
  QVERIFY(!doc->isUndoAvailable());
  config->m_concealRules.clear();
  f.editor()->setConfig(config);
  QVERIFY(concealConfigRangeWidth(f, 0, opening.size()) > 1);
  QVERIFY(concealConfigRangeWidth(f, closingStart, elementEnd) > 1);
  QCOMPARE(f.text(), source);
  QVERIFY(!doc->isUndoAvailable());
}

void TestMarkdownEditor::testPersistentConcealKinds_data() {
  QTest::addColumn<int>("kind");
  QTest::addColumn<QString>("opening");
  QTest::addColumn<QString>("closing");
  const auto add = [](const char *p_name, MarkdownConcealElement p_kind, const QString &p_opening,
                      const QString &p_closing) {
    QTest::newRow(p_name) << int(p_kind) << p_opening << p_closing;
  };
  add("heading", MarkdownConcealElement::HeadingMarkers, QStringLiteral("# "), QString());
  add("heading-closing", MarkdownConcealElement::HeadingMarkers, QStringLiteral("### "),
      QStringLiteral(" ###"));
  add("strong", MarkdownConcealElement::StrongMarkers, QStringLiteral("**"), QStringLiteral("**"));
  add("emphasis", MarkdownConcealElement::EmphasisMarkers, QStringLiteral("*"),
      QStringLiteral("*"));
  add("code", MarkdownConcealElement::InlineCodeMarkers, QStringLiteral("`"), QStringLiteral("`"));
  add("math", MarkdownConcealElement::InlineFormulaMarkers, QStringLiteral("$"),
      QStringLiteral("$"));
  add("double-math", MarkdownConcealElement::InlineFormulaMarkers, QStringLiteral("$$"),
      QStringLiteral("$$"));
  add("mark", MarkdownConcealElement::MarkMarkers, QStringLiteral("=="), QStringLiteral("=="));
  add("strike", MarkdownConcealElement::StrikethroughMarkers, QStringLiteral("~~"),
      QStringLiteral("~~"));
}

void TestMarkdownEditor::testPersistentConcealKinds() {
  QFETCH(int, kind);
  QFETCH(QString, opening);
  QFETCH(QString, closing);
  auto config = makeConcealConfig();
  config->m_concealRules.set(static_cast<MarkdownConcealElement>(kind),
                             MarkdownConcealHideSyntax{true});
  const QString suffix = QStringLiteral("\n\noutside");
  const QString source = opening + QStringLiteral("body") + closing + suffix;
  const int begin = opening.size();
  const int end = begin + 4;
  Fixture f(source, -1, -1, config);
  QVERIFY(!renderConcealEditor(f).isNull());
  waitForConcealPublication(f);
  auto *doc = f.editor()->document();
  doc->clearUndoRedoStacks();
  doc->setModified(false);
  for (int position : {0, begin + 1, end, end + int(closing.size())}) {
    setConcealCursor(f, position);
    QVERIFY(qAbs(concealConfigRangeWidth(f, 0, begin)) < 0.1);
    if (!closing.isEmpty()) {
      QVERIFY(qAbs(concealConfigRangeWidth(f, end, end + closing.size())) < 0.1);
    }
  }
  QCOMPARE(f.text(), source);
  QVERIFY(!doc->isModified());
  QVERIFY(!doc->isUndoAvailable());
  setConcealCursor(f, begin);
  for (auto modifiers : {Qt::NoModifier, Qt::ShiftModifier}) {
    QTest::keyClick(f.edit(), Qt::Key_Backspace, modifiers, 0);
    QCOMPARE(f.text(), source);
    QCOMPARE(f.edit()->textCursor().position(), begin);
    QVERIFY(!doc->isUndoAvailable());
  }

  // Replacing a body is not empty-group cleanup, even before a fresh parse.
  QSignalSpy publications(f.editor()->getHighlighter(), &MarkdownHighlighter::concealRangesUpdated);
  QTextCursor replacement(doc);
  replacement.setPosition(begin);
  replacement.setPosition(end, QTextCursor::KeepAnchor);
  replacement.insertText(QStringLiteral("next"));
  QCOMPARE(f.text(), opening + QStringLiteral("next") + closing + suffix);
  QVERIFY(qAbs(concealConfigRangeWidth(f, 0, begin)) < 0.1);
  // The canonical selection endpoint crosses hidden closers. Typed replacement
  // must replace only the body, not consume those markers as ordinary source.
  f.select(0, begin, 0, end);
  QTest::keyClick(f.edit(), Qt::Key_N, Qt::NoModifier, 0);
  QCOMPARE(f.text(), opening + QStringLiteral("n") + closing + suffix);
  QVERIFY(qAbs(concealConfigRangeWidth(f, 0, begin)) < 0.1);
  QApplication::clipboard()->setText(QStringLiteral("paste"));
  f.select(0, begin, 0, begin + 1);
  f.edit()->paste();
  QCOMPARE(f.text(), opening + QStringLiteral("paste") + closing + suffix);
  QVERIFY(qAbs(concealConfigRangeWidth(f, 0, begin)) < 0.1);
  if (!closing.isEmpty()) {
    QVERIFY(qAbs(concealConfigRangeWidth(f, begin + 5, begin + 5 + closing.size())) < 0.1);
  }
  QCOMPARE(publications.count(), 0);
  waitForConcealPublication(f);
  doc->clearUndoRedoStacks();
  const QString replaced = f.text();
  f.select(0, begin, 0, begin + 5);
  QTest::keyClick(f.edit(), Qt::Key_Backspace, Qt::NoModifier, 0);
  QCOMPARE(f.text(), suffix);
  f.edit()->undo();
  QCOMPARE(f.text(), replaced);
  QVERIFY(!doc->isUndoAvailable());
  QVERIFY(doc->isRedoAvailable());
  // Idle publication must not replay cleanup into the undo-restored body or clear redo.
  waitForConcealPublication(f);
  QCOMPARE(f.text(), replaced);
  QVERIFY(doc->isRedoAvailable());
  f.edit()->redo();
  QCOMPARE(f.text(), suffix);
  QVERIFY(!doc->isRedoAvailable());
}

void TestMarkdownEditor::testPersistentConcealNavigation() {
  auto config = makeConcealConfig();
  config->m_concealRules.set(MarkdownConcealElement::StrongMarkers,
                             MarkdownConcealHideSyntax{true});
  const QString source = QStringLiteral("**bold**a");
  Fixture f(source, -1, -1, config);
  QVERIFY(!renderConcealEditor(f).isNull());
  waitForConcealPublication(f);
  auto *edit = f.edit();
  for (int position : {0, 1, 2, 6, 7, 8, 9}) {
    setConcealCursor(f, position);
    QCOMPARE(edit->textCursor().position(), position < 3    ? 2
                                            : position == 6 ? 6
                                            : position < 9  ? 8
                                                            : 9);
  }
  const QList<int> positions{2, 3, 4, 5, 6, 9};
  for (int repetition = 0; repetition < 2; ++repetition) {
    for (int i = positions.size() - 2; i >= 0; --i) {
      QTest::keyClick(edit, Qt::Key_Left, Qt::NoModifier, 0);
      QCOMPARE(edit->textCursor().position(), positions[i]);
    }
    for (int i = 1; i < positions.size(); ++i) {
      QTest::keyClick(edit, Qt::Key_Right, Qt::NoModifier, 0);
      QCOMPARE(edit->textCursor().position(), positions[i]);
    }
  }
  const QList<int> selectionPositions{2, 3, 4, 5, 8, 9};
  for (int i = selectionPositions.size() - 2; i >= 0; --i) {
    QTest::keyClick(edit, Qt::Key_Left, Qt::ShiftModifier, 0);
    QCOMPARE(edit->textCursor().position(), selectionPositions[i]);
    QCOMPARE(edit->textCursor().anchor(), 9);
  }
  for (int i = 1; i < selectionPositions.size(); ++i) {
    QTest::keyClick(edit, Qt::Key_Right, Qt::ShiftModifier, 0);
    QCOMPARE(edit->textCursor().position(), selectionPositions[i]);
    QCOMPARE(edit->textCursor().anchor(), 9);
  }
  QVERIFY(!edit->textCursor().hasSelection());
  QTest::keyClick(edit, Qt::Key_Home, Qt::NoModifier, 0);
  QCOMPARE(edit->textCursor().position(), 2);
  const QPoint firstBodyCaret = edit->cursorRect().center();
  QTest::keyClick(edit, Qt::Key_End, Qt::NoModifier, 0);
  QCOMPARE(edit->textCursor().position(), 9);
  QTest::mouseClick(edit->viewport(), Qt::LeftButton, Qt::NoModifier, firstBodyCaret, 0);
  QCOMPARE(edit->textCursor().position(), 2);
  QVERIFY(qAbs(concealConfigRangeWidth(f, 0, 2)) < 0.1);
  QVERIFY(qAbs(concealConfigRangeWidth(f, 6, 8)) < 0.1);
  QCOMPARE(f.text(), source);
  edit->setReadOnly(true);
  QTest::keyClick(edit, Qt::Key_Delete, Qt::NoModifier, 0);
  QCOMPARE(f.text(), source);
  QVERIFY(!f.editor()->document()->isUndoAvailable());
}

void TestMarkdownEditor::testPersistentConcealRuleSwitch_data() {
  QTest::addColumn<QString>("policy");
  QTest::newRow("passive") << QStringLiteral("passive");
  QTest::newRow("moderate") << QStringLiteral("moderate");
  QTest::newRow("reveal-only") << QStringLiteral("reveal-only");
  QTest::newRow("empty") << QStringLiteral("empty");
}

void TestMarkdownEditor::testPersistentConcealRuleSwitch() {
  QFETCH(QString, policy);
  const QString url = QStringLiteral("abcdefghijklmnopqrstuvwxyz");
  const QString source = QStringLiteral("**bold**a\n\n[x](") + url + QLatin1Char(')');
  auto config = makeConcealConfig();
  config->m_concealRules.setPreset(MarkdownConcealPreset::Aggressive);
  Fixture f(source, 0, 5, config);
  QVERIFY(!renderConcealEditor(f).isNull());
  waitForConcealPublication(f);
  QTest::keyClick(f.edit(), Qt::Key_Right, Qt::NoModifier, 0);
  QCOMPARE(f.edit()->textCursor().position(), 6);

  // Model a pending native caret inside a collapsed run. Reconfiguration must
  // disable amendment before input-mode activation can normalize the old AST.
  f.edit()->setCursorProjectionEnabled(false);
  setConcealCursor(f, 7);
  f.edit()->setCursorProjectionEnabled(true);
  auto changed = makeConcealConfig();
  if (policy == QLatin1String("passive")) {
    changed->m_concealRules.setPreset(MarkdownConcealPreset::Passive);
  } else if (policy == QLatin1String("moderate")) {
    changed->m_concealRules.setPreset(MarkdownConcealPreset::Moderate);
  } else if (policy == QLatin1String("reveal-only")) {
    changed->m_concealRules.set(MarkdownConcealElement::StrongMarkers,
                                MarkdownConcealHideSyntax{false});
    changed->m_concealRules.set(MarkdownConcealElement::LinkUrl);
  }
  auto *doc = f.editor()->document();
  doc->clearUndoRedoStacks();
  doc->setModified(false);
  f.editor()->setConfig(changed);
  QCOMPARE(f.edit()->textCursor().position(), 7);
  QCOMPARE(f.text(), source);
  QVERIFY(!doc->isModified());
  QVERIFY(!doc->isUndoAvailable());
  QTest::keyClick(f.edit(), Qt::Key_Right, Qt::NoModifier, 0);
  QCOMPARE(f.edit()->textCursor().position(), 8);
  QTest::keyClick(f.edit(), Qt::Key_Left, Qt::NoModifier, 0);
  QCOMPARE(f.edit()->textCursor().position(), 7);

  if (policy != QLatin1String("empty")) {
    waitForConcealPublication(f);
    const int start = source.indexOf(url);
    const qreal shortened = concealConfigRangeWidth(f, start, start + url.size());
    setConcealCursor(f, start + 7);
    QCOMPARE(f.edit()->textCursor().position(), start + 7);
    QVERIFY(concealConfigRangeWidth(f, start, start + url.size()) > shortened);
  }

  // A custom persistent rule, without a preset, must re-enable amendment even
  // while switching the parser profile temporarily clears published metadata.
  changed->m_concealRules.clear();
  changed->m_concealRules.set(MarkdownConcealElement::StrongMarkers,
                              MarkdownConcealHideSyntax{true});
  f.editor()->setConfig(changed);
  waitForConcealPublication(f);
  setConcealCursor(f, 5);
  QTest::keyClick(f.edit(), Qt::Key_Right, Qt::NoModifier, 0);
  QCOMPARE(f.edit()->textCursor().position(), 6);
  QTest::keyClick(f.edit(), Qt::Key_Right, Qt::NoModifier, 0);
  QCOMPARE(f.edit()->textCursor().position(), 9);
  QCOMPARE(f.text(), source);
  QVERIFY(!doc->isModified());
  QVERIFY(!doc->isUndoAvailable());
}

void TestMarkdownEditor::testPersistentConcealCursorPublication() {
  auto config = makeConcealConfig();
  config->m_concealRules.setPreset(MarkdownConcealPreset::Aggressive);
  Fixture f(QStringLiteral("**bold**a"), 0, 5, config);
  QVERIFY(!renderConcealEditor(f).isNull());
  waitForConcealPublication(f);
  QVector<int> positions;
  QObject observer;
  QObject::connect(f.edit(), &QTextEdit::cursorPositionChanged, &observer,
                   [&]() { positions.append(f.edit()->textCursor().position()); });
  QTest::keyClick(f.edit(), Qt::Key_Right, Qt::NoModifier, 0);
  QCOMPARE(positions, QVector<int>{6});
  positions.clear();
  QTest::keyClick(f.edit(), Qt::Key_Right, Qt::NoModifier, 0);
  QCOMPARE(positions, QVector<int>{9});
  positions.clear();
  QTest::keyClick(f.edit(), Qt::Key_Left, Qt::NoModifier, 0);
  QCOMPARE(positions, QVector<int>{6});
  QVERIFY(!f.editor()->document()->isUndoAvailable());
  QTest::keyClicks(f.edit(), QStringLiteral("X"), Qt::NoModifier, 0);
  QCOMPARE(f.text(), QStringLiteral("**boldX**a"));
}

void TestMarkdownEditor::testPersistentConcealCursorReentrancy_data() {
  QTest::addColumn<QString>("action");
  QTest::newRow("cursor") << QStringLiteral("cursor");
  QTest::newRow("source") << QStringLiteral("source");
  QTest::newRow("nested-key") << QStringLiteral("nested-key");
}

void TestMarkdownEditor::testPersistentConcealCursorReentrancy() {
  QFETCH(QString, action);
  auto config = makeConcealConfig();
  config->m_concealRules.setPreset(MarkdownConcealPreset::Aggressive);
  Fixture f(QStringLiteral("**bold**a"), 0, 5, config);
  QVERIFY(!renderConcealEditor(f).isNull());
  waitForConcealPublication(f);
  bool entered = false;
  int nestedPosition = -1;
  QObject observer;
  QObject::connect(f.edit(), &QTextEdit::cursorPositionChanged, &observer, [&]() {
    if (entered || f.edit()->textCursor().position() != 6) {
      return;
    }
    entered = true;
    if (action == QLatin1String("nested-key")) {
      QTest::keyClick(f.edit(), Qt::Key_Right, Qt::NoModifier, 0);
    } else {
      if (action == QLatin1String("source")) {
        auto cursor = f.edit()->textCursor();
        cursor.insertText(QStringLiteral("X"));
        f.edit()->setTextCursor(cursor);
      }
      setConcealCursor(f, action == QLatin1String("source") ? 8 : 7);
    }
    nestedPosition = f.edit()->textCursor().position();
  });
  QTest::keyClick(f.edit(), Qt::Key_Right, Qt::NoModifier, 0);
  QVERIFY(entered);
  QCOMPARE(nestedPosition, action == QLatin1String("cursor") ? 8 : 9);
  QCOMPARE(f.edit()->textCursor().position(), action == QLatin1String("cursor") ? 6 : 9);
  if (action == QLatin1String("source")) {
    QTest::keyClicks(f.edit(), QStringLiteral("Y"), Qt::NoModifier, 0);
    QCOMPARE(f.text(), QStringLiteral("**boldX**Ya"));
  } else {
    QCOMPARE(f.text(), QStringLiteral("**bold**a"));
    QVERIFY(!f.editor()->document()->isUndoAvailable());
  }
}

void TestMarkdownEditor::testPersistentConcealIndexEdits_data() {
  QTest::addColumn<QString>("action");
  for (const char *action :
       {"body", "prefix-in-block", "prefix-block", "split", "merge", "marker-replaced"}) {
    QTest::newRow(action) << QString::fromLatin1(action);
  }
}

void TestMarkdownEditor::testPersistentConcealIndexEdits() {
  QFETCH(QString, action);
  auto config = makeConcealConfig();
  config->m_concealRules.setPreset(MarkdownConcealPreset::Aggressive);
  Fixture f(QStringLiteral("prefix\n**bold**a\nsuffix"), 0, 0, config);
  QVERIFY(!renderConcealEditor(f).isNull());
  waitForConcealPublication(f);
  const int start = f.text().indexOf(QStringLiteral("**"));
  setConcealCursor(f, start + 5);
  QTest::keyClick(f.edit(), Qt::Key_Right, Qt::NoModifier, 0);
  QCOMPARE(f.edit()->textCursor().position(), start + 6);
  // Source indexes must survive a geometry-only reset with the same generation.
  f.editor()->resize(700, 360);
  QVERIFY(!renderConcealEditor(f).isNull());
  setConcealCursor(f, start + 5);
  QTest::keyClick(f.edit(), Qt::Key_Right, Qt::NoModifier, 0);
  QCOMPARE(f.edit()->textCursor().position(), start + 6);

  QTextCursor edit(f.editor()->document());
  if (action == QLatin1String("body")) {
    edit.setPosition(start + 3);
    edit.insertText(QStringLiteral("X"));
  } else if (action == QLatin1String("prefix-in-block")) {
    edit.setPosition(start);
    edit.insertText(QStringLiteral("q "));
  } else if (action == QLatin1String("prefix-block")) {
    edit.setPosition(0);
    edit.insertText(QStringLiteral("new\n"));
  } else if (action == QLatin1String("split")) {
    edit.setPosition(start + 4);
    edit.insertText(QStringLiteral("\n"));
  } else if (action == QLatin1String("merge")) {
    edit.setPosition(start - 1);
    edit.deleteChar();
  } else {
    edit.setPosition(start);
    edit.setPosition(start + 2, QTextCursor::KeepAnchor);
    edit.insertText(QStringLiteral("**"));
  }
  const QString changed = f.text();
  const int closing = changed.lastIndexOf(QStringLiteral("**"));
  const int undoSteps = f.editor()->document()->availableUndoSteps();
  setConcealCursor(f, closing - 1);
  QTest::keyClick(f.edit(), Qt::Key_Right, Qt::NoModifier, 0);
  QCOMPARE(f.edit()->textCursor().position(), closing);
  QTest::keyClick(f.edit(), Qt::Key_Right, Qt::NoModifier, 0);
  QCOMPARE(f.edit()->textCursor().position(),
           closing + (action == QLatin1String("marker-replaced") ? 1 : 3));
  QCOMPARE(f.text(), changed);
  QCOMPARE(f.editor()->document()->availableUndoSteps(), undoSteps);
  waitForConcealPublication(f);
  setConcealCursor(f, closing - 1);
  QTest::keyClick(f.edit(), Qt::Key_Right, Qt::NoModifier, 0);
  QCOMPARE(f.edit()->textCursor().position(), closing);
  QTest::keyClick(f.edit(), Qt::Key_Right, Qt::NoModifier, 0);
  QCOMPARE(f.edit()->textCursor().position(), closing + 3);
  QCOMPARE(f.text(), changed);
}

void TestMarkdownEditor::testPersistentConcealKeyboardBoundary_data() {
  QTest::addColumn<QString>("source");
  QTest::addColumn<int>("position");
  QTest::addColumn<int>("key");
  QTest::addColumn<int>("modifiers");
  QTest::addColumn<bool>("vi");
  QTest::addColumn<int>("boundary");
  QTest::addColumn<bool>("wrapped");
  const QString source = QStringLiteral("**bold**a");
  const auto row = [](const char *p_name, const QString &p_source, int p_position, Qt::Key p_key,
                      Qt::KeyboardModifiers p_modifiers, bool p_vi, int p_boundary,
                      bool p_wrapped = false) {
    QTest::newRow(p_name) << p_source << p_position << int(p_key) << int(p_modifiers) << p_vi
                          << p_boundary << p_wrapped;
  };
  row("right", source, 5, Qt::Key_Right, Qt::NoModifier, false, 6);
  row("left", source, 9, Qt::Key_Left, Qt::NoModifier, false, 6);
  row("word-right", source, 2, Qt::Key_Right, Qt::ControlModifier, false, 6);
  row("word-left", source, 9, Qt::Key_Left, Qt::ControlModifier, false, 6);
  row("end", QStringLiteral("**bold**"), 2, Qt::Key_End, Qt::NoModifier, false, 6);
  row("down", source + QLatin1Char('\n') + source, 6, Qt::Key_Down, Qt::NoModifier, false, 16);
  row("up", source + QLatin1Char('\n') + source, 16, Qt::Key_Up, Qt::NoModifier, false, 6);
  row("nested", QStringLiteral("***bold***a"), 6, Qt::Key_Right, Qt::NoModifier, false, 7);
  row("adjacent", QStringLiteral("**bold**`code`"), 5, Qt::Key_Right, Qt::NoModifier, false, 6);
  row("graphemes", QStringLiteral("**e\u0301\U0001f600**a"), 4, Qt::Key_Right, Qt::NoModifier,
      false, 6);
  row("rtl", QStringLiteral("**\u05d0\u05d1\u05d2**"), 2, Qt::Key_End, Qt::NoModifier, false, 5);
  const QString wrapped = QStringLiteral("**several words on a wrapped line**");
  row("wrapped", wrapped, wrapped.size() - 3, Qt::Key_End, Qt::NoModifier, false,
      wrapped.size() - 2, true);
  row("vi-i-after-bold", source, 8, Qt::Key_I, Qt::NoModifier, true, 6);
  row("vi-a-last-bold-character", source, 5, Qt::Key_A, Qt::NoModifier, true, 6);
  row("vi-i-first-bold-character", source, 2, Qt::Key_I, Qt::NoModifier, true, 2);
  row("vi-a-end", QStringLiteral("**bold**"), 5, Qt::Key_A, Qt::NoModifier, true, 6);
  row("vi-A", QStringLiteral("**bold**"), 2, Qt::Key_A, Qt::ShiftModifier, true, 6);
  row("vi-I", source, 8, Qt::Key_I, Qt::ShiftModifier, true, 2);
  row("vi-i-adjacent", QStringLiteral("**bold**`code`"), 9, Qt::Key_I, Qt::NoModifier, true, 6);
}

void TestMarkdownEditor::testPersistentConcealKeyboardBoundary() {
  QFETCH(QString, source);
  QFETCH(int, position);
  QFETCH(int, key);
  QFETCH(int, modifiers);
  QFETCH(bool, vi);
  QFETCH(int, boundary);
  QFETCH(bool, wrapped);
  auto config = makeConcealConfig(vi);
  config->m_concealRules.setPreset(MarkdownConcealPreset::Aggressive);
  Fixture f(source, 0, 0, config);
  QVERIFY(!renderConcealEditor(f).isNull());
  if (wrapped) {
    f.edit()->setLineWrapMode(QTextEdit::FixedPixelWidth);
    f.edit()->setLineWrapColumnOrWidth(170);
  }
  waitForConcealPublication(f);
  if (vi) {
    QTest::keyClick(f.editor()->windowHandle(), Qt::Key_Escape);
  }
  setConcealCursor(f, position);
  auto *doc = f.editor()->document();
  doc->clearUndoRedoStacks();
  doc->setModified(false);
  // Window dispatch exercises ShortcutOverride as well as KeyPress, with the
  // real input mode and no direct calls to the cursor-normalization hook.
  if (vi) {
    // Qt::Key + Shift does not uppercase QTest's event text. Vi consumes that
    // text, so supply the actual character as a native keyboard would.
    const char command = char(modifiers & Qt::ShiftModifier ? key : key + 'a' - Qt::Key_A);
    QTest::keyClick(f.editor()->windowHandle(), command, Qt::KeyboardModifiers(modifiers));
  } else {
    QTest::keyClick(f.editor()->windowHandle(), Qt::Key(key), Qt::KeyboardModifiers(modifiers));
  }
  QCOMPARE(f.edit()->textCursor().position(), boundary);
  QCOMPARE(f.text(), source);
  QVERIFY(!doc->isModified());
  QVERIFY(!doc->isUndoAvailable());
  QTest::keyClicks(f.edit(), QStringLiteral("X"), Qt::NoModifier, 0);
  QString expected = source;
  expected.insert(boundary, QLatin1Char('X'));
  waitForConcealPublication(f);
  QCOMPARE(f.text(), expected);
  QCOMPARE(f.edit()->textCursor().position(), boundary + 1);
  f.edit()->undo();
  waitForConcealPublication(f);
  QCOMPARE(f.text(), source);
}

void TestMarkdownEditor::testPersistentConcealShortcutExit_data() {
  QTest::addColumn<int>("inputMode");
  QTest::newRow("normal") << int(InputMode::NormalMode);
  QTest::newRow("vscode") << int(InputMode::VscodeMode);
  QTest::newRow("vi-insert") << int(InputMode::ViMode);
}

void TestMarkdownEditor::testPersistentConcealShortcutExit() {
  QFETCH(int, inputMode);
  const bool vi = InputMode(inputMode) == InputMode::ViMode;
  auto config = makeConcealConfig(vi);
  config->m_textEditorConfig->m_inputMode = InputMode(inputMode);
  config->m_concealRules.setPreset(MarkdownConcealPreset::Aggressive);
  const QString source = QStringLiteral("**bold**a");
  Fixture f(source, 0, 0, config);
  QVERIFY(!renderConcealEditor(f).isNull());
  waitForConcealPublication(f);
  const auto ensureActiveFocus = [&]() {
    f.editor()->raise();
    f.editor()->activateWindow();
    QApplication::setActiveWindow(f.editor());
    f.edit()->setFocus();
    QVERIFY(QTest::qWaitForWindowActive(f.editor()));
    QTRY_VERIFY(f.edit()->hasFocus());
    QTRY_COMPARE(QGuiApplication::focusWindow(), f.editor()->windowHandle());
  };
  ensureActiveFocus();
  if (vi) {
    setConcealCursor(f, 8);
    QTest::keyClick(f.editor()->windowHandle(), Qt::Key_I);
    QCOMPARE(f.edit()->textCursor().position(), 6);
  } else {
    setConcealCursor(f, 5);
    QTest::keyClick(f.editor()->windowHandle(), Qt::Key_Right);
    QCOMPARE(f.edit()->textCursor().position(), 6);
  }
  auto *doc = f.editor()->document();
  doc->clearUndoRedoStacks();
  doc->setModified(false);
  QShortcut bold(QKeySequence(Qt::CTRL | Qt::Key_B), f.editor());
  bool handled = false;
  QObject::connect(&bold, &QShortcut::activated, f.editor(),
                   [&]() { handled = f.editor()->handleTypeAction(TypeAction::TypeBold); });
  ensureActiveFocus();
  QTest::keyClick(f.editor()->windowHandle(), Qt::Key_B, Qt::ControlModifier);
  QVERIFY(handled);
  QCOMPARE(f.edit()->textCursor().position(), 8);
  waitForConcealPublication(f);
  QCOMPARE(f.edit()->textCursor().position(), 8);
  QCOMPARE(f.text(), source);
  QVERIFY(!doc->isModified());
  QVERIFY(!doc->isUndoAvailable());
  // A no-op key must not revoke the explicit source-side exit either.
  QTest::keyClick(f.editor()->windowHandle(), Qt::Key_F12);
  QCOMPARE(f.edit()->textCursor().position(), 8);
  if (!vi) {
    for (int toggle = 0; toggle < 2; ++toggle) {
      QTest::keyClick(f.editor()->windowHandle(), Qt::Key_Insert);
      QCOMPARE(f.edit()->textCursor().position(), 8);
      QCOMPARE(f.text(), source);
      QVERIFY(!doc->isModified());
      QVERIFY(!doc->isUndoAvailable());
    }
  }
  QTest::keyClicks(f.edit(), QStringLiteral("X"), Qt::NoModifier, 0);
  waitForConcealPublication(f);
  QCOMPARE(f.text(), QStringLiteral("**bold**Xa"));
  QCOMPARE(f.edit()->textCursor().position(), 9);
  f.edit()->undo();
  waitForConcealPublication(f);
  QCOMPARE(f.text(), source);
  QCOMPARE(f.edit()->textCursor().position(), 8);
  f.edit()->redo();
  QCOMPARE(f.text(), QStringLiteral("**bold**Xa"));
}

void TestMarkdownEditor::testPersistentConcealClickBoundary_data() {
  QTest::addColumn<QString>("source");
  QTest::addColumn<int>("boundary");
  QTest::addColumn<int>("outside");
  QTest::addColumn<bool>("wrapped");
  QTest::newRow("end-of-line") << QStringLiteral("**bold**") << 6 << 8 << false;
  QTest::newRow("before-text") << QStringLiteral("**bold**a") << 6 << 8 << false;
  QTest::newRow("nested-closers") << QStringLiteral("***bold***") << 7 << 10 << false;
  QTest::newRow("adjacent-opener") << QStringLiteral("**bold**`code`") << 6 << 9 << false;
  QTest::newRow("graphemes") << QStringLiteral("**e\u0301\U0001f600**") << 6 << 8 << false;
  QTest::newRow("rtl") << QStringLiteral("**\u05d0\u05d1\u05d2**") << 5 << 7 << false;
  QTest::newRow("multiline") << QStringLiteral("**first\nlast**") << 12 << 14 << false;
  const QString longBody = QStringLiteral("**several words on a wrapped line**");
  QTest::newRow("wrapped") << longBody << int(longBody.size() - 2) << int(longBody.size()) << true;
}

void TestMarkdownEditor::testPersistentConcealClickBoundary() {
  QFETCH(QString, source);
  QFETCH(int, boundary);
  QFETCH(int, outside);
  QFETCH(bool, wrapped);
  auto config = makeConcealConfig();
  for (auto kind : {MarkdownConcealElement::StrongMarkers, MarkdownConcealElement::EmphasisMarkers,
                    MarkdownConcealElement::InlineCodeMarkers}) {
    config->m_concealRules.set(kind);
  }
  Fixture f(source, -1, -1, config);
  QVERIFY(!renderConcealEditor(f).isNull());
  if (wrapped) {
    f.edit()->setLineWrapMode(QTextEdit::FixedPixelWidth);
    f.edit()->setLineWrapColumnOrWidth(170);
  }
  waitForConcealPublication(f);
  auto *doc = f.editor()->document();
  doc->clearUndoRedoStacks();
  doc->setModified(false);
  const auto clickBoundary = [&]() {
    QTextCursor cursor(doc);
    cursor.setPosition(boundary);
    const QPoint point = f.edit()->cursorRect(cursor).center();
    QTest::mouseClick(f.edit()->viewport(), Qt::LeftButton, Qt::NoModifier, point, 0);
  };
  clickBoundary();
  QCOMPARE(f.edit()->textCursor().position(), boundary);
  QCOMPARE(f.text(), source);
  QVERIFY(!doc->isModified());
  QVERIFY(!doc->isUndoAvailable());
  QTest::keyClicks(f.edit(), QStringLiteral("x"), Qt::NoModifier, 0);
  QString inside = source;
  inside.insert(boundary, QLatin1Char('x'));
  waitForConcealPublication(f);
  QCOMPARE(f.text(), inside);
  QCOMPARE(f.edit()->textCursor().position(), boundary + 1);
  f.edit()->undo();
  waitForConcealPublication(f);
  QCOMPARE(f.text(), source);
  clickBoundary();
  const int undoSteps = doc->availableUndoSteps();
  const int redoSteps = doc->availableRedoSteps();
  const bool modified = doc->isModified();
  QVERIFY(f.editor()->handleTypeAction(TypeAction::TypeBold));
  waitForConcealPublication(f);
  QCOMPARE(f.edit()->textCursor().position(), outside);
  QCOMPARE(f.text(), source);
  QCOMPARE(doc->availableUndoSteps(), undoSteps);
  QCOMPARE(doc->availableRedoSteps(), redoSteps);
  QCOMPARE(doc->isModified(), modified);
  QTest::keyClicks(f.edit(), QStringLiteral("X"), Qt::NoModifier, 0);
  QString after = source;
  after.insert(outside, QLatin1Char('X'));
  QCOMPARE(f.text(), after);
}

void TestMarkdownEditor::testPersistentConcealSlowTyping_data() {
  QTest::addColumn<bool>("vi");
  QTest::newRow("normal") << false;
  QTest::newRow("vi-insert") << true;
}

void TestMarkdownEditor::testPersistentConcealSlowTyping() {
  QFETCH(bool, vi);
  auto config = makeConcealConfig(vi);
  config->m_concealRules.set(MarkdownConcealElement::StrongMarkers);
  Fixture f(QString(), -1, -1, config);
  QVERIFY(!renderConcealEditor(f).isNull());
  waitForConcealPublication(f);
  QVERIFY(f.editor()->handleTypeAction(TypeAction::TypeBold));
  QCOMPARE(f.text(), QStringLiteral("****"));
  QCOMPARE(f.edit()->textCursor().position(), 2);
  QString body;
  for (const auto ch : QStringLiteral("bold")) {
    QTest::keyClicks(f.edit(), QString(ch), Qt::NoModifier, 0);
    body += ch;
    // Force the parse/normalization that used to eject the caret after the first b.
    waitForConcealPublication(f);
    QCOMPARE(f.text(), QStringLiteral("**") + body + QStringLiteral("**"));
    QCOMPARE(f.edit()->textCursor().position(), 2 + body.size());
    QVERIFY(qAbs(concealConfigRangeWidth(f, 2 + body.size(), 4 + body.size())) < 0.1);
  }
  const int undoSteps = f.editor()->document()->availableUndoSteps();
  QVERIFY(f.editor()->handleTypeAction(TypeAction::TypeBold));
  waitForConcealPublication(f);
  QCOMPARE(f.text(), QStringLiteral("**bold**"));
  QCOMPARE(f.edit()->textCursor().position(), 8);
  QCOMPARE(f.editor()->document()->availableUndoSteps(), undoSteps);
  QTest::keyClicks(f.edit(), QStringLiteral("!"), Qt::NoModifier, 0);
  waitForConcealPublication(f);
  QCOMPARE(f.text(), QStringLiteral("**bold**!"));
}

void TestMarkdownEditor::testPersistentConcealBoundarySelection() {
  auto config = makeConcealConfig();
  config->m_concealRules.set(MarkdownConcealElement::StrongMarkers);
  Fixture f(QStringLiteral("**bold**a"), -1, -1, config);
  QVERIFY(!renderConcealEditor(f).isNull());
  waitForConcealPublication(f);
  setConcealCursor(f, 6);
  QTest::keyClick(f.edit(), Qt::Key_Right, Qt::ShiftModifier, 0);
  QCOMPARE(f.edit()->textCursor().selectionStart(), 8);
  QCOMPARE(f.edit()->textCursor().selectionEnd(), 9);
  f.edit()->copy();
  QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("a"));
  QTest::keyClicks(f.edit(), QStringLiteral("X"), Qt::NoModifier, 0);
  QCOMPARE(f.text(), QStringLiteral("**bold**X"));
  f.edit()->undo();
  QCOMPARE(f.text(), QStringLiteral("**bold**a"));
}

void TestMarkdownEditor::testPersistentConcealBoundaryBackspace_data() {
  QTest::addColumn<QString>("source");
  QTest::addColumn<int>("position");
  QTest::addColumn<bool>("vi");
  QTest::addColumn<QString>("expected");
  QTest::newRow("inside-normal") << QStringLiteral("**bold**a") << 6 << false
                                 << QStringLiteral("**bolX**a");
  QTest::newRow("outside-normal") << QStringLiteral("**bold**a") << 8 << false
                                  << QStringLiteral("**bol**Xa");
  QTest::newRow("outside-eof") << QStringLiteral("**bold**") << 8 << false
                               << QStringLiteral("**bol**X");
  QTest::newRow("outside-nested") << QStringLiteral("***bold***") << 10 << false
                                  << QStringLiteral("***bol***X");
  QTest::newRow("adjacent-code") << QStringLiteral("**bold**`code`") << 9 << false
                                 << QStringLiteral("**bol**`Xcode`");
  QTest::newRow("inside-vi-insert")
      << QStringLiteral("**bold**a") << 6 << true << QStringLiteral("**bolX**a");
  QTest::newRow("outside-vi-insert")
      << QStringLiteral("**bold**a") << 8 << true << QStringLiteral("**bol**Xa");
}

void TestMarkdownEditor::testPersistentConcealBoundaryBackspace() {
  QFETCH(QString, source);
  QFETCH(int, position);
  QFETCH(bool, vi);
  QFETCH(QString, expected);
  auto config = makeConcealConfig(vi);
  for (auto kind : {MarkdownConcealElement::StrongMarkers, MarkdownConcealElement::EmphasisMarkers,
                    MarkdownConcealElement::InlineCodeMarkers}) {
    config->m_concealRules.set(kind);
  }
  Fixture f(source, 0, 0, config);
  QVERIFY(!renderConcealEditor(f).isNull());
  waitForConcealPublication(f);
  if (vi) {
    QTest::keyClick(f.edit(), Qt::Key_I);
  }
  setConcealCursor(f, position);
  QTest::keyClick(f.edit(), Qt::Key_Backspace, Qt::NoModifier, 0);
  waitForConcealPublication(f);
  QTest::keyClicks(f.edit(), QStringLiteral("X"), Qt::NoModifier, 0);
  QCOMPARE(f.text(), expected);
}

void TestMarkdownEditor::testPersistentConcealBoundaryIme() {
  auto config = makeConcealConfig();
  config->m_concealRules.set(MarkdownConcealElement::StrongMarkers);
  config->m_concealRules.set(MarkdownConcealElement::InlineCodeMarkers);
  const QString source = QStringLiteral("**a**`b` **tail**");
  Fixture f(source, -1, -1, config);
  QVERIFY(!renderConcealEditor(f).isNull());
  waitForConcealPublication(f);
  const QString composition = QStringLiteral("\u4e2d\u6587");
  for (int anchor : {3, 6}) {
    setConcealCursor(f, anchor);
    QInputMethodEvent preedit(composition, QList<QInputMethodEvent::Attribute>());
    QCoreApplication::sendEvent(f.edit(), &preedit);
    auto block = f.editor()->document()->firstBlock();
    auto *layout = block.layout();
    QCOMPARE(layout->preeditAreaPosition(), anchor);
    f.edit()->normalizeCursorInProjection(true);
    QCOMPARE(f.edit()->textCursor().position(), anchor);
    auto *documentLayout = f.editor()->document()->documentLayout();
    const auto blockRect = documentLayout->blockBoundingRect(block);
    for (int position : {anchor, anchor + 1, anchor + 2}) {
      const auto line = layout->lineForTextPosition(position);
      const qreal x = line.cursorToX(position);
      const int native = line.xToCursor(x, QTextLine::CursorBetweenCharacters);
      const QPointF point(x, blockRect.top() + line.y() + line.height() / 2);
      QCOMPARE(documentLayout->hitTest(point, Qt::FuzzyHit), native);
    }
    // A later, unrelated closing boundary still prefers its source-side interior.
    const int closing = source.lastIndexOf(QStringLiteral("**"));
    const auto line = layout->lineForTextPosition(closing + composition.size());
    const QPointF point(line.cursorToX(closing + composition.size()),
                        blockRect.top() + line.y() + line.height() / 2);
    QCOMPARE(documentLayout->hitTest(point, Qt::FuzzyHit), closing + composition.size());
    QCOMPARE(f.text(), source);
    QCOMPARE(layout->preeditAreaText(), composition);
    QInputMethodEvent cancel;
    QCoreApplication::sendEvent(f.edit(), &cancel);
  }
}

void TestMarkdownEditor::testPersistentConcealNested_data() {
  QTest::addColumn<QString>("source");
  QTest::addColumn<QList<int>>("positions");
  QTest::addColumn<int>("selectionStart");
  QTest::addColumn<int>("selectionEnd");
  QTest::addColumn<QString>("expected");
  QTest::newRow("multiline") << QStringLiteral("**a\nb**c") << QList<int>{2, 3, 4, 5, 8} << 2 << 7
                             << QStringLiteral("c");
  QTest::newRow("nested") << QStringLiteral("***ab***c") << QList<int>{3, 4, 5, 9} << 3 << 8
                          << QStringLiteral("c");
  QTest::newRow("adjacent") << QStringLiteral("**ab**`cd`e") << QList<int>{2, 3, 4, 8, 9, 11} << 2
                            << 10 << QStringLiteral("e");
  QTest::newRow("nested-inner-only")
      << QStringLiteral("**a *bc* d**e") << QList<int>{2, 3, 5, 6, 7, 9, 10, 13} << 5 << 8
      << QStringLiteral("**a  d**e");
  QTest::newRow("graphemes") << QStringLiteral("**a\u0301\U0001f600z**b")
                             << QList<int>{2, 4, 6, 7, 10} << 2 << 9 << QStringLiteral("b");
}

void TestMarkdownEditor::testPersistentConcealNested() {
  QFETCH(QString, source);
  QFETCH(QList<int>, positions);
  QFETCH(int, selectionStart);
  QFETCH(int, selectionEnd);
  QFETCH(QString, expected);
  auto config = makeConcealConfig();
  for (auto kind : {MarkdownConcealElement::StrongMarkers, MarkdownConcealElement::EmphasisMarkers,
                    MarkdownConcealElement::InlineCodeMarkers}) {
    config->m_concealRules.set(kind, MarkdownConcealHideSyntax{true});
  }
  Fixture f(source, -1, -1, config);
  QVERIFY(!renderConcealEditor(f).isNull());
  waitForConcealPublication(f);
  for (int i = positions.size() - 2; i >= 0; --i) {
    QTest::keyClick(f.edit(), Qt::Key_Left, Qt::NoModifier, 0);
    QCOMPARE(f.edit()->textCursor().position(), positions[i]);
  }
  for (int i = 1; i < positions.size(); ++i) {
    QTest::keyClick(f.edit(), Qt::Key_Right, Qt::NoModifier, 0);
    QCOMPARE(f.edit()->textCursor().position(), positions[i]);
  }
  f.editor()->document()->clearUndoRedoStacks();
  QTextCursor selection(f.editor()->document());
  selection.setPosition(selectionStart);
  selection.setPosition(selectionEnd, QTextCursor::KeepAnchor);
  f.edit()->setTextCursor(selection);
  QTest::keyClick(f.edit(), Qt::Key_Delete, Qt::NoModifier, 0);
  QCOMPARE(f.text(), expected);
  f.edit()->undo();
  QCOMPARE(f.text(), source);
  QVERIFY(!f.editor()->document()->isUndoAvailable());
  f.edit()->redo();
  QCOMPARE(f.text(), expected);
}

void TestMarkdownEditor::testPersistentConcealEmptyHeading() {
  auto config = makeConcealConfig();
  config->m_concealRules.set(MarkdownConcealElement::HeadingMarkers,
                             MarkdownConcealHideSyntax{true});
  const QString suffix = QStringLiteral("\n\noutside");
  Fixture f(QStringLiteral("# ") + suffix, -1, -1, config);
  QVERIFY(!renderConcealEditor(f).isNull());
  waitForConcealPublication(f);
  QCOMPARE(f.text(), QStringLiteral("# ") + suffix);
  setConcealCursor(f, 2);
  QTest::keyClicks(f.edit(), QStringLiteral("a"), Qt::NoModifier, 0);
  QCOMPARE(f.text(), QStringLiteral("# a") + suffix);
  QTest::keyClick(f.edit(), Qt::Key_Backspace, Qt::NoModifier, 0);
  QCOMPARE(f.text(), suffix);

  f.editor()->setText(QStringLiteral("# body") + suffix);
  waitForConcealPublication(f);
  QTextCursor cursor(f.editor()->document());
  cursor.setPosition(2);
  cursor.setPosition(6, QTextCursor::KeepAnchor);
  cursor.removeSelectedText();
  cursor.insertText(QStringLiteral("z"));
  cursor.deletePreviousChar();
  QTRY_COMPARE(f.text(), suffix);
}

void TestMarkdownEditor::testPersistentConcealPendingEdits_data() {
  QTest::addColumn<bool>("backward");
  QTest::newRow("backspace") << true;
  QTest::newRow("delete") << false;
}

void TestMarkdownEditor::testPersistentConcealPendingEdits() {
  QFETCH(bool, backward);
  auto config = makeConcealConfig();
  config->m_concealRules.set(MarkdownConcealElement::StrongMarkers,
                             MarkdownConcealHideSyntax{true});
  Fixture f(QStringLiteral("**bold**a"), -1, -1, config);
  QVERIFY(!renderConcealEditor(f).isNull());
  waitForConcealPublication(f);
  QSignalSpy publications(f.editor()->getHighlighter(), &MarkdownHighlighter::concealRangesUpdated);
  setConcealCursor(f, 4);
  QTest::keyClicks(f.edit(), QStringLiteral("Z"), Qt::NoModifier, 0);
  QCOMPARE(f.text(), QStringLiteral("**boZld**a"));
  QCOMPARE(f.edit()->textCursor().position(), 5);
  QVERIFY(qAbs(concealConfigRangeWidth(f, 0, 2)) < 0.1);
  QVERIFY(qAbs(concealConfigRangeWidth(f, 7, 9)) < 0.1);
  QTest::keyClick(f.edit(), Qt::Key_Backspace, Qt::NoModifier, 0);
  QCOMPARE(f.text(), QStringLiteral("**bold**a"));
  setConcealCursor(f, backward ? 8 : 2);
  QString body = QStringLiteral("bold");
  while (!body.isEmpty()) {
    body.remove(backward ? body.size() - 1 : 0, 1);
    QTest::keyClick(f.edit(), backward ? Qt::Key_Backspace : Qt::Key_Delete, Qt::NoModifier, 0);
    QCOMPARE(f.text(), body.isEmpty() ? QStringLiteral("a")
                                      : QStringLiteral("**") + body + QStringLiteral("**a"));
    if (!body.isEmpty()) {
      QVERIFY(qAbs(concealConfigRangeWidth(f, 0, 2)) < 0.1);
      QVERIFY(qAbs(concealConfigRangeWidth(f, body.size() + 2, body.size() + 4)) < 0.1);
    }
  }
  QCOMPARE(publications.count(), 0);
}

void TestMarkdownEditor::testPersistentConcealVi_data() {
  QTest::addColumn<QString>("source");
  QTest::addColumn<int>("position");
  QTest::addColumn<QString>("keys");
  QTest::addColumn<QString>("expected");
  QTest::addColumn<int>("landing");
  const QString source = QStringLiteral("**bold**a");
  QTest::newRow("counted-left") << source << 8 << QStringLiteral("3h") << source << 3;
  QTest::newRow("counted-right") << source << 2 << QStringLiteral("4l") << source << 8;
  QTest::newRow("clamped-left") << source << 8 << QStringLiteral("99h") << source << 2;
  QTest::newRow("trailing-markers") << QStringLiteral("**bold**") << 2 << QStringLiteral("99l")
                                    << QStringLiteral("**bold**") << 5;
  QTest::newRow("x-cross-closing")
      << source << 5 << QStringLiteral("2x") << QStringLiteral("**bol**") << 4;
  QTest::newRow("X-cross-closing")
      << source << 8 << QStringLiteral("2X") << QStringLiteral("**bo**a") << 6;
  QTest::newRow("delete-right") << source << 5 << QStringLiteral("dl") << QStringLiteral("**bol**a")
                                << 7;
  QTest::newRow("delete-left") << source << 8 << QStringLiteral("dh") << QStringLiteral("**bol**a")
                               << 7;
  QTest::newRow("delete-whole-body")
      << source << 2 << QStringLiteral("4x") << QStringLiteral("a") << 0;
  QTest::newRow("visual-partial") << source << 4 << QStringLiteral("vld")
                                  << QStringLiteral("**bo**a") << 6;
  QTest::newRow("visual-body") << source << 2 << QStringLiteral("v3ld") << QStringLiteral("a") << 0;
  QTest::newRow("insert-exit") << source << 8 << QStringLiteral("i") << source << 5;
  QTest::newRow("jump-mark-projected-repeat")
      << QStringLiteral("first\n**bold**") << 0 << QStringLiteral("GG``")
      << QStringLiteral("first\n**bold**") << 0;
}

void TestMarkdownEditor::testPersistentConcealVi() {
  QFETCH(QString, source);
  QFETCH(int, position);
  QFETCH(QString, keys);
  QFETCH(QString, expected);
  QFETCH(int, landing);
  auto config = makeConcealConfig(true);
  config->m_concealRules.set(MarkdownConcealElement::StrongMarkers,
                             MarkdownConcealHideSyntax{true});
  Fixture f(source, -1, -1, config);
  QVERIFY(!renderConcealEditor(f).isNull());
  waitForConcealPublication(f);
  QTest::keyClick(f.edit(), Qt::Key_Escape, Qt::NoModifier, 0);
  setConcealCursor(f, position);
  auto *doc = f.editor()->document();
  doc->clearUndoRedoStacks();
  QSignalSpy publications(f.editor()->getHighlighter(), &MarkdownHighlighter::concealRangesUpdated);
  QTest::keyClicks(f.edit(), keys, Qt::NoModifier, 0);
  if (keys == QLatin1String("i")) {
    QTest::keyClick(f.edit(), Qt::Key_Escape, Qt::NoModifier, 0);
  }
  QCOMPARE(f.text(), expected);
  QCOMPARE(f.edit()->textCursor().position(), landing);
  QCOMPARE(publications.count(), 0);
  if (expected.startsWith(QStringLiteral("**"))) {
    QVERIFY(qAbs(concealConfigRangeWidth(f, 0, 2)) < 0.1);
    const int close = expected.indexOf(QStringLiteral("**"), 2);
    QVERIFY(qAbs(concealConfigRangeWidth(f, close, close + 2)) < 0.1);
  }
  if (expected != source) {
    QTest::keyClicks(f.edit(), QStringLiteral("u"), Qt::NoModifier, 0);
    QCOMPARE(f.text(), source);
    QVERIFY(!doc->isUndoAvailable());
    QTest::keyClick(f.edit(), Qt::Key_R, Qt::ControlModifier, 0);
    QCOMPARE(f.text(), expected);
    QVERIFY(!doc->isRedoAvailable());
  } else {
    QVERIFY(!doc->isUndoAvailable());
  }
}

void TestMarkdownEditor::testPersistentConcealViMouseSelection() {
  auto config = makeConcealConfig(true);
  config->m_concealRules.set(MarkdownConcealElement::StrongMarkers,
                             MarkdownConcealHideSyntax{true});

  const auto dragPoints = [](VTextEdit *p_edit, const QPoint &p_from, const QPoint &p_to,
                             const QList<QPoint> &p_waypoints = {}) {
    QWidget *vp = p_edit->viewport();
    QTest::mousePress(vp, Qt::LeftButton, Qt::NoModifier, p_from, 0);
    for (const QPoint &pt : p_waypoints) {
      QMouseEvent moveEvent(QEvent::MouseMove, pt, vp->mapToGlobal(pt), Qt::NoButton,
                            Qt::LeftButton, Qt::NoModifier);
      QApplication::sendEvent(vp, &moveEvent);
    }
    QMouseEvent moveEvent(QEvent::MouseMove, p_to, vp->mapToGlobal(p_to), Qt::NoButton,
                          Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(vp, &moveEvent);
    QTest::mouseRelease(vp, Qt::LeftButton, Qt::NoModifier, p_to, 0);
  };

  // Case 1: "**bold text** out" — whole line selection, body selection, double-click,
  // return-to-anchor drag, plain click, and Vi y/d commands.
  {
    const QString source = QStringLiteral("**bold text** out");
    Fixture f(source, -1, -1, config);
    QVERIFY(!renderConcealEditor(f).isNull());
    waitForConcealPublication(f);
    QTest::keyClick(f.edit(), Qt::Key_Escape, Qt::NoModifier, 0);

    auto *doc = f.editor()->document();
    const auto pointAt = [&](int p_pos, int p_dx = 0) {
      QTextCursor cursor(doc);
      cursor.setPosition(p_pos);
      QPoint pt = f.edit()->cursorRect(cursor).center();
      pt.rx() += p_dx;
      return pt;
    };
    const QPoint startPt = pointAt(2, -4);
    const QPoint afterBodyPt = pointAt(11);
    const QPoint midPt = pointAt(14);
    const QPoint eolPt = pointAt(17, 16);

    // Left-to-right drag across the whole line includes both the opening "**" and last char 't'.
    dragPoints(f.edit(), startPt, eolPt);
    QCOMPARE(f.edit()->textCursor().selectionStart(), 2);
    QCOMPARE(f.edit()->textCursor().selectionEnd(), 17);
    QCOMPARE(f.edit()->selectedText(), QStringLiteral("**bold text** out"));
    f.edit()->copy();
    QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("**bold text** out"));

    // Right-to-left drag across the whole line also includes opening "**" and 't'.
    QTest::keyClick(f.edit(), Qt::Key_Escape, Qt::NoModifier, 0);
    dragPoints(f.edit(), eolPt, startPt);
    QCOMPARE(f.edit()->textCursor().selectionStart(), 2);
    QCOMPARE(f.edit()->textCursor().selectionEnd(), 17);
    QCOMPARE(f.edit()->selectedText(), QStringLiteral("**bold text** out"));

    // Multi-move drag starting at EOL that returns to its anchor before dragging left again.
    QTest::keyClick(f.edit(), Qt::Key_Escape, Qt::NoModifier, 0);
    dragPoints(f.edit(), eolPt, startPt, {midPt, eolPt});
    QCOMPARE(f.edit()->textCursor().selectionStart(), 2);
    QCOMPARE(f.edit()->textCursor().selectionEnd(), 17);
    f.edit()->copy();
    QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("**bold text** out"));
    // Left-to-right drag across "bold text" must NOT include the closing "**".
    QTest::keyClick(f.edit(), Qt::Key_Escape, Qt::NoModifier, 0);
    dragPoints(f.edit(), startPt, afterBodyPt);
    QCOMPARE(f.edit()->textCursor().selectionStart(), 2);
    QCOMPARE(f.edit()->textCursor().selectionEnd(), 11);
    QCOMPARE(f.edit()->selectedText(), QStringLiteral("bold text"));
    f.edit()->copy();
    QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("bold text"));

    // Right-to-left drag across "bold text" (including returning to anchor) must NOT include "**".
    QTest::keyClick(f.edit(), Qt::Key_Escape, Qt::NoModifier, 0);
    dragPoints(f.edit(), afterBodyPt, startPt, {pointAt(7), afterBodyPt});
    QCOMPARE(f.edit()->textCursor().selectionStart(), 2);
    QCOMPARE(f.edit()->textCursor().selectionEnd(), 11);
    QCOMPARE(f.edit()->selectedText(), QStringLiteral("bold text"));

    // Vi '"+y' on mouse-selected "bold text" yanks only "bold text".
    QApplication::clipboard()->clear();
    QTest::keyClicks(f.edit(), QStringLiteral("\"+y"), Qt::NoModifier, 0);
    QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("bold text"));

    // Double-click on "text" selects "text" without "**"; double-click on "out" selects "out".
    QTest::keyClick(f.edit(), Qt::Key_Escape, Qt::NoModifier, 0);
    QTest::mouseDClick(f.edit()->viewport(), Qt::LeftButton, Qt::NoModifier, pointAt(8), 0);
    QCOMPARE(f.edit()->selectedText(), QStringLiteral("text"));
    QTest::keyClick(f.edit(), Qt::Key_Escape, Qt::NoModifier, 0);
    QTest::mouseDClick(f.edit()->viewport(), Qt::LeftButton, Qt::NoModifier, pointAt(15), 0);
    QCOMPARE(f.edit()->selectedText(), QStringLiteral("out"));

    // Plain click (no drag) at EOL snaps Vi Normal block caret onto 't' (16);
    // plain click at closing boundary snaps onto ' ' (13).
    QTest::keyClick(f.edit(), Qt::Key_Escape, Qt::NoModifier, 0);
    QTest::mouseClick(f.edit()->viewport(), Qt::LeftButton, Qt::NoModifier, eolPt, 0);
    QVERIFY(!f.edit()->textCursor().hasSelection());
    QCOMPARE(f.edit()->textCursor().position(), 16);
    QTest::mouseClick(f.edit()->viewport(), Qt::LeftButton, Qt::NoModifier, afterBodyPt, 0);
    QVERIFY(!f.edit()->textCursor().hasSelection());
    QCOMPARE(f.edit()->textCursor().position(), 13);

    // Vi 'd' on mouse-selected whole line deletes through the last character 't'.
    dragPoints(f.edit(), startPt, eolPt);
    QTest::keyClicks(f.edit(), QStringLiteral("d"), Qt::NoModifier, 0);
    QCOMPARE(f.text(), QString());
  }

  // Case 2: "**bold**" — trailing concealed marker at EOL, mouse drag vs keyboard v$.
  {
    const QString source = QStringLiteral("**bold**");
    Fixture f(source, -1, -1, config);
    QVERIFY(!renderConcealEditor(f).isNull());
    waitForConcealPublication(f);
    QTest::keyClick(f.edit(), Qt::Key_Escape, Qt::NoModifier, 0);

    auto *doc = f.editor()->document();
    const auto pointAt = [&](int p_pos, int p_dx = 0) {
      QTextCursor cursor(doc);
      cursor.setPosition(p_pos);
      QPoint pt = f.edit()->cursorRect(cursor).center();
      pt.rx() += p_dx;
      return pt;
    };
    const QPoint startPt = pointAt(2, -4);
    const QPoint eolPt = pointAt(6, 16);

    // Left-to-right and right-to-left mouse drag select "bold" without trailing "**".
    dragPoints(f.edit(), startPt, eolPt);
    QCOMPARE(f.edit()->textCursor().selectionStart(), 2);
    QCOMPARE(f.edit()->textCursor().selectionEnd(), 6);
    QCOMPARE(f.edit()->selectedText(), QStringLiteral("bold"));

    QTest::keyClick(f.edit(), Qt::Key_Escape, Qt::NoModifier, 0);
    dragPoints(f.edit(), eolPt, startPt);
    QCOMPARE(f.edit()->textCursor().selectionStart(), 2);
    QCOMPARE(f.edit()->textCursor().selectionEnd(), 6);
    QCOMPARE(f.edit()->selectedText(), QStringLiteral("bold"));

    // Plain click at EOL snaps Vi Normal block caret onto 'd' (5).
    QTest::keyClick(f.edit(), Qt::Key_Escape, Qt::NoModifier, 0);
    QTest::mouseClick(f.edit()->viewport(), Qt::LeftButton, Qt::NoModifier, eolPt, 0);
    QVERIFY(!f.edit()->textCursor().hasSelection());
    QCOMPARE(f.edit()->textCursor().position(), 5);

    // Keyboard Vi Visual v$ keeps the block caret normalized on 'd' (5), and subsequent 'h' moves
    // to 'l' (4).
    setConcealCursor(f, 2);
    QTest::keyClicks(f.edit(), QStringLiteral("v$"), Qt::NoModifier, 0);
    QCOMPARE(f.edit()->textCursor().position(), 5);
    QTest::keyClicks(f.edit(), QStringLiteral("h"), Qt::NoModifier, 0);
    QCOMPARE(f.edit()->textCursor().position(), 4);
  }
}

void TestMarkdownEditor::testConcealSelectionExpansion() {
  const auto makeConfig = [](bool p_vi) {
    auto config = makeConcealConfig(p_vi);
    config->m_concealRules.set(MarkdownConcealElement::StrongMarkers,
                               MarkdownConcealHideSyntax{true});
    config->m_concealRules.set(MarkdownConcealElement::EmphasisMarkers,
                               MarkdownConcealHideSyntax{true});
    return config;
  };

  // 1. General boundary expansion rules via TextDocumentLayout / VTextEdit::selectedText / copy:
  //    leading boundary, trailing boundary, body-only, mid-body, nested, adjacent.
  {
    struct Case {
      QString source;
      int rawStart;
      int rawEnd;
      QString expected;
    };
    const QVector<Case> cases = {
        // Leading marker boundary + other end crosses element -> include opening marker.
        {QStringLiteral("**bold** out"), 2, 12, QStringLiteral("**bold** out")},
        // Trailing marker boundary + other end crosses element -> include closing marker.
        {QStringLiteral("in **bold**"), 0, 9, QStringLiteral("in **bold**")},
        // Body only -> do not include either marker.
        {QStringLiteral("**bold** out"), 2, 6, QStringLiteral("bold")},
        // Mid-body boundary -> do not pull in unselected characters or markers.
        {QStringLiteral("**bold** out"), 4, 12, QStringLiteral("ld** out")},
        {QStringLiteral("in **bold**"), 0, 7, QStringLiteral("in **bo")},
        // Nested markers: ***bold italic*** out.
        {QStringLiteral("***bold italic*** out"), 3, 21, QStringLiteral("***bold italic*** out")},
        {QStringLiteral("***bold italic*** out"), 3, 14, QStringLiteral("bold italic")},
        // Partially nested: **bold *italic*** and in **bold *italic***.
        {QStringLiteral("**bold *italic***"), 2, 14, QStringLiteral("bold *italic*")},
        {QStringLiteral("in **bold *italic***"), 0, 17, QStringLiteral("in **bold *italic***")},
        // Adjacent elements: **bold***italic*.
        {QStringLiteral("**bold***italic*"), 2, 15, QStringLiteral("**bold***italic*")},
    };
    for (const auto &c : cases) {
      Fixture f(c.source, -1, -1, makeConfig(false));
      QVERIFY(!renderConcealEditor(f).isNull());
      waitForConcealPublication(f);
      QTextCursor cursor = f.edit()->textCursor();
      cursor.setPosition(c.rawStart);
      cursor.setPosition(c.rawEnd, QTextCursor::KeepAnchor);
      f.edit()->setTextCursor(cursor);
      QCOMPARE(f.edit()->selectedText(), c.expected);
      f.edit()->copy();
      QCOMPARE(QApplication::clipboard()->text(), c.expected);
    }
  }

  // 2. Reversible live drag, typing, paste, auto-bracket wrapping, Enter, Cut, and concealment
  //    toggle refresh in Normal mode.
  {
    const QString source = QStringLiteral("**bold** out");
    Fixture f(source, -1, -1, makeConfig(false));
    QVERIFY(!renderConcealEditor(f).isNull());
    waitForConcealPublication(f);

    auto *doc = f.editor()->document();
    const auto pointAt = [&](int p_pos, int p_dx = 0) {
      QTextCursor cursor(doc);
      cursor.setPosition(p_pos);
      QPoint pt = f.edit()->cursorRect(cursor).center();
      pt.rx() += p_dx;
      return pt;
    };

    // Reversible drag: extend past element (expands to "**bold** out"), then retreat to body
    // ("bold") before release — anchor stays at 2 so markers are excluded again.
    QWidget *vp = f.edit()->viewport();
    const QPoint startPt = pointAt(2, -4);
    const QPoint afterBodyPt = pointAt(6);
    const QPoint eolPt = pointAt(12, 16);
    QTest::mousePress(vp, Qt::LeftButton, Qt::NoModifier, startPt, 0);
    QMouseEvent moveOut(QEvent::MouseMove, eolPt, vp->mapToGlobal(eolPt), Qt::NoButton,
                        Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(vp, &moveOut);
    QCOMPARE(f.edit()->selectedText(), QStringLiteral("**bold** out"));
    QMouseEvent moveBack(QEvent::MouseMove, afterBodyPt, vp->mapToGlobal(afterBodyPt), Qt::NoButton,
                         Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(vp, &moveBack);
    QTest::mouseRelease(vp, Qt::LeftButton, Qt::NoModifier, afterBodyPt, 0);
    QCOMPARE(f.edit()->selectedText(), QStringLiteral("bold"));

    // Helper to select raw [2, 12) ("**|bold** out|").
    const auto selectRaw = [&](int p_start, int p_end) {
      QTextCursor cur = f.edit()->textCursor();
      cur.setPosition(p_start);
      cur.setPosition(p_end, QTextCursor::KeepAnchor);
      f.edit()->setTextCursor(cur);
    };

    // Typing over expanded selection replaces the whole "**bold** out", not leaving "**X**".
    selectRaw(2, 12);
    QTest::keyClicks(f.edit(), QStringLiteral("X"), Qt::NoModifier, 0);
    QCOMPARE(f.text(), QStringLiteral("X"));
    f.edit()->undo();
    waitForConcealPublication(f);
    QCOMPARE(f.text(), source);

    // Paste over expanded selection replaces "**bold** out" cleanly.
    selectRaw(2, 12);
    QApplication::clipboard()->setText(QStringLiteral("Y"));
    f.edit()->paste();
    QCOMPARE(f.text(), QStringLiteral("Y"));
    f.edit()->undo();
    waitForConcealPublication(f);
    QCOMPARE(f.text(), source);

    // Auto-bracket wrapping wraps the effective selection: "(**bold** out)".
    selectRaw(2, 12);
    QTest::keyClicks(f.edit(), QStringLiteral("("), Qt::NoModifier, 0);
    QCOMPARE(f.text(), QStringLiteral("(**bold** out)"));
    f.edit()->undo();
    waitForConcealPublication(f);
    QCOMPARE(f.text(), source);

    // Enter over expanded selection replaces "**bold** out" with a newline (no orphan "**").
    selectRaw(2, 12);
    QTest::keyClick(f.edit(), Qt::Key_Return, Qt::NoModifier, 0);
    QCOMPARE(f.text(), QStringLiteral("\n"));
    f.edit()->undo();
    waitForConcealPublication(f);
    QCOMPARE(f.text(), source);

    // Ctrl+X (Cut) copies "**bold** out" and removes the whole range.
    selectRaw(2, 12);
    QTest::keyClick(f.edit(), Qt::Key_X, Qt::ControlModifier, 0);
    QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("**bold** out"));
    QCOMPARE(f.text(), QString());
    f.edit()->undo();
    waitForConcealPublication(f);
    QCOMPARE(f.text(), source);

    // Toggling concealment off/on with an existing raw selection refreshes effective selection
    // immediately with no stale cache.
    selectRaw(2, 12);
    QCOMPARE(f.edit()->selectedText(), QStringLiteral("**bold** out"));
    f.edit()->setCursorProjectionEnabled(false);
    QCOMPARE(f.edit()->selectedText(), QStringLiteral("bold** out"));
    f.edit()->copy();
    QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("bold** out"));
    f.edit()->setCursorProjectionEnabled(true);
    QCOMPARE(f.edit()->selectedText(), QStringLiteral("**bold** out"));
  }

  // 3. Vi mode: keyboard v$y / v$d and reverse mouse drag followed by Vi 'l' / 'h' preserve
  //    the real anchor and dynamically un-expand/re-expand.
  {
    const QString source = QStringLiteral("**bold** out");
    Fixture f(source, -1, -1, makeConfig(true));
    QVERIFY(!renderConcealEditor(f).isNull());
    waitForConcealPublication(f);
    QTest::keyClick(f.edit(), Qt::Key_Escape, Qt::NoModifier, 0);

    // Keyboard Vi Visual v$"+y yanks "**bold** out".
    QApplication::clipboard()->clear();
    setConcealCursor(f, 2);
    QTest::keyClicks(f.edit(), QStringLiteral("v$\"+y"), Qt::NoModifier, 0);
    QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("**bold** out"));

    // Reverse mouse drag from EOL (12) to 'b' (2), then Vi 'l' keeps EOL anchored and moves
    // cursor from 'b' (2) to 'o' (3) -> mid-body selection "old** out".
    auto *doc = f.editor()->document();
    const auto pointAt = [&](int p_pos, int p_dx = 0) {
      QTextCursor cursor(doc);
      cursor.setPosition(p_pos);
      QPoint pt = f.edit()->cursorRect(cursor).center();
      pt.rx() += p_dx;
      return pt;
    };
    QWidget *vp = f.edit()->viewport();
    const QPoint eolPt = pointAt(12, 16);
    const QPoint startPt = pointAt(2, -4);
    QTest::mousePress(vp, Qt::LeftButton, Qt::NoModifier, eolPt, 0);
    QMouseEvent moveLeft(QEvent::MouseMove, startPt, vp->mapToGlobal(startPt), Qt::NoButton,
                         Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(vp, &moveLeft);
    QTest::mouseRelease(vp, Qt::LeftButton, Qt::NoModifier, startPt, 0);
    QCOMPARE(f.edit()->selectedText(), QStringLiteral("**bold** out"));

    QTest::keyClicks(f.edit(), QStringLiteral("l"), Qt::NoModifier, 0);
    QCOMPARE(f.edit()->textCursor().position(), 3);
    QCOMPARE(f.edit()->selectedText(), QStringLiteral("old** out"));
    QTest::keyClicks(f.edit(), QStringLiteral("h"), Qt::NoModifier, 0);
    QCOMPARE(f.edit()->textCursor().position(), 2);
    QCOMPARE(f.edit()->selectedText(), QStringLiteral("**bold** out"));

    // Keyboard Vi Visual v$d deletes "**bold** out".
    QTest::keyClick(f.edit(), Qt::Key_Escape, Qt::NoModifier, 0);
    setConcealCursor(f, 2);
    QTest::keyClicks(f.edit(), QStringLiteral("v$d"), Qt::NoModifier, 0);
    QCOMPARE(f.text(), QString());
  }

  // 4. Formatting toggle (TypeBold) on boundary-expanded selection [2, 8) in "**bold** out"
  //    must use matching expanded bounds and remove markers cleanly -> "bold out".
  {
    const QString source = QStringLiteral("**bold** out");
    Fixture f(source, -1, -1, makeConfig(false));
    QVERIFY(!renderConcealEditor(f).isNull());
    waitForConcealPublication(f);
    QTextCursor cur = f.edit()->textCursor();
    cur.setPosition(2);
    cur.setPosition(8, QTextCursor::KeepAnchor);
    f.edit()->setTextCursor(cur);
    QCOMPARE(f.edit()->selectedText(), QStringLiteral("**bold**"));
    QVERIFY(f.editor()->handleTypeAction(TypeAction::TypeBold));
    QCOMPARE(f.text(), QStringLiteral("bold out"));
  }

  // 5. Context-menu Cut action and programmatic cut() on expanded selection copy and delete
  //    the full "**bold** out" and undo cleanly.
  {
    const QString source = QStringLiteral("**bold** out");
    Fixture f(source, -1, -1, makeConfig(false));
    QVERIFY(!renderConcealEditor(f).isNull());
    waitForConcealPublication(f);
    const auto selectRaw = [&]() {
      QTextCursor cur = f.edit()->textCursor();
      cur.setPosition(2);
      cur.setPosition(12, QTextCursor::KeepAnchor);
      f.edit()->setTextCursor(cur);
    };
    selectRaw();
    QScopedPointer<QMenu> menu(f.edit()->createStandardContextMenu(QPoint(10, 10)));
    QAction *cutAct = nullptr;
    for (QAction *act : menu->actions()) {
      if (act->objectName() == QLatin1String("edit-cut")) {
        cutAct = act;
        break;
      }
    }
    QVERIFY(cutAct != nullptr);
    QApplication::clipboard()->clear();
    cutAct->trigger();
    QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("**bold** out"));
    QCOMPARE(f.text(), QString());
    f.edit()->undo();
    waitForConcealPublication(f);
    QCOMPARE(f.text(), source);

    selectRaw();
    QApplication::clipboard()->clear();
    f.edit()->cut();
    QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("**bold** out"));
    QCOMPARE(f.text(), QString());
  }

  // 6. IME direct commit and preedit-then-commit over expanded selection replace "**bold** out"
  //    without leaving orphan "**".
  {
    const QString source = QStringLiteral("**bold** out");
    Fixture f(source, -1, -1, makeConfig(false));
    QVERIFY(!renderConcealEditor(f).isNull());
    waitForConcealPublication(f);
    const auto selectRaw = [&]() {
      QTextCursor cur = f.edit()->textCursor();
      cur.setPosition(2);
      cur.setPosition(12, QTextCursor::KeepAnchor);
      f.edit()->setTextCursor(cur);
    };

    // Direct IME commit.
    selectRaw();
    QInputMethodEvent commitEvent;
    commitEvent.setCommitString(QStringLiteral("IME"));
    QApplication::sendEvent(f.edit(), &commitEvent);
    QCOMPARE(f.text(), QStringLiteral("IME"));
    f.edit()->undo();
    waitForConcealPublication(f);
    QCOMPARE(f.text(), source);

    // Preedit followed by commit.
    selectRaw();
    QInputMethodEvent preeditEvent(QStringLiteral("pre"), {});
    QApplication::sendEvent(f.edit(), &preeditEvent);
    QInputMethodEvent finalCommit;
    finalCommit.setCommitString(QStringLiteral("DONE"));
    QApplication::sendEvent(f.edit(), &finalCommit);
    QCOMPARE(f.text(), QStringLiteral("DONE"));
    f.edit()->undo();
    if (f.text() != source) {
      f.edit()->undo();
    }
    waitForConcealPublication(f);
    QCOMPARE(f.text(), source);

    // Deletion-only IME replacement (empty commitString, replacementLength > 0).
    selectRaw();
    QInputMethodEvent deleteEvent;
    deleteEvent.setCommitString(QString(), 0, 1);
    QApplication::sendEvent(f.edit(), &deleteEvent);
    QCOMPARE(f.text(), QString());
    f.edit()->undo();
    waitForConcealPublication(f);
    QCOMPARE(f.text(), source);
  }

  // 7. Revealable (Moderate, m_keepHidden = false) concealment preset: typing and pasting over
  //    an active concealed boundary selection consume the expanded range on fallback.
  {
    auto moderateConfig = makeConcealConfig(false);
    moderateConfig->m_concealRules.setPreset(MarkdownConcealPreset::Moderate);
    const QString source = QStringLiteral("**bold** out");
    Fixture f(source, -1, -1, moderateConfig);
    QVERIFY(!renderConcealEditor(f).isNull());
    waitForConcealPublication(f);
    const auto selectRaw = [&]() {
      // Move cursor to EOL (outside "**bold**") so "**bold**" is actively concealed, then select
      // raw [2, 12) keeping cursor at 12 (outside the reveal region [0, 8]).
      QTextCursor cur = f.edit()->textCursor();
      cur.setPosition(12);
      f.edit()->setTextCursor(cur);
      waitForConcealPublication(f);
      cur.setPosition(2);
      cur.setPosition(12, QTextCursor::KeepAnchor);
      f.edit()->setTextCursor(cur);
    };
    selectRaw();
    QCOMPARE(f.edit()->selectedText(), QStringLiteral("**bold** out"));
    QTest::keyClicks(f.edit(), QStringLiteral("Z"), Qt::NoModifier, 0);
    QCOMPARE(f.text(), QStringLiteral("Z"));
    f.edit()->undo();
    waitForConcealPublication(f);
    QCOMPARE(f.text(), source);

    selectRaw();
    QApplication::clipboard()->setText(QStringLiteral("PASTE"));
    f.edit()->paste();
    QCOMPARE(f.text(), QStringLiteral("PASTE"));
  }

  // 8. One-character Vi Visual selection (overridden selection with collapsed QTextCursor):
  //    programmatic cut() must still copy the selected char to clipboard, remove it, and undo.
  {
    const QString source = QStringLiteral("**bold** out");
    Fixture f(source, -1, -1, makeConfig(true));
    QVERIFY(!renderConcealEditor(f).isNull());
    waitForConcealPublication(f);
    QTest::keyClick(f.edit(), Qt::Key_Escape, Qt::NoModifier, 0);
    setConcealCursor(f, 2);
    QTest::keyClicks(f.edit(), QStringLiteral("v"), Qt::NoModifier, 0);
    QVERIFY(!f.edit()->textCursor().hasSelection());
    QCOMPARE(f.edit()->selectedText(), QStringLiteral("b"));
    QApplication::clipboard()->clear();
    f.edit()->cut();
    QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("b"));
    QCOMPARE(f.text(), QStringLiteral("**old** out"));
    f.edit()->undo();
    waitForConcealPublication(f);
    QCOMPARE(f.text(), source);
  }
}

void TestMarkdownEditor::testPersistentConcealDirectCleanup_data() {
  QTest::addColumn<QString>("action");
  QTest::addColumn<QString>("expected");
  QTest::newRow("cleanup") << QString() << QStringLiteral("a");
  QTest::newRow("undo-before-idle") << QStringLiteral("undo") << QStringLiteral("**bold**a");
  QTest::newRow("reset-before-idle") << QStringLiteral("reset") << QStringLiteral("**fresh**a");
  QTest::newRow("body-restored") << QStringLiteral("restore") << QStringLiteral("**z**a");
  QTest::newRow("marker-changed") << QStringLiteral("marker") << QStringLiteral("*!**a");
  QTest::newRow("read-only") << QStringLiteral("read-only") << QStringLiteral("****a");
}

void TestMarkdownEditor::testPersistentConcealDirectCleanup() {
  QFETCH(QString, action);
  QFETCH(QString, expected);
  auto config = makeConcealConfig();
  config->m_concealRules.set(MarkdownConcealElement::StrongMarkers,
                             MarkdownConcealHideSyntax{true});
  const QString source = QStringLiteral("**bold**a");
  Fixture f(source, -1, -1, config);
  QVERIFY(!renderConcealEditor(f).isNull());
  waitForConcealPublication(f);
  auto *doc = f.editor()->document();
  doc->clearUndoRedoStacks();
  // Bypass the owned deletion path: cleanup must track this exact mutation lineage.
  QTextCursor cursor(doc);
  cursor.setPosition(2);
  cursor.setPosition(6, QTextCursor::KeepAnchor);
  cursor.removeSelectedText();
  if (action == QLatin1String("undo")) {
    f.edit()->undo();
  } else if (action == QLatin1String("reset")) {
    f.editor()->setText(expected);
  } else if (action == QLatin1String("restore")) {
    cursor.setPosition(2);
    cursor.insertText(QStringLiteral("z"));
  } else if (action == QLatin1String("marker")) {
    cursor.setPosition(1);
    cursor.setPosition(2, QTextCursor::KeepAnchor);
    cursor.insertText(QStringLiteral("!"));
  } else if (action == QLatin1String("read-only")) {
    f.edit()->setReadOnly(true);
  }
  waitForConcealPublication(f);
  QTRY_COMPARE(f.text(), expected);
  if (action == QLatin1String("undo")) {
    QVERIFY(doc->isRedoAvailable());
    f.edit()->redo();
    // Replaying the original direct mutation must not generate a new cleanup command.
    waitForConcealPublication(f);
    QCOMPARE(f.text(), QStringLiteral("****a"));
    QVERIFY(!doc->isRedoAvailable());
  } else if (action == QLatin1String("read-only")) {
    setConcealCursor(f, f.text().size());
    QTest::keyClick(f.edit(), Qt::Key_Backspace, Qt::NoModifier, 0);
    QCOMPARE(f.text(), expected);
  }
}

void TestMarkdownEditor::testPersistentConcealIme_data() {
  QTest::addColumn<QString>("committed");
  QTest::newRow("replace-body") << QStringLiteral("\u4e2d\u6587");
  QTest::newRow("delete-body") << QString();
}

void TestMarkdownEditor::testPersistentConcealIme() {
  QFETCH(QString, committed);
  auto config = makeConcealConfig();
  config->m_concealRules.set(MarkdownConcealElement::StrongMarkers,
                             MarkdownConcealHideSyntax{true});
  const QString source = QStringLiteral("**bold**a");
  Fixture f(source, -1, -1, config);
  QVERIFY(!renderConcealEditor(f).isNull());
  waitForConcealPublication(f);
  setConcealCursor(f, 3);
  auto *doc = f.editor()->document();
  doc->clearUndoRedoStacks();
  QInputMethodEvent preedit(QStringLiteral("ru"), {});
  QCoreApplication::sendEvent(f.edit(), &preedit);
  QCOMPARE(f.text(), source);
  doc->documentLayout()->blockBoundingRect(doc->firstBlock());
  auto *layout = doc->firstBlock().layout();
  QVERIFY(!layout->preeditAreaText().isEmpty());
  const auto line = layout->lineForTextPosition(0);
  QVERIFY(line.isValid());
  QVERIFY(qAbs(line.cursorToX(2) - line.cursorToX(0)) < 0.1);
  QVERIFY(qAbs(line.cursorToX(10) - line.cursorToX(8)) < 0.1);
  QVERIFY(!doc->isUndoAvailable());
  QInputMethodEvent commit;
  commit.setCommitString(committed, -1, 4);
  QCoreApplication::sendEvent(f.edit(), &commit);
  const QString expected = committed.isEmpty()
                               ? QStringLiteral("a")
                               : QStringLiteral("**") + committed + QStringLiteral("**a");
  QTRY_COMPARE(f.text(), expected);
  waitForConcealPublication(f);
  QCOMPARE(f.text(), expected);
  if (!committed.isEmpty()) {
    QVERIFY(qAbs(concealConfigRangeWidth(f, 0, 2)) < 0.1);
    QVERIFY(qAbs(concealConfigRangeWidth(f, 2 + committed.size(), 4 + committed.size())) < 0.1);
  }
}

void TestMarkdownEditor::testPersistentConcealRevealPolicies() {
  auto config = makeConcealConfig();
  config->m_concealRules.set(MarkdownConcealElement::StrongMarkers,
                             MarkdownConcealHideSyntax{true});
  config->m_concealRules.set(MarkdownConcealElement::LinkSyntax, MarkdownConcealHideSyntax{});
  config->m_concealRules.set(MarkdownConcealElement::LinkUrl);
  const QString url = QStringLiteral("abcdefghijklmnopqrstuvwxyz");
  const QString source = QStringLiteral("**bold** [label](") + url + QStringLiteral(") tail");
  Fixture f(source, -1, -1, config);
  QVERIFY(!renderConcealEditor(f).isNull());
  waitForConcealPublication(f);
  setConcealCursor(f, 11);
  QVERIFY(concealConfigRangeWidth(f, 9, 10) > 1);
  concealConfigVerifyWidth(f, 17, 43, QStringLiteral("abcde\u00b7\u00b7\u00b7opqrstuvwxyz"));
  setConcealCursor(f, 20);
  concealConfigVerifyWidth(f, 17, 43, url);
  QVERIFY(qAbs(concealConfigRangeWidth(f, 0, 2)) < 0.1);
  QVERIFY(qAbs(concealConfigRangeWidth(f, 6, 8)) < 0.1);
  QCOMPARE(f.text(), source);
}

void TestMarkdownEditor::testConcealResetAfterLargeDocument() {
  auto config = makeConcealConfig();
  config->m_concealRules.set(MarkdownConcealElement::HeadingMarkers,
                             MarkdownConcealHideSyntax{true});
  config->m_concealRules.set(MarkdownConcealElement::StrongMarkers,
                             MarkdownConcealHideSyntax{true});
  config->m_concealRules.set(MarkdownConcealElement::LinkUrl);

  const QString url = QStringLiteral("abcdefghijklmnopqrstuvwxyz");
  const QString compact = QStringLiteral("abcde\u00b7\u00b7\u00b7opqrstuvwxyz");
  QString large;
  for (int i = 0; i < 120; ++i) {
    large += QStringLiteral("# Heading %1 with **bold** and [link](%2)\n").arg(i).arg(url);
  }
  large += QStringLiteral("outside");

  auto verifyLargeActive = [&](Fixture &p_fixture) {
    waitForConcealPublication(p_fixture);
    const QTextBlock deepBlock = p_fixture.editor()->document()->findBlockByNumber(90);
    QVERIFY(deepBlock.isValid());
    const int blockStart = deepBlock.position();
    const int strongStart = blockStart + deepBlock.text().indexOf(QStringLiteral("**bold**"));
    const int urlStart = blockStart + deepBlock.text().indexOf(url);
    QVERIFY(qAbs(concealConfigRangeWidth(p_fixture, blockStart, blockStart + 2)) < 0.1);
    QVERIFY(qAbs(concealConfigRangeWidth(p_fixture, strongStart, strongStart + 2)) < 0.1);
    concealConfigVerifyWidth(p_fixture, urlStart, urlStart + url.size(), compact);
    setConcealCursor(p_fixture, blockStart + 2);
  };

  // 1. setText() replacement (external reload path: QTextDocumentPrivate::clear() shrinks >64
  // blocks back to 64).
  {
    Fixture f(large, -1, -1, config);
    QVERIFY(!renderConcealEditor(f).isNull());
    verifyLargeActive(f);

    const QString replacement = QStringLiteral("# Replaced **short** [x](%1)\noutside").arg(url);
    f.editor()->setText(replacement);
    waitForConcealPublication(f);
    QCOMPARE(f.text(), replacement);
    const int strongStart = replacement.indexOf(QStringLiteral("**short**"));
    const int urlStart = replacement.indexOf(url);
    QVERIFY(qAbs(concealConfigRangeWidth(f, 0, 2)) < 0.1);
    QVERIFY(qAbs(concealConfigRangeWidth(f, strongStart, strongStart + 2)) < 0.1);
    concealConfigVerifyWidth(f, urlStart, urlStart + url.size(), compact);
  }

  // 2. Bare document()->clear() with both undo enabled and undo disabled.
  for (bool undoEnabled : {true, false}) {
    Fixture f(large, -1, -1, config);
    f.editor()->document()->setUndoRedoEnabled(undoEnabled);
    QVERIFY(!renderConcealEditor(f).isNull());
    verifyLargeActive(f);

    f.editor()->document()->clear();
    QCOMPARE(f.text(), QString());
    QCOMPARE(f.editor()->document()->blockCount(), 1);

    const QString reloaded = QStringLiteral("# Reloaded **ok**\noutside");
    f.editor()->setText(reloaded);
    waitForConcealPublication(f);
    QCOMPARE(f.text(), reloaded);
    const int strongStart = reloaded.indexOf(QStringLiteral("**ok**"));
    QVERIFY(qAbs(concealConfigRangeWidth(f, 0, 2)) < 0.1);
    QVERIFY(qAbs(concealConfigRangeWidth(f, strongStart, strongStart + 2)) < 0.1);
  }
}

void TestMarkdownEditor::testConcealMultiblockDeletionAndRecycledBlock() {
  auto config = makeConcealConfig();
  config->m_concealRules.set(MarkdownConcealElement::HeadingMarkers,
                             MarkdownConcealHideSyntax{true});
  config->m_concealRules.set(MarkdownConcealElement::StrongMarkers,
                             MarkdownConcealHideSyntax{true});

  // Part A: cursor-driven deletion of >70 blocks while conceal groups survive before and after.
  {
    QString source = QStringLiteral("# Top **first**\n");
    const int deleteStart = source.size();
    for (int i = 0; i < 80; ++i) {
      source += QStringLiteral("# Middle %1 **drop**\n").arg(i);
    }
    const int deleteEnd = source.size();
    source += QStringLiteral("# Tail **last**\noutside");

    Fixture f(source, -1, -1, config);
    QVERIFY(!renderConcealEditor(f).isNull());
    waitForConcealPublication(f);
    const int tailBefore = source.indexOf(QStringLiteral("**last**"));
    QVERIFY(qAbs(concealConfigRangeWidth(f, tailBefore, tailBefore + 2)) < 0.1);

    QTextCursor cursor(f.editor()->document());
    cursor.setPosition(deleteStart);
    cursor.setPosition(deleteEnd, QTextCursor::KeepAnchor);
    cursor.removeSelectedText();

    const QString afterDelete = f.text();
    const int topStrong = afterDelete.indexOf(QStringLiteral("**first**"));
    const int tailStrong = afterDelete.indexOf(QStringLiteral("**last**"));
    QVERIFY(qAbs(concealConfigRangeWidth(f, 0, 2)) < 0.1);
    QVERIFY(qAbs(concealConfigRangeWidth(f, topStrong, topStrong + 2)) < 0.1);
    QVERIFY(qAbs(concealConfigRangeWidth(f, tailStrong, tailStrong + 2)) < 0.1);

    f.edit()->undo();
    QCOMPARE(f.text(), source);
    waitForConcealPublication(f);
    QVERIFY(qAbs(concealConfigRangeWidth(f, tailBefore, tailBefore + 2)) < 0.1);

    f.edit()->redo();
    QCOMPARE(f.text(), afterDelete);
    waitForConcealPublication(f);
    QVERIFY(qAbs(concealConfigRangeWidth(f, tailStrong, tailStrong + 2)) < 0.1);
  }

  // Part B: atomic newline replacement deletes and recreates the following block, recycling its
  // QFragmentMap index. Conceal geometry and persistent-marker navigation must survive
  // synchronously before any parser republication.
  {
    const QString source = QStringLiteral("prefix\n**bold**a\nsuffix");
    Fixture f(source, -1, -1, config);
    QVERIFY(!renderConcealEditor(f).isNull());
    waitForConcealPublication(f);
    const int boldStart = source.indexOf(QStringLiteral("**bold**"));
    QVERIFY(qAbs(concealConfigRangeWidth(f, boldStart, boldStart + 2)) < 0.1);
    QVERIFY(qAbs(concealConfigRangeWidth(f, boldStart + 6, boldStart + 8)) < 0.1);

    QTextCursor cursor(f.editor()->document());
    cursor.setPosition(6);
    cursor.setPosition(7, QTextCursor::KeepAnchor);
    cursor.insertText(QStringLiteral("\n"));

    // Assert synchronously BEFORE waitForConcealPublication().
    QCOMPARE(f.text(), source);
    QVERIFY(qAbs(concealConfigRangeWidth(f, boldStart, boldStart + 2)) < 0.1);
    QVERIFY(qAbs(concealConfigRangeWidth(f, boldStart + 6, boldStart + 8)) < 0.1);
    setConcealCursor(f, boldStart);
    QCOMPARE(f.edit()->textCursor().position(), boldStart + 2);
    QTest::keyClick(f.edit(), Qt::Key_Right, Qt::NoModifier, 0);
    QCOMPARE(f.edit()->textCursor().position(), boldStart + 3);

    f.edit()->undo();
    QCOMPARE(f.text(), source);
    waitForConcealPublication(f);
    QVERIFY(qAbs(concealConfigRangeWidth(f, boldStart, boldStart + 2)) < 0.1);
    f.edit()->redo();
    QCOMPARE(f.text(), source);
    waitForConcealPublication(f);
    QVERIFY(qAbs(concealConfigRangeWidth(f, boldStart, boldStart + 2)) < 0.1);
  }
}

void TestMarkdownEditor::testConcealDeferredCursorClearedOnReset() {
  auto config = makeConcealConfig();
  config->m_concealRules.set(MarkdownConcealElement::LinkUrl);

  const QString url = QStringLiteral("abcdefghijklmnopqrstuvwxyz");
  const QString compact = QStringLiteral("abcde\u00b7\u00b7\u00b7opqrstuvwxyz");
  const QString initial = QStringLiteral("[a](%1) tail\noutside").arg(url);
  const QString replacement = QStringLiteral("[b](%1) tail\noutside").arg(url);
  const int urlStart = replacement.indexOf(url);

  Fixture f(initial, -1, -1, config);
  QVERIFY(!renderConcealEditor(f).isNull());
  waitForConcealPublication(f);
  auto *docLayout = f.editor()->document()->documentLayout();
  auto *layout = static_cast<TextDocumentLayout *>(docLayout);
  QVERIFY(docLayout);

  // Queue a deferred cursor position inside the link while layout is busy, then reset the
  // document before the idle flush runs.
  bool queuedWhileBusy = false;
  QObject observer;
  QObject::connect(docLayout, &QAbstractTextDocumentLayout::documentSizeChanged, &observer, [&]() {
    if (!queuedWhileBusy && layout->isBusy()) {
      queuedWhileBusy = true;
      setConcealCursor(f, urlStart + 3);
    }
  });
  QTextCursor trigger(f.editor()->document());
  trigger.setPosition(initial.size());
  trigger.insertText(QStringLiteral("\nextra line"));
  QVERIFY(queuedWhileBusy);

  // Replace the document before idle flush while suppressing QTextEdit's own
  // cursorPositionChanged notification, so only clearConcealState() can drop
  // the queued deferred cursor (urlStart + 3).
  {
    const QSignalBlocker blockEditSignals(f.edit());
    f.editor()->setText(replacement);
  }
  QCOMPARE(f.edit()->textCursor().position(), 0);
  waitForConcealPublication(f);
  concealConfigVerifyWidth(f, urlStart, urlStart + url.size(), compact);
}

void TestMarkdownEditor::testConcealNestedAndMultilineSyntax() {
  auto config = makeConcealConfig();
  config->m_concealRules.set(MarkdownConcealElement::StrongMarkers, MarkdownConcealHideSyntax{});
  config->m_concealRules.set(MarkdownConcealElement::LinkSyntax, MarkdownConcealHideSyntax{});
  config->m_concealRules.set(MarkdownConcealElement::LinkUrl);
  const auto source = QStringLiteral("**[label](abcdefghijklmnopqrstuvwxyz)** tail\n\noutside");
  Fixture f(source, -1, -1, config);
  QVERIFY(!renderConcealEditor(f).isNull());
  waitForConcealPublication(f);
  const int urlStart = source.indexOf(QStringLiteral("abcdefghijklmnopqrstuvwxyz"));
  const int urlEnd = urlStart + 26;
  QVERIFY(qAbs(concealConfigRangeWidth(f, 0, 3)) < 0.1);
  QVERIFY(qAbs(concealConfigRangeWidth(f, urlStart, urlEnd)) < 0.1);
  // Revealing the outer link lets the independent URL policy shorten its destination.
  setConcealCursor(f, 4);
  QVERIFY(concealConfigRangeWidth(f, 0, 3) > 1);
  concealConfigVerifyWidth(f, urlStart, urlEnd,
                           QStringLiteral("abcde\u00b7\u00b7\u00b7opqrstuvwxyz"));
  setConcealCursor(f, urlStart + 5);
  concealConfigVerifyWidth(f, urlStart, urlEnd, QStringLiteral("abcdefghijklmnopqrstuvwxyz"));
  QCOMPARE(f.text(), source);

  const auto multiline = QStringLiteral("**first\nmiddle\nlast** tail\n\noutside");
  Fixture m(multiline, -1, -1, config);
  QVERIFY(!renderConcealEditor(m).isNull());
  waitForConcealPublication(m);
  const int close = multiline.indexOf(QStringLiteral("** tail"));
  QVERIFY(qAbs(concealConfigRangeWidth(m, 0, 2)) < 0.1);
  QVERIFY(qAbs(concealConfigRangeWidth(m, close, close + 2)) < 0.1);
  setConcealCursor(m, multiline.indexOf(QStringLiteral("middle")) + 2);
  QVERIFY(concealConfigRangeWidth(m, 0, 2) > 1);
  QVERIFY(concealConfigRangeWidth(m, close, close + 2) > 1);
  setConcealCursor(m, multiline.size());
  QVERIFY(qAbs(concealConfigRangeWidth(m, 0, 2)) < 0.1);
  QVERIFY(qAbs(concealConfigRangeWidth(m, close, close + 2)) < 0.1);
  // A change in the visible middle block invalidates both distant delimiter runs immediately.
  QTextCursor edit(m.editor()->document());
  edit.setPosition(multiline.indexOf(QStringLiteral("middle")) + 2);
  edit.insertText(QStringLiteral("X"));
  QVERIFY(concealConfigRangeWidth(m, 0, 2) > 1);
  QVERIFY(concealConfigRangeWidth(m, close + 1, close + 3) > 1);
  m.edit()->undo();
  QCOMPARE(m.text(), multiline);
  setConcealCursor(m, multiline.size());
  waitForConcealPublication(m);
  QVERIFY(qAbs(concealConfigRangeWidth(m, 0, 2)) < 0.1);
  QVERIFY(qAbs(concealConfigRangeWidth(m, close, close + 2)) < 0.1);
}

void TestMarkdownEditor::testConcealHeadingAndFormulaBoundaries() {
  auto config = makeConcealConfig();
  config->m_concealRules.set(MarkdownConcealElement::HeadingMarkers, MarkdownConcealHideSyntax{});
  config->m_concealRules.set(MarkdownConcealElement::InlineFormulaMarkers,
                             MarkdownConcealHideSyntax{});
  for (const auto &element : {QStringLiteral("### Heading ###"), QStringLiteral("$x + y$"),
                              QStringLiteral("$$x + y$$")}) {
    const auto source = QStringLiteral("outside\n\n") + element;
    Fixture f(source, 0, 0, config);
    QVERIFY(!renderConcealEditor(f).isNull());
    waitForConcealPublication(f);
    const int start = source.size() - element.size();
    const int prefix = element.startsWith(QLatin1Char('#'))       ? 3
                       : element.startsWith(QStringLiteral("$$")) ? 2
                                                                  : 1;
    QVERIFY(qAbs(concealConfigRangeWidth(f, start, start + prefix)) < 0.1);
    setConcealCursor(f, source.size());
    QVERIFY(concealConfigRangeWidth(f, start, start + prefix) > 1);
    QCOMPARE(f.text(), source);
    QVERIFY(!f.editor()->document()->isUndoAvailable());
  }
  // Neither Setext underlines nor multiline display-math fences belong to these rules.
  const auto excluded = QStringLiteral("Setext\n======\n\n$$\nx + y\n$$\n\noutside");
  Fixture f(excluded, -1, -1, config);
  QVERIFY(!renderConcealEditor(f).isNull());
  waitForConcealPublication(f);
  for (const auto &token : {QStringLiteral("======"), QStringLiteral("$$")}) {
    const int start = excluded.indexOf(token);
    QVERIFY(concealConfigRangeWidth(f, start, start + token.size()) > 1);
  }
}

void TestMarkdownEditor::testConcealModerateEndInsertionNoFlicker() {
  auto config = makeConcealConfig();
  config->m_concealRules.setPreset(MarkdownConcealPreset::Moderate);
  const auto source = QStringLiteral("# abc\n\noutside");
  Fixture f(source, 0, 5, config);
  QVERIFY(!renderConcealEditor(f).isNull());
  waitForConcealPublication(f);

  // Caret sits at the end of `# abc`, so `# ` is revealed.
  QVERIFY(concealConfigRangeWidth(f, 0, 2) > 1);

  QSignalSpy publications(f.editor()->getHighlighter(), &MarkdownHighlighter::concealRangesUpdated);
  QTest::keyClick(f.edit(), Qt::Key_D, Qt::NoModifier, 0);
  QCOMPARE(f.text(), QStringLiteral("# abcd\n\noutside"));
  QCOMPARE(f.edit()->textCursor().position(), 6);
  // Before async reparse completes, `# ` must stay revealed rather than hiding and flashing back.
  QCOMPARE(publications.count(), 0);
  QVERIFY(concealConfigRangeWidth(f, 0, 2) > 1);

  waitForConcealPublication(f);
  QVERIFY(publications.count() > 0);
  QVERIFY(concealConfigRangeWidth(f, 0, 2) > 1);

  // Leaving the heading conceals `# ` again.
  setConcealCursor(f, f.text().size());
  QVERIFY(qAbs(concealConfigRangeWidth(f, 0, 2)) < 0.1);

  // Text after a paired delimiter is outside it, whereas closing ATX hashes
  // become heading content. Neither should flicker while waiting for a parse.
  for (const auto &line : {QStringLiteral("**abc**"), QStringLiteral("## abc ##")}) {
    const bool heading = line.startsWith(QLatin1Char('#'));
    Fixture edge(line, 0, line.size(), config);
    QVERIFY(!renderConcealEditor(edge).isNull());
    waitForConcealPublication(edge);
    const auto revealed = [&]() { return concealConfigRangeWidth(edge, 0, 2) > 1; };
    QVERIFY(revealed());
    QSignalSpy updates(edge.editor()->getHighlighter(), &MarkdownHighlighter::concealRangesUpdated);
    QTest::keyClick(edge.edit(), Qt::Key_D, Qt::NoModifier, 0);
    QCOMPARE(edge.text(), line + QLatin1Char('d'));
    QCOMPARE(updates.count(), 0);
    QCOMPARE(revealed(), heading);
    waitForConcealPublication(edge);
    QCOMPARE(revealed(), heading);
    setConcealCursor(edge, line.size());
    QVERIFY(revealed());
  }

  // Destination-shortening groups (m_revealAtEnd == false) remain shortened on edge insertion.
  const auto url = QStringLiteral("abcdefghijklmnopqrstuvwxyz");
  const auto compact = QStringLiteral("abcde\u00b7\u00b7\u00b7opqrstuvwxyz");
  const auto urlSource = QStringLiteral("[x](") + url + QStringLiteral(") tail");
  const int urlStart = urlSource.indexOf(url);
  const int urlEnd = urlStart + url.size();
  auto passiveConfig = makeConcealConfig();
  passiveConfig->m_concealRules.setPreset(MarkdownConcealPreset::Passive);
  Fixture pf(urlSource, 0, urlEnd, passiveConfig);
  QVERIFY(!renderConcealEditor(pf).isNull());
  waitForConcealPublication(pf);
  concealConfigVerifyWidth(pf, urlStart, urlEnd, compact);
  QSignalSpy passivePublications(pf.editor()->getHighlighter(),
                                 &MarkdownHighlighter::concealRangesUpdated);
  QTest::keyClick(pf.edit(), Qt::Key_A, Qt::NoModifier, 0);
  QCOMPARE(passivePublications.count(), 0);
  concealConfigVerifyWidth(pf, urlStart, urlEnd, compact);
}

void TestMarkdownEditor::testConcealCustomDestinationRule() {
  const auto source = QStringLiteral("[label](abcdefghijklmnopqrstuvwxyz) tail\n\noutside");
  auto config = makeConcealConfig();
  config->m_concealRules.set(MarkdownConcealElement::LinkUrl,
                             MarkdownConcealShortenDestination{0, 1, 2, QStringLiteral("<>")});
  Fixture f(source, -1, -1, config);
  QVERIFY(!renderConcealEditor(f).isNull());
  waitForConcealPublication(f);
  const int start = source.indexOf(QStringLiteral("abcdefghijklmnopqrstuvwxyz"));
  concealConfigVerifyWidth(f, start, start + 26, QStringLiteral("a<>yz"));
  // A compact spelling must actually shorten the destination; oversized options reveal it.
  config->m_concealRules.set(
      MarkdownConcealElement::LinkUrl,
      MarkdownConcealShortenDestination{0, INT_MAX, 2, QStringLiteral("<>")});
  f.editor()->setConfig(config);
  concealConfigVerifyWidth(f, start, start + 26, QStringLiteral("abcdefghijklmnopqrstuvwxyz"));
  QCOMPARE(f.text(), source);
  QVERIFY(!f.editor()->document()->isUndoAvailable());
}

void TestMarkdownEditor::testConcealCaretAndViMotion() {
  const auto alphabet = QStringLiteral("abcdefghijklmnopqrstuvwxyz");
  const auto compact = QStringLiteral("abcde\u00b7\u00b7\u00b7opqrstuvwxyz");
  const auto source = QStringLiteral("[x](") + alphabet + QStringLiteral(") tail\nother block");
  const int start = source.indexOf(alphabet);
  const int end = start + alphabet.size();
  auto config = makeConcealConfig(true);
  config->m_concealRules.set(MarkdownConcealElement::LinkUrl);
  Fixture fixture(source, 0, start - 1, config);
  QVERIFY(!renderConcealEditor(fixture).isNull());
  QTRY_VERIFY_WITH_TIMEOUT(fixture.edit()->hasFocus(), 5000);
  waitForConcealPublication(fixture);
  auto edit = fixture.edit();
  QTest::keyClick(edit, Qt::Key_Escape);
  setConcealCursor(fixture, start - 1);
  QCOMPARE(source.at(edit->textCursor().position()), QLatin1Char('('));
  concealConfigVerifyWidth(fixture, start, end, compact);
  concealConfigSaveImage(renderConcealEditor(fixture), QStringLiteral("conceal-vi-compact.png"));
  QTest::keyClicks(edit, QStringLiteral("5l"));
  QCOMPARE(edit->textCursor().position(), start + 4);
  concealConfigVerifyWidth(fixture, start, end, alphabet);
  QCOMPARE(fixture.text(), source);
  concealConfigSaveImage(renderConcealEditor(fixture), QStringLiteral("conceal-vi-revealed.png"));
  setConcealCursor(fixture, start);
  QTest::keyClicks(edit, QStringLiteral("5l"));
  QCOMPARE(edit->textCursor().position(), start + 5);
  concealConfigVerifyWidth(fixture, start, end, alphabet);

  // Crossing either retained endpoint by keyboard reveals the entire URL.
  setConcealCursor(fixture, start - 1);
  QTest::keyClicks(edit, QStringLiteral("l"));
  QCOMPARE(edit->textCursor().position(), start);
  concealConfigVerifyWidth(fixture, start, end, alphabet);
  QTest::keyClicks(edit, QStringLiteral("h"));
  QCOMPARE(edit->textCursor().position(), start - 1);
  concealConfigVerifyWidth(fixture, start, end, compact);
  setConcealCursor(fixture, end);
  QTest::keyClicks(edit, QStringLiteral("h"));
  QCOMPARE(edit->textCursor().position(), end - 1);
  concealConfigVerifyWidth(fixture, start, end, alphabet);
  QTest::keyClicks(edit, QStringLiteral("l"));
  QCOMPARE(edit->textCursor().position(), end);
  concealConfigVerifyWidth(fixture, start, end, compact);

  for (int endpoint : {start, end - 1}) {
    setConcealCursor(fixture, endpoint);
    QCOMPARE(edit->textCursor().position(), endpoint);
    concealConfigVerifyWidth(fixture, start, end, alphabet);
    setConcealCursor(fixture, fixture.blockEnd(1));
    concealConfigVerifyWidth(fixture, start, end, compact);
  }
  for (int endpoint : {start, end - 1}) {
    setConcealCursor(fixture, fixture.blockEnd(1));
    QVERIFY(!renderConcealEditor(fixture).isNull());
    const auto glyph = concealConfigViewportRange(fixture, endpoint, endpoint + 1);
    const QPoint point(qRound(glyph.left() + glyph.width() / 4), qRound(glyph.center().y()));
    QCOMPARE(edit->cursorForPosition(point).position(), endpoint);
    QTest::mouseClick(edit->viewport(), Qt::LeftButton, Qt::NoModifier, point);
    QCOMPARE(edit->textCursor().position(), endpoint);
    concealConfigVerifyWidth(fixture, start, end, alphabet);
    QTest::keyClicks(edit, QStringLiteral("$"));
    QCOMPARE(edit->textCursor().position(), fixture.blockEnd(0) - 1);
    concealConfigVerifyWidth(fixture, start, end, compact);
  }
  setConcealCursor(fixture, start + 4);
  QTest::keyClicks(edit, QStringLiteral("j"));
  QCOMPARE(edit->textCursor().blockNumber(), 1);
  concealConfigVerifyWidth(fixture, start, end, compact);
  setConcealCursor(fixture, start - 1);
  QTest::keyClicks(edit, QStringLiteral("999l"));
  QCOMPARE(edit->textCursor().position(), fixture.blockEnd(0) - 1);
  QTest::keyClicks(edit, QStringLiteral("5l"));
  QCOMPARE(edit->textCursor().position(), fixture.blockEnd(0) - 1);
  concealConfigVerifyWidth(fixture, start, end, compact);
  QCOMPARE(fixture.text(), source);
  QVERIFY(!fixture.editor()->document()->isUndoAvailable());

  // Inclusive Vi selection crosses both delimiters. Its moving source caret is
  // outside the URL, so selecting the middle does not itself reveal the range.
  setConcealCursor(fixture, start - 1);
  QTest::keyClicks(edit, QStringLiteral("v27l"));
  QCOMPARE(edit->textCursor().position(), end);
  QCOMPARE(edit->selectedText(), QStringLiteral("(") + alphabet + QLatin1Char(')'));
  concealConfigVerifyWidth(fixture, start, end, compact);
  QTest::keyClicks(edit, QStringLiteral("d"));
  const auto deleted = QStringLiteral("[x] tail\nother block");
  QCOMPARE(fixture.text(), deleted);
  QTest::keyClicks(edit, QStringLiteral("u"));
  QCOMPARE(fixture.text(), source);
  QTest::keyClick(edit, Qt::Key_R, Qt::ControlModifier);
  QCOMPARE(fixture.text(), deleted);
  QTest::keyClicks(edit, QStringLiteral("u"));
  QCOMPARE(fixture.text(), source);
  setConcealCursor(fixture, fixture.blockEnd(1));
  waitForConcealPublication(fixture);
  concealConfigVerifyWidth(fixture, start, end, compact);
}

void TestMarkdownEditor::testMultilineReplaceAllUndoRedo() {
  const auto source = QStringLiteral("A\n\n\nB\n\n\n\nC");
  Fixture fixture(source, 0, 0);
  const auto result = fixture.editor()->replaceAll(
      QStringLiteral("\\n{3,}"), FindFlag::RegularExpression, QStringLiteral("\\n\\n"));
  QCOMPARE(result.m_totalMatches, 2);
  QCOMPARE(fixture.text(), QStringLiteral("A\n\nB\n\nC"));
  fixture.edit()->undo();
  QCOMPARE(fixture.text(), source);
  fixture.edit()->redo();
  QCOMPARE(fixture.text(), QStringLiteral("A\n\nB\n\nC"));

  Fixture adjacent(QStringLiteral("ab"), 0, 0);
  QCOMPARE(adjacent.editor()
               ->replaceAll(QStringLiteral("."), FindFlag::RegularExpression, QStringLiteral("XX"))
               .m_totalMatches,
           2);
  QCOMPARE(adjacent.text(), QStringLiteral("XXXX"));
  QCOMPARE(adjacent.edit()->textCursor().position(), 4);
}

void TestMarkdownEditor::testMultilineReplacementCaptures() {
  const auto source = QStringLiteral("left\nabc\nright");
  const auto pattern = QStringLiteral("(?<=left\\n)(abc)(?=\\nright)");
  const auto flags = FindFlag::RegularExpression;
  for (const bool all : {false, true}) {
    Fixture fixture(source, 0, 0);
    const auto result =
        all ? fixture.editor()->replaceAll(pattern, flags, QStringLiteral("\\1\\n\\1"))
            : fixture.editor()->replaceText(pattern, flags, QStringLiteral("\\1\\n\\1"));
    QCOMPARE(result.m_totalMatches, 1);
    QCOMPARE(fixture.text(), QStringLiteral("left\nabc\nabc\nright"));

    Fixture reset(source, 0, 0);
    const auto resetPattern = QStringLiteral("left\\n\\K(abc)");
    const auto resetResult =
        all ? reset.editor()->replaceAll(resetPattern, flags, QStringLiteral("\\1!"))
            : reset.editor()->replaceText(resetPattern, flags, QStringLiteral("\\1!"));
    QCOMPARE(resetResult.m_totalMatches, 1);
    QCOMPARE(reset.text(), QStringLiteral("left\nabc!\nright"));
  }
  Fixture captured(QStringLiteral("\\n"), 0, 0);
  QCOMPARE(captured.editor()
               ->replaceAll(QStringLiteral("(.*)"), flags, QStringLiteral("\\1"))
               .m_totalMatches,
           2);
  QCOMPARE(captured.text(), QStringLiteral("\\n"));

  Fixture ordered(QStringLiteral("a1 b2"), 0, 0);
  QCOMPARE(ordered.editor()
               ->replaceAll(QStringLiteral("([a-z])(\\d)"), flags, QStringLiteral("\\2\\1"))
               .m_totalMatches,
           2);
  QCOMPARE(ordered.text(), QStringLiteral("1a 2b"));
}

void TestMarkdownEditor::testRegexReplacementEscapes() {
  struct Case {
    const char *m_source;
    const char *m_pattern;
    const char *m_replacement;
    const char *m_expected;
    FindFlags m_flags;
  };
  const auto regex = FindFlag::RegularExpression;
  const Case cases[] = {
      {"x", "x", R"(\n\t\\)", "\n\t\\", regex},
      {"x", "x", R"(\n)", R"(\n)", FindFlag::None},
      {"x", "x", R"(\\n)", R"(\n)", regex},
      {"x", "(x)", R"(\\1)", R"(\1)", regex},
      {"x", "x", "\\q\\r\\0\\", "\\q\\r\\0\\", regex},
      {"b", "(a)?b", R"([\1])", "[]", regex},
      {"abcdefghij", "(a)(b)(c)(d)(e)(f)(g)(h)(i)(j)", R"(\10\1\100)", "jaj0", regex},
      {"a", "(a)", R"(\12)", "a2", regex},
      {"a", "(a)", R"(\9\99)", R"(\9\99)", regex},
  };
  for (const auto &c : cases) {
    Fixture fixture(QString::fromUtf8(c.m_source), 0, 0);
    const auto result = fixture.editor()->replaceAll(QString::fromUtf8(c.m_pattern), c.m_flags,
                                                     QString::fromUtf8(c.m_replacement));
    QCOMPARE(result.m_totalMatches, 1);
    QCOMPARE(fixture.text(), QString::fromUtf8(c.m_expected));
  }
  Fixture boundaries(QStringLiteral("a\nb"), 0, 0);
  QCOMPARE(boundaries.editor()
               ->replaceAll(QStringLiteral("^|$"), regex, QStringLiteral("|"))
               .m_totalMatches,
           4);
  QCOMPARE(boundaries.text(), QStringLiteral("|a|\n|b|"));
  QCOMPARE(boundaries.edit()->textCursor().position(), 7);
  boundaries.edit()->undo();
  QCOMPARE(boundaries.text(), QStringLiteral("a\nb"));
}

void TestMarkdownEditor::testMultilineReplaceAndFind() {
  Fixture fixture(QStringLiteral("a\nb--a\nb"), 0, 0);
  const auto pattern = QStringLiteral("a\\nb");
  const auto flags = FindFlag::RegularExpression;
  auto found = fixture.editor()->findText({pattern}, flags);
  QCOMPARE(found.m_totalMatches, 2);
  QCOMPARE(found.m_currentMatchIndex, 1);
  QVERIFY(!found.m_wrapped);
  QCOMPARE(fixture.edit()->textCursor().position(), 5);
  found = fixture.editor()->findText({pattern}, flags);
  QCOMPARE(found.m_currentMatchIndex, 0);
  QVERIFY(found.m_wrapped);
  found = fixture.editor()->findText({pattern}, flags | FindFlag::FindBackward);
  QCOMPARE(found.m_currentMatchIndex, 1);
  QVERIFY(found.m_wrapped);
  found = fixture.editor()->findText({pattern}, flags | FindFlag::FindBackward);
  QCOMPARE(found.m_currentMatchIndex, 0);
  QVERIFY(!found.m_wrapped);

  QCOMPARE(fixture.editor()->replaceText(pattern, flags, QStringLiteral("X")).m_totalMatches, 1);
  QCOMPARE(fixture.text(), QStringLiteral("X--a\nb"));
  found = fixture.editor()->findText({pattern}, flags);
  QCOMPARE(found.m_totalMatches, 1);
  QCOMPARE(found.m_currentMatchIndex, 0);
  QCOMPARE(fixture.edit()->textCursor().position(), 3);
  found = fixture.editor()->findText({pattern}, flags);
  QVERIFY(found.m_wrapped);

  auto hasSpan = [&](int p_start, int p_end) {
    for (const auto &selection : fixture.edit()->extraSelections()) {
      if (selection.cursor.selectionStart() == p_start &&
          selection.cursor.selectionEnd() == p_end) {
        return true;
      }
    }
    return false;
  };
  fixture.editor()->findText({}, flags);
  auto cursor = fixture.edit()->textCursor();
  cursor.setPosition(0);
  fixture.edit()->setTextCursor(cursor);
  fixture.editor()->peekText(pattern, flags);
  QTRY_VERIFY(hasSpan(3, 6));
  fixture.editor()->peekText(QStringLiteral("^"), flags);
  QTRY_VERIFY(hasSpan(0, 0));
  cursor.setPosition(6);
  fixture.edit()->setTextCursor(cursor);
  fixture.editor()->peekText(QStringLiteral("\\z"), flags);
  QTRY_VERIFY(hasSpan(6, 6));
  QCOMPARE(fixture.text(), QStringLiteral("X--a\nb"));
}

void TestMarkdownEditor::testReadOnlyReplacementIsRejected() {
  const auto source = QStringLiteral("a\nb");
  Fixture fixture(source, 0, 0);
  fixture.editor()->setReadOnly(true);
  const auto flags = FindFlag::RegularExpression;
  const auto pattern = QStringLiteral("a\\nb");
  const int revision = fixture.editor()->document()->revision();
  const int undoSteps = fixture.editor()->document()->availableUndoSteps();
  QCOMPARE(fixture.editor()->replaceText(pattern, flags, QStringLiteral("X")).m_totalMatches, 0);
  QCOMPARE(fixture.editor()->replaceAll(pattern, flags, QStringLiteral("X")).m_totalMatches, 0);
  QCOMPARE(fixture.editor()->findText({pattern}, flags).m_totalMatches, 1);
  QCOMPARE(fixture.text(), source);
  QCOMPARE(fixture.editor()->document()->revision(), revision);
  QCOMPARE(fixture.editor()->document()->availableUndoSteps(), undoSteps);
  fixture.editor()->setReadOnly(false);
  for (const auto &query : {QString(), QStringLiteral("["), QStringLiteral("missing")}) {
    QCOMPARE(fixture.editor()->replaceText(query, flags, QStringLiteral("X")).m_totalMatches, 0);
    QCOMPARE(fixture.editor()->replaceAll(query, flags, QStringLiteral("X")).m_totalMatches, 0);
    QCOMPARE(fixture.text(), source);
    QCOMPARE(fixture.editor()->document()->availableUndoSteps(), undoSteps);
  }
}

void TestMarkdownEditor::testMultilineReplacementKeepsLineEndings() {
  auto config = QSharedPointer<TextEditorConfig>::create();
  config->m_lineEndingPolicy = LineEndingPolicy::File;
  VTextEditor editor(config, QSharedPointer<TextEditorParameters>::create());
  editor.setText(QStringLiteral("A\r\n\r\n\r\nB"));
  QCOMPARE(editor
               .replaceAll(QStringLiteral("\\n{3,}"), FindFlag::RegularExpression,
                           QStringLiteral("\\n\\n"))
               .m_totalMatches,
           1);
  QCOMPARE(editor.getText(), QStringLiteral("A\r\n\r\nB"));
  QCOMPARE(editor.document()->toPlainText(), QStringLiteral("A\n\nB"));
}

void TestMarkdownEditor::testIsQuote() {
  struct Case {
    const char *m_text;
    const char *m_indentation;
    const char *m_prefix;
    const char *m_rest;
    int m_depth;
  };

  const Case cases[] = {
      {"> hello", "", "> ", "hello", 1},
      {">hello", "", ">", "hello", 1},
      {"  > hello", "  ", "> ", "hello", 1},
      {"> > a", "", "> > ", "a", 2},
      {">> a", "", ">> ", "a", 2},
      {"> ", "", "> ", "", 1},
      {">", "", ">", "", 1},
      {"> - item", "", "> ", "- item", 1},
  };

  for (const auto &c : cases) {
    QString indentation, prefix, rest;
    int depth = -1;
    QVERIFY2(MarkdownUtils::isQuote(QString::fromUtf8(c.m_text), indentation, prefix, rest, depth),
             c.m_text);
    QCOMPARE(indentation, QString::fromUtf8(c.m_indentation));
    QCOMPARE(prefix, QString::fromUtf8(c.m_prefix));
    QCOMPARE(rest, QString::fromUtf8(c.m_rest));
    QCOMPARE(depth, c.m_depth);
  }

  QString indentation, prefix, rest;
  int depth = -1;
  QVERIFY(!MarkdownUtils::isQuote(QStringLiteral("hello"), indentation, prefix, rest, depth));
  QVERIFY(!MarkdownUtils::isQuote(QString(), indentation, prefix, rest, depth));
}

void TestMarkdownEditor::testTypeQuoteUnchanged() {
  // c_quoteRegExp requires whitespace after the marker, so "> a" un-quotes
  // while ">a" is treated as unquoted and gets another marker.
  {
    Fixture fixture(QStringLiteral("> a"), 0);
    MarkdownUtils::typeQuote(fixture.edit());
    QCOMPARE(fixture.blockText(0), QStringLiteral("a"));
  }
  {
    Fixture fixture(QStringLiteral(">a"), 0);
    MarkdownUtils::typeQuote(fixture.edit());
    QCOMPARE(fixture.blockText(0), QStringLiteral("> >a"));
  }
}

void TestMarkdownEditor::testQuoteContinuation() {
  {
    Fixture fixture(QStringLiteral("> foo"), 0);
    fixture.pressReturn();
    QCOMPARE(fixture.blockText(1), QStringLiteral("> "));
    // The cursor sits right after the inserted prefix.
    QCOMPARE(fixture.edit()->textCursor().blockNumber(), 1);
    QCOMPARE(fixture.edit()->textCursor().positionInBlock(), 2);
  }
  {
    Fixture fixture(QStringLiteral("> > foo"), 0);
    fixture.pressReturn();
    QCOMPARE(fixture.blockText(1), QStringLiteral("> > "));
  }
  {
    Fixture fixture(QStringLiteral(">> foo"), 0);
    fixture.pressReturn();
    QCOMPARE(fixture.blockText(1), QStringLiteral(">> "));
  }
  {
    // Indented quote markers: the indentation is copied by AutoIndentHelper,
    // the prefix by the continuation.
    Fixture fixture(QStringLiteral("  > foo"), 0);
    fixture.pressReturn();
    QCOMPARE(fixture.blockText(1), QStringLiteral("  > "));
  }
}

void TestMarkdownEditor::testQuoteWithListContinuation() {
  {
    Fixture fixture(QStringLiteral("> - a"), 0);
    fixture.pressReturn();
    QCOMPARE(fixture.blockText(1), QStringLiteral("> - "));
  }
  {
    Fixture fixture(QStringLiteral("> 1. a"), 0);
    fixture.pressReturn();
    QCOMPARE(fixture.blockText(1), QStringLiteral("> 2. "));
  }
  {
    Fixture fixture(QStringLiteral("> - [x] a"), 0);
    fixture.pressReturn();
    QCOMPARE(fixture.blockText(1), QStringLiteral("> - [ ] "));
  }
}

void TestMarkdownEditor::testEmptyQuoteStartsANewQuoteLine() {
  // A bare quote line is a blank line inside the quote, so Enter continues the
  // quote instead of stripping a level.
  {
    Fixture fixture(QStringLiteral("> > "), 0);
    fixture.pressReturn();
    QCOMPARE(fixture.text(), QStringLiteral("> > \n> > "));
    QCOMPARE(fixture.edit()->textCursor().blockNumber(), 1);
    QCOMPARE(fixture.edit()->textCursor().positionInBlock(), 4);
  }
  {
    Fixture fixture(QStringLiteral("> "), 0);
    fixture.pressReturn();
    QCOMPARE(fixture.text(), QStringLiteral("> \n> "));
  }
  {
    // A bare ">" with no trailing space is continued verbatim too.
    Fixture fixture(QStringLiteral(">"), 0);
    fixture.pressReturn();
    QCOMPARE(fixture.text(), QStringLiteral(">\n>"));
  }
}

void TestMarkdownEditor::testEmptyQuotePairExit_data() {
  QTest::addColumn<QString>("text");
  QTest::addColumn<int>("block");
  QTest::addColumn<QString>("expected");

  QTest::newRow("document-start") << QStringLiteral("> \n> ") << 1 << QStringLiteral("\n");
  QTest::newRow("after-content") << QStringLiteral("> text\n> \n> ") << 2
                                 << QStringLiteral("> text\n\n");
  QTest::newRow("before-content") << QStringLiteral("> text\n> \n> \nnext") << 2
                                  << QStringLiteral("> text\n\n\nnext");
  QTest::newRow("bare-markers") << QStringLiteral(">\n>") << 1 << QStringLiteral("\n");
  QTest::newRow("whitespace") << QStringLiteral("> \t \n>   ") << 1 << QStringLiteral("\n");
  QTest::newRow("nested") << QStringLiteral("> > \n>> ") << 1 << QStringLiteral("\n");
  QTest::newRow("indented") << QStringLiteral("  > \n  > ") << 1 << QStringLiteral("\n");
  QTest::newRow("longer-empty-run")
      << QStringLiteral("> \n> \n> ") << 2 << QStringLiteral("> \n\n");
}

void TestMarkdownEditor::testEmptyQuotePairExit() {
  QFETCH(QString, text);
  QFETCH(int, block);
  QFETCH(QString, expected);
  Fixture fixture(text, block);
  const int beforePosition = fixture.edit()->textCursor().position();

  fixture.pressReturn();
  QCOMPARE(fixture.text(), expected);
  QCOMPARE(fixture.edit()->textCursor().blockNumber(), block);
  QCOMPARE(fixture.edit()->textCursor().positionInBlock(), 0);
  QVERIFY(!fixture.edit()->textCursor().hasSelection());

  fixture.edit()->undo();
  QCOMPARE(fixture.text(), text);
  QCOMPARE(fixture.edit()->textCursor().position(), beforePosition);
  fixture.edit()->redo();
  QCOMPARE(fixture.text(), expected);
  QCOMPARE(fixture.edit()->textCursor().blockNumber(), block);
  QCOMPARE(fixture.edit()->textCursor().positionInBlock(), 0);
}

void TestMarkdownEditor::testEmptyQuotePairExitBoundaries() {
  struct Case {
    const char *m_text;
    int m_column;
    const char *m_expected;
  };
  const Case cases[] = {
      {"> text\n> ", -1, "> text\n> \n> "}, {"plain\n> ", -1, "plain\n> \n> "},
      {"> \n> text", 2, "> \n> \n> text"},  {"> \n> ", 0, "> \n\n> "},
      {"> \n> > ", -1, "> \n> > \n> > "},   {"> > \n> ", -1, "> > \n> \n> "},
      {"> \n  > ", -1, "> \n  > \n  > "},
  };
  for (const auto &c : cases) {
    Fixture fixture(QString::fromUtf8(c.m_text), 1, c.m_column);
    fixture.pressReturn();
    QCOMPARE(fixture.text(), QString::fromUtf8(c.m_expected));
  }

  // A selection is replaced normally, without deleting the preceding quote.
  for (const bool backwards : {false, true}) {
    Fixture fixture(QStringLiteral("> \n> "), 1);
    fixture.waitForFreshAst(1);
    fixture.select(1, backwards ? 2 : 0, 1, backwards ? 0 : 2);
    fixture.pressReturn();
    QCOMPARE(fixture.text(), QStringLiteral("> \n\n"));
  }
  {
    Fixture fixture(QStringLiteral("> \n> "), 1);
    fixture.pressShiftReturn();
    QCOMPARE(fixture.text(), QStringLiteral("> \n>   \n"));
  }
  {
    Fixture fixture(QStringLiteral("> \n> "), 1);
    fixture.pressCtrlReturn();
    QCOMPARE(fixture.text(), QStringLiteral("> \n> "));
  }
}

void TestMarkdownEditor::testEmptyQuotePairFenceVeto() {
  for (const bool stale : {false, true}) {
    Fixture fixture(QStringLiteral("```\n> \n> \n```"), 2);
    fixture.waitForFreshAst(2);
    if (stale) {
      auto cursor = fixture.edit()->textCursor();
      cursor.insertText(QStringLiteral(" "));
      fixture.edit()->setTextCursor(cursor);
      QVERIFY(!fixture.editor()->getHighlighter()->getBlockContext(2).m_fresh);
    }
    QVERIFY(fixture.editor()->getHighlighter()->getBlockContext(2).m_inFencedCode);
    fixture.pressReturn();
    QCOMPARE(fixture.text(),
             stale ? QStringLiteral("```\n> \n>  \n\n```") : QStringLiteral("```\n> \n> \n\n```"));
  }
}

void TestMarkdownEditor::testEmptyQuotePairTypingSequence() {
  Fixture fixture(QStringLiteral("> text"), 0);
  fixture.pressReturn();
  QCOMPARE(fixture.text(), QStringLiteral("> text\n> "));
  fixture.pressReturn();
  QCOMPARE(fixture.text(), QStringLiteral("> text\n> \n> "));
  fixture.waitForFreshAst(2);
  fixture.pressReturn();
  QCOMPARE(fixture.text(), QStringLiteral("> text\n\n"));

  QTest::keyClicks(fixture.edit(), "outside");
  fixture.pressReturn();
  QCOMPARE(fixture.text(), QStringLiteral("> text\n\noutside\n"));
}

void TestMarkdownEditor::testEmptyListInQuoteExit() {
  Fixture fixture(QStringLiteral("> - "), 0);
  fixture.pressReturn();
  QCOMPARE(fixture.text(), QStringLiteral("> "));
}

void TestMarkdownEditor::testCursorBeforeTextDoesNotCollapse() {
  // "> |foo": the quote is not empty to the right, so Enter must split.
  Fixture fixture(QStringLiteral("> foo"), 0, 2);
  fixture.pressReturn();
  QCOMPARE(fixture.blockText(0), QStringLiteral("> "));
  QCOMPARE(fixture.blockText(1), QStringLiteral("> foo"));
}

void TestMarkdownEditor::testMidLineSplitInsideQuote() {
  // "> fo|o"
  Fixture fixture(QStringLiteral("> foo"), 0, 4);
  fixture.pressReturn();
  QCOMPARE(fixture.blockText(0), QStringLiteral("> fo"));
  QCOMPARE(fixture.blockText(1), QStringLiteral("> o"));
}

void TestMarkdownEditor::testSelectionFallsThrough() {
  // preKeyReturn never rewrites a selection: handleKeyReturn performs its
  // normal selection-replacing split, and the continuation then applies to the
  // resulting line.
  // Same-block selection, forward.
  {
    Fixture fixture(QStringLiteral("> - "), 0);
    auto cursor = fixture.edit()->textCursor();
    cursor.setPosition(2);
    cursor.setPosition(4, QTextCursor::KeepAnchor);
    fixture.edit()->setTextCursor(cursor);
    fixture.pressReturn();
    QCOMPARE(fixture.text(), QStringLiteral("> \n> "));
  }
  // Same-block selection, backward.
  {
    Fixture fixture(QStringLiteral("> - "), 0);
    auto cursor = fixture.edit()->textCursor();
    cursor.setPosition(4);
    cursor.setPosition(2, QTextCursor::KeepAnchor);
    fixture.edit()->setTextCursor(cursor);
    fixture.pressReturn();
    QCOMPARE(fixture.text(), QStringLiteral("> \n> "));
  }
  // Multi-block selection.
  {
    Fixture fixture(QStringLiteral("> - a\n> - b"), 0);
    auto cursor = fixture.edit()->textCursor();
    cursor.setPosition(4);
    cursor.setPosition(10, QTextCursor::KeepAnchor);
    fixture.edit()->setTextCursor(cursor);
    fixture.pressReturn();
    QCOMPARE(fixture.text(), QStringLiteral("> - \n> - b"));
  }
}

void TestMarkdownEditor::testSelectionDoesNotCarryAstContext() {
  // The probe is taken at the active end of the selection, which is not
  // necessarily the line that survives the selection-replacing split. Such a
  // context must never drive an insertion, in either selection direction.
  const QString text = QStringLiteral("plain\n> q");

  // Forward: anchor on the unquoted line, cursor on the quoted one.
  {
    Fixture fixture(text, 1);
    fixture.waitForFreshAst(1);
    QCOMPARE(fixture.editor()->getHighlighter()->getBlockContext(1).m_quoteDepth, 1);

    const int plainEnd = fixture.blockEnd(0);
    const int quoteEnd = fixture.blockEnd(1);
    auto cursor = fixture.edit()->textCursor();
    cursor.setPosition(plainEnd);
    cursor.setPosition(quoteEnd, QTextCursor::KeepAnchor);
    fixture.edit()->setTextCursor(cursor);
    fixture.pressReturn();
    QCOMPARE(fixture.text(), QStringLiteral("plain\n"));
  }
  // Backward: the same selection, opposite direction.
  {
    Fixture fixture(text, 1);
    fixture.waitForFreshAst(1);

    const int plainEnd = fixture.blockEnd(0);
    const int quoteEnd = fixture.blockEnd(1);
    auto cursor = fixture.edit()->textCursor();
    cursor.setPosition(quoteEnd);
    cursor.setPosition(plainEnd, QTextCursor::KeepAnchor);
    fixture.edit()->setTextCursor(cursor);
    fixture.pressReturn();
    QCOMPARE(fixture.text(), QStringLiteral("plain\n"));
  }
}

void TestMarkdownEditor::testLazyContinuation() {
  // "> a" followed by a lazy continuation line "b": the text of "b" carries no
  // marker, only the AST knows it is inside the quote.
  struct Case {
    const char *m_second;
    const char *m_expected;
  };
  const Case cases[] = {
      {"b", "> "},
      {" b", " > "},
      {"   b", "   > "},
      {"\tb", "\t> "},
  };

  for (const auto &c : cases) {
    const QString text = QStringLiteral("> a\n") + QString::fromUtf8(c.m_second);
    Fixture fixture(text, 1);
    fixture.waitForFreshAst(1);
    QCOMPARE(fixture.editor()->getHighlighter()->getBlockContext(1).m_quoteDepth, 1);
    fixture.pressReturn();
    // The new block carries the copied indentation plus the synthesized prefix.
    QCOMPARE(fixture.blockText(2), QString::fromUtf8(c.m_expected));
  }
}

void TestMarkdownEditor::testLazyContinuationDepths() {
  // Depth 0: no AST quote context, so nothing is synthesized.
  {
    Fixture fixture(QStringLiteral("a\nb"), 1);
    fixture.waitForFreshAst(1);
    QCOMPARE(fixture.editor()->getHighlighter()->getBlockContext(1).m_quoteDepth, 0);
    fixture.pressReturn();
    QCOMPARE(fixture.blockText(2), QString());
  }
  // Nested: a lazy continuation of a doubly nested quote.
  {
    Fixture fixture(QStringLiteral("> > a\nb"), 1);
    fixture.waitForFreshAst(1);
    QCOMPARE(fixture.editor()->getHighlighter()->getBlockContext(1).m_quoteDepth, 2);
    fixture.pressReturn();
    QCOMPARE(fixture.blockText(2), QStringLiteral("> > "));
  }
}

void TestMarkdownEditor::testStaleAstNeverInserts() {
  // A stale result may carry a positive quote depth, but inserting from it
  // would leave permanently wrong text, so it must never be used.
  Fixture fixture(QStringLiteral("> a\nb"), 1);
  fixture.waitForFreshAst(1);
  QCOMPARE(fixture.editor()->getHighlighter()->getBlockContext(1).m_quoteDepth, 1);

  fixture.makeAstStale();
  const auto context = fixture.editor()->getHighlighter()->getBlockContext(1);
  QVERIFY(context.m_valid);
  QVERIFY(!context.m_fresh);
  // The stale depth is still readable...
  QCOMPARE(context.m_quoteDepth, 1);

  // ...but must not produce any insertion.
  fixture.pressReturn();
  QCOMPARE(fixture.blockText(1), QStringLiteral("bx"));
  QCOMPARE(fixture.blockText(2), QString());
}

void TestMarkdownEditor::testFenceVeto() {
  const QString text = QStringLiteral("```\n> foo\n```");
  Fixture fixture(text, 1);
  fixture.waitForFreshAst(1);
  QVERIFY(fixture.editor()->getHighlighter()->getBlockContext(1).m_inFencedCode);

  fixture.pressReturn();
  // Nothing is continued inside a fence.
  QCOMPARE(fixture.blockText(2), QString());
}

void TestMarkdownEditor::testStaleFenceStillSuppresses() {
  // Suppression is the safe direction, so it is allowed to use stale data.
  Fixture fixture(QStringLiteral("```\n> foo\n```"), 1);
  fixture.waitForFreshAst(1);

  fixture.makeAstStale();
  const auto context = fixture.editor()->getHighlighter()->getBlockContext(1);
  QVERIFY(context.m_valid);
  QVERIFY(!context.m_fresh);
  QVERIFY(context.m_inFencedCode);

  // The regex would happily continue "> foox"; the veto wins.
  fixture.pressReturn();
  QCOMPARE(fixture.blockText(2), QString());
}

void TestMarkdownEditor::testIndentedQuoteIsStillContinued() {
  // Four-space indented text is CommonMark indented code, not a quote.
  // Detection is deliberately textual, so it is continued anyway (Decision 7).
  Fixture fixture(QStringLiteral("    > foo"), 0);
  fixture.pressReturn();
  QCOMPARE(fixture.blockText(1), QStringLiteral("    > "));
}

void TestMarkdownEditor::testShiftReturnDoesNotContinue() {
  Fixture fixture(QStringLiteral("> foo"), 0);
  fixture.pressShiftReturn();
  QCOMPARE(fixture.blockText(0), QStringLiteral("> foo  "));
  // Shift+Enter must not continue the quote.
  QCOMPARE(fixture.blockText(1), QString());

  // And the context cached by the Shift+Enter probe must not leak into the
  // next, ordinary Enter on an unquoted (empty) line.
  fixture.pressReturn();
  QCOMPARE(fixture.blockText(2), QString());
}

void TestMarkdownEditor::testCtrlReturnDoesNotLeakContext() {
  // Ctrl+Return probes the context but is swallowed by handleKeyReturn without
  // a matching postKeyReturn, so the cached value is never consumed. The next
  // ordinary Return must re-probe rather than reuse it.
  Fixture fixture(QStringLiteral("> a\nb\n\nc"), 1);
  fixture.waitForFreshAst(1);
  QCOMPARE(fixture.editor()->getHighlighter()->getBlockContext(1).m_quoteDepth, 1);

  const auto before = fixture.text();
  fixture.pressCtrlReturn();
  QCOMPARE(fixture.text(), before);

  // "c" is outside the quote; no prefix may be synthesized from the cached
  // depth of block 1.
  fixture.moveTo(3);
  QCOMPARE(fixture.editor()->getHighlighter()->getBlockContext(3).m_quoteDepth, 0);
  fixture.pressReturn();
  QCOMPARE(fixture.blockText(4), QString());
}

void TestMarkdownEditor::testWhitespaceOnlyQuoteContinues() {
  Fixture fixture(QStringLiteral(">   "), 0);
  fixture.pressReturn();
  // The prefix is reproduced verbatim, spacing included.
  QCOMPARE(fixture.text(), QStringLiteral(">   \n>   "));
}

void TestMarkdownEditor::testPlainListMidLineSplit() {
  {
    // "- fo|o"
    Fixture fixture(QStringLiteral("- foo"), 0, 4);
    fixture.pressReturn();
    QCOMPARE(fixture.text(), QStringLiteral("- fo\n- o"));
  }
  {
    // "1. fo|o"
    Fixture fixture(QStringLiteral("1. foo"), 0, 5);
    fixture.pressReturn();
    QCOMPARE(fixture.text(), QStringLiteral("1. fo\n2. o"));
  }
}

void TestMarkdownEditor::testPlainListContinuationRegression() {
  {
    Fixture fixture(QStringLiteral("- a"), 0);
    fixture.pressReturn();
    QCOMPARE(fixture.blockText(1), QStringLiteral("- "));
  }
  {
    Fixture fixture(QStringLiteral("1. a"), 0);
    fixture.pressReturn();
    QCOMPARE(fixture.blockText(1), QStringLiteral("2. "));
  }
  {
    Fixture fixture(QStringLiteral("  - [x] a"), 0);
    fixture.pressReturn();
    QCOMPARE(fixture.blockText(1), QStringLiteral("  - [ ] "));
  }
  {
    // Empty list item exit.
    Fixture fixture(QStringLiteral("  - "), 0);
    fixture.pressReturn();
    QCOMPARE(fixture.text(), QStringLiteral("  "));
  }
}

void TestMarkdownEditor::testRepeatedReturnDoesNotLeakContext() {
  Fixture fixture(QStringLiteral("> - "), 0);
  fixture.pressReturn();
  QCOMPARE(fixture.text(), QStringLiteral("> "));

  // The cached context of the first (handled) Return must not influence the
  // next one, which now continues the quote.
  fixture.pressReturn();
  QCOMPARE(fixture.text(), QStringLiteral("> \n> "));
}

void TestMarkdownEditor::testUndoIsASingleStep() {
  Fixture fixture(QStringLiteral("> foo"), 0);
  const auto before = fixture.text();

  fixture.pressReturn();
  QCOMPARE(fixture.blockText(1), QStringLiteral("> "));

  fixture.edit()->undo();
  QCOMPARE(fixture.text(), before);
}

namespace {
// Write a solid p_width x p_height PNG into p_dir and return its file name.
QString writeTestImage(const QTemporaryDir &p_dir, const QString &p_name, int p_width,
                       int p_height) {
  QImage img(p_width, p_height, QImage::Format_ARGB32);
  img.fill(Qt::red);
  const bool ok = img.save(QDir(p_dir.path()).filePath(p_name), "PNG");
  return ok ? p_name : QString();
}

// The resource name PreviewMgr composes for a link. The declared size is part
// of the key, which is what keeps two sizes of one file apart, and the
// destination is length-prefixed rather than fed through QString::arg() --
// a percent-encoded destination such as `a%2F.png` contains what arg() would
// read as a placeholder, which would make the key non-injective.
QString resourceName(const QString &p_shortUrl, int p_width, int p_height) {
  return QString::number(p_shortUrl.size()) + QLatin1Char(':') + p_shortUrl + QLatin1Char('_') +
         QString::number(p_width) + QLatin1Char('_') + QString::number(p_height);
}

// Drive an editor over a local image directory until its previews settle, then
// hand it to p_check.
template <typename Check>
void withImageEditor(const QString &p_markdown, const QString &p_basePath, Check p_check) {
  Fixture fixture(p_markdown, 0);
  fixture.editor()->setBasePath(p_basePath);
  // The base path changed after the first parse, so redo the preview pass.
  fixture.editor()->getHighlighter()->updateHighlight();
  fixture.waitForFreshAst(0);
  p_check(fixture);
}
} // namespace

// The image links must actually reach the highlighter's public channel.
//
// This is the one assertion that catches the construction-order trap in
// MarkdownHighlighterResult: every element-level test can pass while this is
// empty, and then the editor shows no previews at all.
void TestMarkdownEditor::testImageLinksArePublished() {
  Fixture fixture(QStringLiteral("![alt](a.png =500x300)\n"), 0);
  fixture.waitForFreshAst(0);

  const auto &links = fixture.editor()->getHighlighter()->getImageLinks();
  QCOMPARE(links.size(), 1);
  QCOMPARE(links.first().m_destination, QStringLiteral("a.png"));
  QCOMPARE(links.first().m_width, 500);
  QCOMPARE(links.first().m_height, 300);
  QVERIFY(links.first().m_region.m_startPos < links.first().m_region.m_endPos);
}

// The declared width is honored. Before this, `=500x` made the whole link fail
// to match the preview path's regular expression, so nothing was rendered at
// all; and even the matched case hardcoded a 0x0 (natural size) scale.
void TestMarkdownEditor::testSizedImagePreviewIsScaled() {
  QTemporaryDir dir;
  QVERIFY(dir.isValid());
  QVERIFY(!writeTestImage(dir, QStringLiteral("local.png"), 40, 20).isEmpty());

  withImageEditor(QStringLiteral("![](local.png =500x)\n"), dir.path(), [](Fixture &fixture) {
    const QPixmap *img = nullptr;
    QTRY_VERIFY_WITH_TIMEOUT((img = fixture.editor()->findImageFromDocumentResourceMgr(
                                  resourceName(QStringLiteral("local.png"), 500, 0))) != nullptr,
                             5000);
    // Width honored, aspect ratio preserved because the height is unspecified.
    QCOMPARE(img->width(), 500);
    QCOMPARE(img->height(), 250);
  });
}

// One destination at two declared sizes is two resources. Keying the cache on
// the URL alone would let whichever rendered first win for both.
void TestMarkdownEditor::testOneUrlAtTwoSizesGetsTwoResources() {
  QTemporaryDir dir;
  QVERIFY(dir.isValid());
  QVERIFY(!writeTestImage(dir, QStringLiteral("local.png"), 40, 20).isEmpty());

  withImageEditor(QStringLiteral("![](local.png =500x)\n\n![](local.png =250x)\n"), dir.path(),
                  [](Fixture &fixture) {
                    const QPixmap *big = nullptr;
                    const QPixmap *small = nullptr;
                    QTRY_VERIFY_WITH_TIMEOUT(
                        (big = fixture.editor()->findImageFromDocumentResourceMgr(
                             resourceName(QStringLiteral("local.png"), 500, 0))) != nullptr &&
                            (small = fixture.editor()->findImageFromDocumentResourceMgr(
                                 resourceName(QStringLiteral("local.png"), 250, 0))) != nullptr,
                        5000);
                    QCOMPARE(big->width(), 500);
                    QCOMPARE(small->width(), 250);
                  });
}

// A declared size is document-supplied and is multiplied again by the scale
// factor before allocation, so it is bounded.
void TestMarkdownEditor::testOversizedImageIsClamped() {
  QTemporaryDir dir;
  QVERIFY(dir.isValid());
  QVERIFY(!writeTestImage(dir, QStringLiteral("local.png"), 40, 20).isEmpty());

  withImageEditor(QStringLiteral("![](local.png =99999x)\n"), dir.path(), [](Fixture &fixture) {
    const QPixmap *img = nullptr;
    QTRY_VERIFY_WITH_TIMEOUT((img = fixture.editor()->findImageFromDocumentResourceMgr(
                                  resourceName(QStringLiteral("local.png"), 4096, 0))) != nullptr,
                             5000);
    QCOMPARE(img->width(), 4096);
    // The unclamped resource must not exist under any name.
    QVERIFY(!fixture.editor()->findImageFromDocumentResourceMgr(
        resourceName(QStringLiteral("local.png"), 99999, 0)));
  });
}

namespace {
// A solid p_width x p_height PNG as raw bytes.
QByteArray testImageData(int p_width, int p_height) {
  QImage img(p_width, p_height, QImage::Format_ARGB32);
  img.fill(Qt::blue);
  QByteArray data;
  QBuffer buffer(&data);
  buffer.open(QIODevice::WriteOnly);
  img.save(&buffer, "PNG");
  return data;
}
} // namespace

// Bytes handed over through seedImageData() are used instead of downloading the
// image back, at every declared size the document asks for.
void TestMarkdownEditor::testSeededImageAvoidsDownload() {
  QTemporaryDir dir;
  QVERIFY(dir.isValid());

  // Normalization-sensitive: percent-encoded plus a query string, spelled in a
  // form QUrl canonicalizes, so the raw string is NOT a usable key.
  const QString url = QStringLiteral("HTTPS://Example.invalid/img/a%20b.png?v=1");
  QVERIFY(MarkdownUtils::linkUrlToPath(dir.path(), url) != url);

  // Seed BEFORE the links exist, which is the production ordering: the seed has
  // to be in place when the re-highlight resolves the freshly inserted link, or
  // a download is issued.
  Fixture fixture(QString(), 0);
  fixture.editor()->setBasePath(dir.path());
  fixture.editor()->getPreviewMgr()->seedImageData(url, testImageData(60, 30));

  auto cursor = QTextCursor(fixture.editor()->document());
  cursor.insertText(QStringLiteral("![](") + url + QStringLiteral(")\n\n![](") + url +
                    QStringLiteral(" =300x)\n"));
  fixture.editor()->getHighlighter()->updateHighlight();
  fixture.waitForFreshAst(0);

  const QPixmap *natural = nullptr;
  const QPixmap *sized = nullptr;
  QTRY_VERIFY_WITH_TIMEOUT(
      (natural = fixture.editor()->findImageFromDocumentResourceMgr(resourceName(url, 0, 0))) !=
              nullptr &&
          (sized = fixture.editor()->findImageFromDocumentResourceMgr(resourceName(url, 300, 0))) !=
              nullptr,
      5000);
  QCOMPARE(natural->width(), 60);
  QCOMPARE(sized->width(), 300);
}

void TestMarkdownEditor::testRootlessImageResourcesRespectIoPolicy() {
  QTemporaryDir dir;
  QVERIFY(dir.isValid());
  // Both disk images are red; only explicitly supplied blue bytes may render.
  const auto seededUrl = QStringLiteral("seeded.png");
  const auto unseededUrl = QStringLiteral("unseeded.png");
  QVERIFY(!writeTestImage(dir, seededUrl, 40, 20).isEmpty());
  QVERIFY(!writeTestImage(dir, unseededUrl, 40, 20).isEmpty());
  const auto previousCwd = QDir::currentPath();
  const auto restoreCwd = qScopeGuard([&] { QDir::setCurrent(previousCwd); });
  QVERIFY(QDir::setCurrent(dir.path()));

  Fixture fixture(QString(), 0);
  QVERIFY(fixture.editor()->getBasePath().isEmpty());
  auto *manager = fixture.editor()->getPreviewMgr();
  const auto bytes = testImageData(60, 30);
  QVERIFY(!bytes.isEmpty());
  manager->seedImageData(seededUrl, bytes);

  auto cursor = QTextCursor(fixture.editor()->document());
  cursor.insertText(QStringLiteral("![](seeded.png)\n\n![](unseeded.png)\n"));
  fixture.editor()->getHighlighter()->updateHighlight();
  fixture.waitForFreshAst(0);

  const QPixmap *seeded = nullptr;
  QTRY_VERIFY_WITH_TIMEOUT((seeded = fixture.editor()->findImageFromDocumentResourceMgr(
                                resourceName(seededUrl, 0, 0))) != nullptr,
                           5000);
  QCOMPARE(seeded->size(), QSize(60, 30));
  QCOMPARE(seeded->toImage().pixel(0, 0), qRgb(0, 0, 255));
  QVERIFY(!fixture.editor()->findImageFromDocumentResourceMgr(resourceName(unseededUrl, 0, 0)));

  // Revocation must discard the cached image and reject any attempt to reseed it.
  manager->setResourceReader({}, true);
  manager->seedImageData(seededUrl, bytes);
  manager->updateImageLinks(fixture.editor()->getHighlighter()->getImageLinks());
  QVERIFY(!fixture.editor()->findImageFromDocumentResourceMgr(resourceName(seededUrl, 0, 0)));
  QVERIFY(!fixture.editor()->findImageFromDocumentResourceMgr(resourceName(unseededUrl, 0, 0)));
}

// The hand-off buffer is bounded and keyed: re-seeding one URL replaces, and a
// 5th distinct seed evicts the 1st.
void TestMarkdownEditor::testSeededImageBufferIsBounded() {
  QTemporaryDir dir;
  QVERIFY(dir.isValid());

  const QString first = QStringLiteral("https://example.invalid/1.png");
  const QString fifth = QStringLiteral("https://example.invalid/5.png");

  Fixture fixture(QString(), 0);
  fixture.editor()->setBasePath(dir.path());
  auto *previewMgr = fixture.editor()->getPreviewMgr();

  previewMgr->seedImageData(first, testImageData(10, 10));
  // Replacing in place must keep its slot, not append a duplicate.
  previewMgr->seedImageData(first, testImageData(20, 20));
  for (int i = 2; i <= 4; ++i) {
    previewMgr->seedImageData(QStringLiteral("https://example.invalid/%1.png").arg(i),
                              testImageData(10, 10));
  }

  // 4 distinct entries so far, the first still present (its re-seed did not
  // consume an extra slot) and carrying the REPLACED bytes.
  auto cursor = QTextCursor(fixture.editor()->document());
  cursor.insertText(QStringLiteral("![](") + first + QStringLiteral(")\n"));
  fixture.editor()->getHighlighter()->updateHighlight();
  fixture.waitForFreshAst(0);
  const QPixmap *img = nullptr;
  QTRY_VERIFY_WITH_TIMEOUT((img = fixture.editor()->findImageFromDocumentResourceMgr(
                                resourceName(first, 0, 0))) != nullptr,
                           5000);
  QCOMPARE(img->width(), 20);

  // A 5th distinct seed evicts the oldest, which is the first URL. Ask for BOTH
  // at a declared size that has never been built before: the 5th must render
  // from its seed, and the first - whose seed is gone and whose host does not
  // resolve - must stay absent even after the 5th has arrived.
  previewMgr->seedImageData(fifth, testImageData(30, 30));

  cursor.movePosition(QTextCursor::End);
  cursor.insertText(QStringLiteral("\n\n![](") + first + QStringLiteral(" =123x)\n\n![](") + fifth +
                    QStringLiteral(" =123x)\n"));
  fixture.editor()->getHighlighter()->updateHighlight();
  fixture.waitForFreshAst(0);

  const QPixmap *survivor = nullptr;
  QTRY_VERIFY_WITH_TIMEOUT((survivor = fixture.editor()->findImageFromDocumentResourceMgr(
                                resourceName(fifth, 123, 0))) != nullptr,
                           5000);
  QCOMPARE(survivor->width(), 123);
  QVERIFY(!fixture.editor()->findImageFromDocumentResourceMgr(resourceName(first, 123, 0)));
}

void TestMarkdownEditor::testMultiLineMarkerOnList() {
  Fixture fixture(QStringLiteral("1. a\n2. b\n3. c"), 0);
  fixture.selectAll();
  MarkdownUtils::typeStrikethrough(fixture.edit());
  QCOMPARE(fixture.text(), QStringLiteral("1. ~~a~~\n2. ~~b~~\n3. ~~c~~"));
}

void TestMarkdownEditor::testMultiLineMarkerToggleOff() {
  Fixture fixture(QStringLiteral("1. a\n2. b\n3. c"), 0);
  fixture.selectAll();
  MarkdownUtils::typeStrikethrough(fixture.edit());
  // Without rebuilding the selection: the restored selection is
  // syntax-inclusive, so the same action unwraps.
  MarkdownUtils::typeStrikethrough(fixture.edit());
  QCOMPARE(fixture.text(), QStringLiteral("1. a\n2. b\n3. c"));
}

void TestMarkdownEditor::testMultiLineMarkerMixedSelection() {
  Fixture fixture(QStringLiteral("~~a~~\nb"), 0);
  fixture.selectAll();
  MarkdownUtils::typeStrikethrough(fixture.edit());
  QCOMPARE(fixture.text(), QStringLiteral("~~a~~\n~~b~~"));
  // The first range received no insertion, but the selection still starts at
  // its opening marker.
  QCOMPARE(fixture.edit()->getSelection().start(), 0);
  QCOMPARE(fixture.edit()->getSelection().end(), fixture.blockEnd(1));

  // Normalizing toggle: the second press unwraps everything.
  MarkdownUtils::typeStrikethrough(fixture.edit());
  QCOMPARE(fixture.text(), QStringLiteral("a\nb"));
}

void TestMarkdownEditor::testMultiLineMarkerNesting() {
  Fixture fixture(QStringLiteral("1. a\n2. b\n3. c"), 0);
  fixture.selectAll();
  MarkdownUtils::typeStrikethrough(fixture.edit());
  QCOMPARE(fixture.edit()->getSelection().start(), 3);
  QCOMPARE(fixture.edit()->getSelection().end(), fixture.blockEnd(2));

  MarkdownUtils::typeBold(fixture.edit());
  QCOMPARE(fixture.text(), QStringLiteral("1. **~~a~~**\n2. **~~b~~**\n3. **~~c~~**"));
}

void TestMarkdownEditor::testMultiLineMarkerSkipsBlankLines() {
  Fixture fixture(QStringLiteral("a\n\nc"), 0);
  fixture.selectAll();
  MarkdownUtils::typeStrikethrough(fixture.edit());
  QCOMPARE(fixture.text(), QStringLiteral("~~a~~\n\n~~c~~"));
}

void TestMarkdownEditor::testMultiLineMarkerTrailingBlockBoundary() {
  Fixture fixture(QStringLiteral("a\nb\nc"), 0);
  fixture.select(0, 0, 2, 0);
  MarkdownUtils::typeStrikethrough(fixture.edit());
  QCOMPARE(fixture.text(), QStringLiteral("~~a~~\n~~b~~\nc"));
}

void TestMarkdownEditor::testMultiLineMarkerPartialEdges() {
  Fixture fixture(QStringLiteral("abcdef\nghijkl\nmnopqr"), 0);
  fixture.select(0, 2, 2, 3);
  MarkdownUtils::typeStrikethrough(fixture.edit());
  QCOMPARE(fixture.text(), QStringLiteral("ab~~cdef~~\n~~ghijkl~~\n~~mno~~pqr"));
}

void TestMarkdownEditor::testMultiLineMarkerPrefixes() {
  Fixture fixture(QStringLiteral("> quoted\n## Title\n## 1.2. Title\n- [ ] todo\n> - nested\n"
                                 "  ## Indented\n  ## 1.2. Indented\n> ## Quoted title"),
                  0);
  fixture.selectAll();
  MarkdownUtils::typeStrikethrough(fixture.edit());
  QCOMPARE(fixture.blockText(0), QStringLiteral("> ~~quoted~~"));
  QCOMPARE(fixture.blockText(1), QStringLiteral("## ~~Title~~"));
  QCOMPARE(fixture.blockText(2), QStringLiteral("## 1.2. ~~Title~~"));
  QCOMPARE(fixture.blockText(3), QStringLiteral("- [ ] ~~todo~~"));
  QCOMPARE(fixture.blockText(4), QStringLiteral("> - ~~nested~~"));
  QCOMPARE(fixture.blockText(5), QStringLiteral("  ## ~~Indented~~"));
  QCOMPARE(fixture.blockText(6), QStringLiteral("  ## 1.2. ~~Indented~~"));
  QCOMPARE(fixture.blockText(7), QStringLiteral("> ## ~~Quoted title~~"));
}

void TestMarkdownEditor::testMultiLineMarkerSingleBlockUnchanged() {
  // Single-block selection.
  {
    Fixture fixture(QStringLiteral("abc"), 0);
    fixture.select(0, 0, 0, 3);
    MarkdownUtils::typeStrikethrough(fixture.edit());
    QCOMPARE(fixture.text(), QStringLiteral("~~abc~~"));
    // The single-line path does not restore a syntax-inclusive selection, so
    // the selection has to be rebuilt to unwrap. Unchanged behavior.
    fixture.select(0, 0, 0, 7);
    MarkdownUtils::typeStrikethrough(fixture.edit());
    QCOMPARE(fixture.text(), QStringLiteral("abc"));
  }
  // No selection.
  {
    Fixture fixture(QStringLiteral("abc"), 0, 3);
    MarkdownUtils::typeStrikethrough(fixture.edit());
    QCOMPARE(fixture.text(), QStringLiteral("abc~~~~"));
    QCOMPARE(fixture.edit()->textCursor().positionInBlock(), 5);
  }
}

void TestMarkdownEditor::testSingleLineMarkerSurroundingSelection() {
  // Bold: selecting inner text removes surrounding ** markers, single undo restores.
  {
    Fixture fixture(QStringLiteral("**bold**"), 0);
    fixture.select(0, 2, 0, 6);
    MarkdownUtils::typeBold(fixture.edit());
    QCOMPARE(fixture.text(), QStringLiteral("bold"));
    QCOMPARE(fixture.edit()->textCursor().positionInBlock(), 4);
    QVERIFY(!fixture.edit()->hasSelection());
    fixture.edit()->undo();
    QCOMPARE(fixture.text(), QStringLiteral("**bold**"));
  }

  // Italic on inner text of **bold** must wrap to ***bold***, not strip bold.
  {
    Fixture fixture(QStringLiteral("**bold**"), 0);
    fixture.select(0, 2, 0, 6);
    MarkdownUtils::typeItalic(fixture.edit());
    QCOMPARE(fixture.text(), QStringLiteral("***bold***"));
  }

  // Nested bold+italic (***bold***): italic strips *, bold strips **.
  {
    Fixture fixture(QStringLiteral("***bold***"), 0);
    fixture.select(0, 3, 0, 7);
    MarkdownUtils::typeItalic(fixture.edit());
    QCOMPARE(fixture.text(), QStringLiteral("**bold**"));
  }
  {
    Fixture fixture(QStringLiteral("***bold***"), 0);
    fixture.select(0, 3, 0, 7);
    MarkdownUtils::typeBold(fixture.edit());
    QCOMPARE(fixture.text(), QStringLiteral("*bold*"));
  }

  // Other inline markers: italic, strikethrough, mark, code, math.
  {
    Fixture fixture(QStringLiteral("*italic*"), 0);
    fixture.select(0, 1, 0, 7);
    MarkdownUtils::typeItalic(fixture.edit());
    QCOMPARE(fixture.text(), QStringLiteral("italic"));
  }
  {
    Fixture fixture(QStringLiteral("~~strike~~"), 0);
    fixture.select(0, 2, 0, 8);
    MarkdownUtils::typeStrikethrough(fixture.edit());
    QCOMPARE(fixture.text(), QStringLiteral("strike"));
  }
  {
    Fixture fixture(QStringLiteral("==mark=="), 0);
    fixture.select(0, 2, 0, 6);
    MarkdownUtils::typeMark(fixture.edit());
    QCOMPARE(fixture.text(), QStringLiteral("mark"));
  }
  {
    Fixture fixture(QStringLiteral("`code`"), 0);
    fixture.select(0, 1, 0, 5);
    MarkdownUtils::typeCode(fixture.edit());
    QCOMPARE(fixture.text(), QStringLiteral("code"));
  }
  {
    Fixture fixture(QStringLiteral("$math$"), 0);
    fixture.select(0, 1, 0, 5);
    MarkdownUtils::typeMath(fixture.edit());
    QCOMPARE(fixture.text(), QStringLiteral("math"));
  }

  // Partial inner selection still wraps (only one side has the marker).
  {
    Fixture fixture(QStringLiteral("**foo bar**"), 0);
    fixture.select(0, 2, 0, 5);
    MarkdownUtils::typeBold(fixture.edit());
    QCOMPARE(fixture.text(), QStringLiteral("****foo** bar**"));
  }

  // Surrounding context on the same line is preserved.
  {
    Fixture fixture(QStringLiteral("a **bold** b"), 0);
    fixture.select(0, 4, 0, 8);
    MarkdownUtils::typeBold(fixture.edit());
    QCOMPARE(fixture.text(), QStringLiteral("a bold b"));
    QCOMPARE(fixture.edit()->textCursor().positionInBlock(), 6);
  }

  // Aggressive concealment: selecting concealed bold text unwraps it.
  {
    auto config = makeConcealConfig();
    config->m_concealRules.set(MarkdownConcealElement::StrongMarkers);
    Fixture fixture(QStringLiteral("**bold**"), -1, -1, config);
    QVERIFY(!renderConcealEditor(fixture).isNull());
    waitForConcealPublication(fixture);
    fixture.select(0, 2, 0, 6);
    QVERIFY(fixture.editor()->handleTypeAction(TypeAction::TypeBold));
    waitForConcealPublication(fixture);
    QCOMPARE(fixture.text(), QStringLiteral("bold"));
  }
}

void TestMarkdownEditor::testMultiLineMarkerAllMarkers() {
  struct Case {
    void (*m_func)(VTextEdit *);
    const char *m_expected;
  };
  const Case cases[] = {
      {&MarkdownUtils::typeBold, "**a**\n**b**"},
      {&MarkdownUtils::typeItalic, "*a*\n*b*"},
      {&MarkdownUtils::typeStrikethrough, "~~a~~\n~~b~~"},
      {&MarkdownUtils::typeMark, "==a==\n==b=="},
      {&MarkdownUtils::typeCode, "`a`\n`b`"},
      {&MarkdownUtils::typeMath, "$a$\n$b$"},
  };

  for (const auto &c : cases) {
    Fixture fixture(QStringLiteral("a\nb"), 0);
    fixture.selectAll();
    c.m_func(fixture.edit());
    QCOMPARE(fixture.text(), QString::fromUtf8(c.m_expected));
    // And back.
    c.m_func(fixture.edit());
    QCOMPARE(fixture.text(), QStringLiteral("a\nb"));
  }
}

void TestMarkdownEditor::testMultiLineMarkerUndo() {
  Fixture fixture(QStringLiteral("1. a\n2. b\n3. c"), 0);
  const auto before = fixture.text();
  fixture.selectAll();
  MarkdownUtils::typeStrikethrough(fixture.edit());
  QVERIFY(fixture.text() != before);

  fixture.edit()->undo();
  QCOMPARE(fixture.text(), before);
}

void TestMarkdownEditor::testMultiLineMarkerBlankOnly() {
  Fixture fixture(QStringLiteral("  \n\n \n"), 0);
  fixture.selectAll();
  const auto before = fixture.text();
  const int revision = fixture.edit()->document()->revision();
  MarkdownUtils::typeStrikethrough(fixture.edit());
  QCOMPARE(fixture.text(), before);
  QCOMPARE(fixture.edit()->document()->revision(), revision);
}

void TestMarkdownEditor::testMultiLineMarkerOverriddenSelection() {
  Fixture fixture(QStringLiteral("a\nb"), 0, 0);
  fixture.edit()->setOverriddenSelection(0, fixture.blockEnd(1));
  QVERIFY(fixture.edit()->hasSelection());
  MarkdownUtils::typeStrikethrough(fixture.edit());
  QCOMPARE(fixture.text(), QStringLiteral("~~a~~\n~~b~~"));
}

// Converting a multi-line selection numbers the items sequentially instead of
// writing `1.` on every line.
void TestMarkdownEditor::testOrderedListSequentialNumbering() {
  Fixture fixture(QStringLiteral("a\nb\nc"), 0);
  fixture.selectAll();
  MarkdownUtils::typeOrderedList(fixture.edit());
  QCOMPARE(fixture.text(), QStringLiteral("1. a\n2. b\n3. c"));
}

void TestMarkdownEditor::testOrderedListFromOtherListTypes() {
  {
    Fixture fixture(QStringLiteral("* a\n* b\n* c"), 0);
    fixture.selectAll();
    MarkdownUtils::typeOrderedList(fixture.edit());
    QCOMPARE(fixture.text(), QStringLiteral("1. a\n2. b\n3. c"));
  }
  {
    Fixture fixture(QStringLiteral("- [ ] a\n- [x] b"), 0);
    fixture.selectAll();
    MarkdownUtils::typeOrderedList(fixture.edit());
    QCOMPARE(fixture.text(), QStringLiteral("1. a\n2. b"));
  }
}

void TestMarkdownEditor::testOrderedListIndentationLevels() {
  // Each indentation level keeps its own counter.
  {
    Fixture fixture(QStringLiteral("a\n  b\n  c\nd"), 0);
    fixture.selectAll();
    MarkdownUtils::typeOrderedList(fixture.edit());
    QCOMPARE(fixture.text(), QStringLiteral("1. a\n  1. b\n  2. c\n2. d"));
  }
  // Leaving a deeper level discards its counter, so it restarts at 1.
  {
    Fixture fixture(QStringLiteral("  a\nb\n  c"), 0);
    fixture.selectAll();
    MarkdownUtils::typeOrderedList(fixture.edit());
    QCOMPARE(fixture.text(), QStringLiteral("  1. a\n1. b\n  1. c"));
  }
  // A toggled-off ordered line consumes no number but still resets the deeper
  // level below it.
  {
    Fixture fixture(QStringLiteral("  a\n1. parent\n  b"), 0);
    fixture.selectAll();
    MarkdownUtils::typeOrderedList(fixture.edit());
    QCOMPARE(fixture.text(), QStringLiteral("  1. a\nparent\n  1. b"));
  }
}

void TestMarkdownEditor::testOrderedListToggleOff() {
  Fixture fixture(QStringLiteral("1. a\n2. b\n3. c"), 0);
  fixture.selectAll();
  MarkdownUtils::typeOrderedList(fixture.edit());
  QCOMPARE(fixture.text(), QStringLiteral("a\nb\nc"));
}

void TestMarkdownEditor::testOrderedListSingleLine() {
  Fixture fixture(QStringLiteral("abc"), 0, 0);
  MarkdownUtils::typeOrderedList(fixture.edit());
  QCOMPARE(fixture.text(), QStringLiteral("1. abc"));
}

// Bounding only the DECLARED axis is not enough. scaleImage() preserves the
// aspect ratio when one axis is unspecified, so an extreme-ratio source turns
// an in-bounds `=4096x` into an enormous allocation along the other axis: a
// 1x8000 image would ask for 4096 x 32,768,000 px. The bound applies to the
// pixmap actually produced.
void TestMarkdownEditor::testAspectRatioDerivedAxisIsBounded() {
  QTemporaryDir dir;
  QVERIFY(dir.isValid());
  QVERIFY(!writeTestImage(dir, QStringLiteral("tall.png"), 1, 8000).isEmpty());

  withImageEditor(QStringLiteral("![](tall.png =4096x)\n"), dir.path(), [](Fixture &fixture) {
    const QPixmap *img = nullptr;
    QTRY_VERIFY_WITH_TIMEOUT((img = fixture.editor()->findImageFromDocumentResourceMgr(
                                  resourceName(QStringLiteral("tall.png"), 4096, 0))) != nullptr,
                             5000);
    // Neither axis may exceed the bound, whichever one the ratio derived.
    QVERIFY2(img->width() <= 4096 * 4, qPrintable(QString::number(img->width())));
    QVERIFY2(img->height() <= 4096 * 4, qPrintable(QString::number(img->height())));
  });
}

namespace {
const QString c_tableSource = QStringLiteral("| h1 | header2 |\n| --- | --- |\n| a | b |\n");
const QString c_tableSourceEdited = QStringLiteral("| h1 | header2 |\n| --- | --- |\n| z | b |\n");
const QString c_tableSourceAligned =
    QStringLiteral("| h1  | header2 |\n| --- | ------- |\n| z   | b       |\n");

QSharedPointer<MarkdownEditorConfig> makeTableSourceConfig(bool p_enabled = true) {
  auto config = makeConfig();
  config->m_autoFormatTableSourceEnabled = p_enabled;
  // Source formatting must not depend on the preview type mask or a sheet.
  config->m_inplacePreviewSources = MarkdownEditorConfig::NoInplacePreview;
  return config;
}

int tableSourcePosition(QTextDocument *p_doc, int p_block, int p_column) {
  return p_doc->findBlockByNumber(p_block).position() + p_column;
}

void selectTableSource(VMarkdownEditor &p_editor, int p_anchorBlock, int p_anchorColumn,
                       int p_positionBlock, int p_positionColumn) {
  QTextCursor cursor(p_editor.document());
  cursor.setPosition(tableSourcePosition(p_editor.document(), p_anchorBlock, p_anchorColumn));
  cursor.setPosition(tableSourcePosition(p_editor.document(), p_positionBlock, p_positionColumn),
                     QTextCursor::KeepAnchor);
  p_editor.getTextEdit()->setTextCursor(cursor);
}

void replaceTableSource(VMarkdownEditor &p_editor, int p_block, int p_column, int p_length,
                        const QString &p_text) {
  // Deliberately use an external cursor, not the widget's key-event pipeline.
  QTextCursor cursor(p_editor.document());
  cursor.setPosition(tableSourcePosition(p_editor.document(), p_block, p_column));
  cursor.setPosition(cursor.position() + p_length, QTextCursor::KeepAnchor);
  cursor.beginEditBlock();
  cursor.insertText(p_text);
  cursor.endEditBlock();
}
} // namespace

void TestMarkdownEditor::testTableSourceFormatDebounce() {
  for (bool enabled : {true, false}) {
    VMarkdownEditor editor(makeTableSourceConfig(enabled),
                           QSharedPointer<TextEditorParameters>::create());
    editor.setText(c_tableSource);
    QTRY_VERIFY_WITH_TIMEOUT(editor.getHighlighter()->getBlockContext(2).m_fresh, 5000);
    auto edit = editor.getTextEdit();
    selectTableSource(editor, 2, 2, 2, 3);
    QTest::keyClicks(edit, QStringLiteral("z"));
    QCOMPARE(editor.document()->toPlainText(), c_tableSourceEdited);
    QTest::qWait(200);
    QCOMPARE(editor.document()->toPlainText(), c_tableSourceEdited);

    const QString twiceEdited = QStringLiteral("| h1 | header2 |\n| --- | --- |\n| zx | b |\n");
    const QString aligned =
        QStringLiteral("| h1  | header2 |\n| --- | ------- |\n| zx  | b       |\n");
    QElapsedTimer sinceLastKey;
    qint64 firstFormattedAt = -1;
    const auto transition =
        connect(editor.document(), &QTextDocument::contentsChanged, &editor, [&]() {
          if (firstFormattedAt < 0 && editor.document()->toPlainText() == aligned) {
            firstFormattedAt = sinceLastKey.elapsed();
          }
        });
    sinceLastKey.start();
    QTest::keyClicks(edit, QStringLiteral("x"));
    QTest::qWait(200);
    QCOMPARE(editor.document()->toPlainText(), twiceEdited);
    if (enabled) {
      QTRY_COMPARE_WITH_TIMEOUT(editor.document()->toPlainText(), aligned, 5000);
      QVERIFY2(firstFormattedAt >= 500, qPrintable(QString::number(firstFormattedAt)));
    } else {
      QTest::qWait(800);
      QCOMPARE(editor.document()->toPlainText(), twiceEdited);
      QCOMPARE(firstFormattedAt, qint64(-1));
    }
    disconnect(transition);
  }
}

void TestMarkdownEditor::testTableSourceFormatProgrammaticEdits() {
  const QString firstGap = QStringLiteral("\nBetween first and middle.\n\n");
  const QString middle = QStringLiteral("| keep | untouched |\n| --- | --- |\n| mid | m |\n");
  const QString secondGap = QStringLiteral("\nBetween middle and last.\n\n");
  const QString last = QStringLiteral("| t | tail |\n|---|---|\n| c | d |\n");
  const QString source = c_tableSource + firstGap + middle + secondGap + last;
  const QString expected = c_tableSourceAligned + firstGap + middle + secondGap +
                           QStringLiteral("| t   | tail |\n| --- | ---- |\n| q   | d    |\n");
  VMarkdownEditor editor(makeTableSourceConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.setText(source);
  auto doc = editor.document();
  QTRY_VERIFY_WITH_TIMEOUT(editor.getHighlighter()->getBlockContext(14).m_fresh, 5000);
  selectTableSource(editor, 8, 3, 8, 3);

  // Qt reports one broad change spanning an untouched table in the middle.
  QTextCursor cursor(doc);
  cursor.beginEditBlock();
  cursor.setPosition(tableSourcePosition(doc, 14, 2));
  cursor.setPosition(cursor.position() + 1, QTextCursor::KeepAnchor);
  cursor.insertText(QStringLiteral("q"));
  cursor.setPosition(tableSourcePosition(doc, 2, 2));
  cursor.setPosition(cursor.position() + 1, QTextCursor::KeepAnchor);
  cursor.insertText(QStringLiteral("z"));
  cursor.endEditBlock();
  QTRY_COMPARE_WITH_TIMEOUT(doc->toPlainText(), expected, 5000);
  QCOMPARE(editor.getTextEdit()->textCursor().blockNumber(), 8);
  QCOMPARE(editor.getTextEdit()->textCursor().positionInBlock(), 3);

  // Retained block identity, rather than old absolute positions, determines dirtiness.
  cursor.setPosition(0);
  cursor.insertText(QStringLiteral("Preface.\n\n"));
  const QString shifted = QStringLiteral("Preface.\n\n") + expected;
  const int shiftedUndoSteps = doc->availableUndoSteps();
  QTest::qWait(800);
  QCOMPARE(doc->toPlainText(), shifted);
  QCOMPARE(doc->availableUndoSteps(), shiftedUndoSteps);
  QCOMPARE(editor.getTextEdit()->textCursor().blockNumber(), 10);
  QCOMPARE(editor.getTextEdit()->textCursor().positionInBlock(), 3);

  // Qt splits the first block when lines are inserted at its column zero.
  // Its old handle belongs to the prose, not the unchanged header following it.
  editor.setText(c_tableSource);
  QTRY_VERIFY_WITH_TIMEOUT(editor.getHighlighter()->getBlockContext(2).m_fresh, 5000);
  cursor = QTextCursor(doc);
  cursor.beginEditBlock();
  cursor.insertText(QStringLiteral("Intro.\n\n"));
  cursor.movePosition(QTextCursor::End);
  cursor.insertText(QStringLiteral("\nAfterward.\n"));
  cursor.endEditBlock();
  QTest::qWait(800);
  QCOMPARE(doc->toPlainText(),
           QStringLiteral("Intro.\n\n") + c_tableSource + QStringLiteral("\nAfterward.\n"));
  cursor.setPosition(0);
  cursor.setPosition(8, QTextCursor::KeepAnchor);
  cursor.removeSelectedText();
  QTest::qWait(800);
  QCOMPARE(doc->toPlainText(), c_tableSource + QStringLiteral("\nAfterward.\n"));

  // An inserted duplicate inherits the old header handle, but none of its
  // following rows. Only the new table formats; the original remains untouched.
  editor.setText(c_tableSource);
  QTRY_VERIFY_WITH_TIMEOUT(editor.getHighlighter()->getBlockContext(2).m_fresh, 5000);
  cursor = QTextCursor(doc);
  cursor.insertText(c_tableSource + QLatin1Char('\n'));
  const QString duplicate =
      QStringLiteral("| h1  | header2 |\n| --- | ------- |\n| a   | b       |\n\n") + c_tableSource;
  QTRY_COMPARE_WITH_TIMEOUT(doc->toPlainText(), duplicate, 5000);

  editor.setText(c_tableSource);
  QTRY_VERIFY_WITH_TIMEOUT(editor.getHighlighter()->getBlockContext(2).m_fresh, 5000);
  doc->setUndoRedoEnabled(false);
  replaceTableSource(editor, 2, 2, 1, QStringLiteral("z"));
  selectTableSource(editor, 2, 3, 2, 3);
  QTRY_COMPARE_WITH_TIMEOUT(doc->toPlainText(), c_tableSourceAligned, 5000);
  QVERIFY(!doc->isUndoRedoEnabled());
  QVERIFY(!doc->isUndoAvailable());
  QVERIFY(!doc->isRedoAvailable());
}

void TestMarkdownEditor::testTableSourceFormatLoadAndConfig() {
  // Each replacement clears a populated document, including the terminal character.
  for (int load = 0; load < 3; ++load) {
    VMarkdownEditor editor(makeTableSourceConfig(), QSharedPointer<TextEditorParameters>::create());
    editor.setText(QStringLiteral("previous document\n"));
    if (load == 0) {
      editor.setText(c_tableSource);
    } else if (load == 1) {
      editor.getTextEdit()->setPlainText(c_tableSource);
    } else {
      editor.document()->clear();
      editor.setText(c_tableSource);
    }
    auto doc = editor.document();
    const bool modified = doc->isModified();
    const bool undoAvailable = doc->isUndoAvailable();
    QTest::qWait(800);
    QCOMPARE(doc->toPlainText(), c_tableSource);
    QCOMPARE(doc->isModified(), modified);
    QCOMPARE(doc->isUndoAvailable(), undoAvailable);
  }

  auto config = makeTableSourceConfig(false);
  VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());
  editor.setText(c_tableSource);
  auto doc = editor.document();
  QTRY_VERIFY_WITH_TIMEOUT(editor.getHighlighter()->getBlockContext(2).m_fresh, 5000);
  config->m_autoFormatTableSourceEnabled = true;
  editor.setConfig(config);
  const bool modified = doc->isModified();
  const int enabledUndoSteps = doc->availableUndoSteps();
  QTest::qWait(800);
  QCOMPARE(doc->toPlainText(), c_tableSource);
  QCOMPARE(doc->isModified(), modified);
  QCOMPARE(doc->availableUndoSteps(), enabledUndoSteps);

  replaceTableSource(editor, 2, 2, 1, QStringLiteral("z"));
  QTest::qWait(200);
  config->m_autoFormatTableSourceEnabled = false;
  editor.setConfig(config);
  QTest::qWait(800);
  QCOMPARE(doc->toPlainText(), c_tableSourceEdited);

  config->m_autoFormatTableSourceEnabled = true;
  editor.setConfig(config);
  QTest::qWait(800);
  QCOMPARE(doc->toPlainText(), c_tableSourceEdited);

  // No event-loop turn or first-parse wait between loading and a real edit.
  editor.setText(c_tableSource);
  replaceTableSource(editor, 2, 2, 1, QStringLiteral("z"));
  selectTableSource(editor, 2, 3, 2, 3);
  QTRY_COMPARE_WITH_TIMEOUT(doc->toPlainText(), c_tableSourceAligned, 5000);

  // A bare clear has no paired insertion; it must not swallow the next cursor edit.
  doc->clear();
  QTest::qWait(800);
  QCOMPARE(doc->toPlainText(), QString());
  QTextCursor cursor(doc);
  cursor.insertText(c_tableSourceEdited);
  selectTableSource(editor, 2, 3, 2, 3);
  QTRY_COMPARE_WITH_TIMEOUT(doc->toPlainText(), c_tableSourceAligned, 5000);

  // With undo disabled, bare clear still differs from setPlainText's paired
  // insertion. Even an immediate external cursor edit must not be swallowed.
  doc->setUndoRedoEnabled(false);
  doc->clear();
  cursor = QTextCursor(doc);
  cursor.insertText(c_tableSourceEdited);
  selectTableSource(editor, 2, 3, 2, 3);
  QTRY_COMPARE_WITH_TIMEOUT(doc->toPlainText(), c_tableSourceAligned, 5000);
  QVERIFY(!doc->isUndoRedoEnabled());
  QVERIFY(!doc->isUndoAvailable());
  doc->setUndoRedoEnabled(true);

  // Removing every visible character does not remove Qt's terminal character.
  editor.setText(QStringLiteral("replace all this visible source\n"));
  QTRY_VERIFY_WITH_TIMEOUT(editor.getHighlighter()->getBlockContext(0).m_fresh, 5000);
  cursor = QTextCursor(doc);
  cursor.select(QTextCursor::Document);
  cursor.insertText(c_tableSourceEdited);
  selectTableSource(editor, 2, 3, 2, 3);
  QTRY_COMPARE_WITH_TIMEOUT(doc->toPlainText(), c_tableSourceAligned, 5000);
}

void TestMarkdownEditor::testTableSourceFormatCursorAndSelection_data() {
  QTest::addColumn<QString>("source");
  QTest::addColumn<QString>("expected");
  QTest::addColumn<int>("anchorBlock");
  QTest::addColumn<int>("anchorColumn");
  QTest::addColumn<int>("positionBlock");
  QTest::addColumn<int>("positionColumn");
  QTest::addColumn<int>("mappedAnchorColumn");
  QTest::addColumn<int>("mappedPositionColumn");
  QTest::addColumn<QString>("selected");
  QTest::addColumn<bool>("overridden");

  QTest::newRow("caret-after-body-value")
      << c_tableSource << c_tableSourceAligned << 2 << 7 << 2 << 7 << 9 << 9 << QString() << false;
  QTest::newRow("forward-body-selection") << c_tableSource << c_tableSourceAligned << 2 << 6 << 2
                                          << 7 << 8 << 9 << QStringLiteral("b") << false;
  QTest::newRow("backward-body-selection") << c_tableSource << c_tableSourceAligned << 2 << 7 << 2
                                           << 6 << 9 << 8 << QStringLiteral("b") << false;
  QTest::newRow("caret-inside-header-content") << c_tableSource << c_tableSourceAligned << 0 << 10
                                               << 0 << 10 << 11 << 11 << QString() << false;
  QTest::newRow("cross-table-next-block-column-zero")
      << c_tableSource << c_tableSourceAligned << 2 << 6 << 3 << 0 << 8 << 0
      << QStringLiteral("b       |\u2029") << false;
  QTest::newRow("overridden-selection-with-unselected-caret")
      << c_tableSource << c_tableSourceAligned << 2 << 3 << 2 << 3 << 3 << 3 << QString() << true;

  QTest::newRow("duplicate-values-use-the-second-occurrence")
      << QStringLiteral("| h1 | header2 | third |\n| --- | --- | --- |\n| a | same | same |\n")
      << QStringLiteral("| h1  | header2 | third |\n| --- | ------- | ----- |\n"
                        "| z   | same    | same  |\n")
      << 2 << 13 << 2 << 17 << 18 << 22 << QStringLiteral("same") << false;
  QTest::newRow("escaped-pipe-is-content")
      << QStringLiteral("| h1 | header2 |\n| --- | --- |\n| a | c\\|d |\n")
      << QStringLiteral("| h1  | header2 |\n| --- | ------- |\n| z   | c\\|d    |\n") << 2 << 7 << 2
      << 10 << 9 << 12 << QStringLiteral("\\|d") << false;

  // The second value starts at UTF-16 column 6, then 8 after formatting:
  // CJK occupies one unit, e + combining acute two, and the emoji two.
  const QString unicodeSource =
      QStringLiteral("| h1 | header2 |\n| --- | --- |\n| a | \u4E2De\u0301\U0001F600 |\n");
  const QString unicodeExpected =
      QStringLiteral("| h1  | header2 |\n| --- | ------- |\n| z   | \u4E2De\u0301\U0001F600   |\n");
  QTest::newRow("cjk-code-unit-not-display-width")
      << unicodeSource << unicodeExpected << 2 << 6 << 2 << 7 << 8 << 9 << QStringLiteral("\u4E2D")
      << false;
  QTest::newRow("combining-mark-offset") << unicodeSource << unicodeExpected << 2 << 8 << 2 << 9
                                         << 10 << 11 << QStringLiteral("\u0301") << false;
  QTest::newRow("surrogate-pair-endpoints") << unicodeSource << unicodeExpected << 2 << 9 << 2 << 11
                                            << 11 << 13 << QStringLiteral("\U0001F600") << false;

  QTest::newRow("content-end-wins-over-unpadded-pipe")
      << QStringLiteral("| h1 | header2 |\n| --- | --- |\n| a |b|\n") << c_tableSourceAligned << 2
      << 6 << 2 << 6 << 9 << 9 << QString() << false;
  QTest::newRow("structural-pipe-keeps-its-column")
      << c_tableSource << c_tableSourceAligned << 2 << 4 << 2 << 4 << 6 << 6 << QString() << false;
  QTest::newRow("leading-padding-keeps-distance-to-content")
      << c_tableSource << c_tableSourceAligned << 2 << 5 << 2 << 5 << 7 << 7 << QString() << false;
  QTest::newRow("trailing-padding-keeps-distance-from-content")
      << QStringLiteral("| h1 | header2 |\n| --- | --- |\n| a | b  |\n") << c_tableSourceAligned
      << 2 << 8 << 2 << 8 << 10 << 10 << QString() << false;
  QTest::newRow("line-end-keeps-distance-after-final-pipe")
      << c_tableSource << c_tableSourceAligned << 2 << 9 << 2 << 9 << 17 << 17 << QString()
      << false;
  QTest::newRow("delimiter-right-colon-keeps-side")
      << QStringLiteral("| h1 | header2 |\n| :--- | ---: |\n| a | b |\n")
      << QStringLiteral("| h1   | header2 |\n| :--- | ------: |\n| z    |       b |\n") << 1 << 12
      << 1 << 12 << 15 << 15 << QString() << false;
}

void TestMarkdownEditor::testTableSourceFormatCursorAndSelection() {
  QFETCH(QString, source);
  QFETCH(QString, expected);
  QFETCH(int, anchorBlock);
  QFETCH(int, anchorColumn);
  QFETCH(int, positionBlock);
  QFETCH(int, positionColumn);
  QFETCH(int, mappedAnchorColumn);
  QFETCH(int, mappedPositionColumn);
  QFETCH(QString, selected);
  QFETCH(bool, overridden);
  VMarkdownEditor editor(makeTableSourceConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.setText(source);
  auto doc = editor.document();
  QTRY_VERIFY_WITH_TIMEOUT(editor.getHighlighter()->getBlockContext(2).m_fresh, 5000);
  replaceTableSource(editor, 2, 2, 1, QStringLiteral("z"));
  selectTableSource(editor, anchorBlock, anchorColumn, positionBlock, positionColumn);
  auto edit = editor.getTextEdit();
  if (overridden) {
    edit->setOverriddenSelection(tableSourcePosition(doc, 2, 6), tableSourcePosition(doc, 2, 7));
    QCOMPARE(edit->selectedText(), QStringLiteral("b"));
    QVERIFY(!edit->textCursor().hasSelection());
  }
  QTRY_COMPARE_WITH_TIMEOUT(doc->toPlainText(), expected, 5000);
  const auto cursor = edit->textCursor();
  QCOMPARE(cursor.anchor(), tableSourcePosition(doc, anchorBlock, mappedAnchorColumn));
  QCOMPARE(cursor.position(), tableSourcePosition(doc, positionBlock, mappedPositionColumn));
  QCOMPARE(cursor.hasSelection(), anchorBlock != positionBlock || anchorColumn != positionColumn);
  QCOMPARE(cursor.selectedText(), selected);
  if (overridden) {
    QCOMPARE(edit->getSelection().start(), tableSourcePosition(doc, 2, 8));
    QCOMPARE(edit->getSelection().end(), tableSourcePosition(doc, 2, 9));
    QCOMPARE(edit->selectedText(), QStringLiteral("b"));
    QVERIFY(!cursor.hasSelection());
  } else {
    QCOMPARE(edit->selectedText(), selected);
  }
}

void TestMarkdownEditor::testTableSourceFormatProtectedPositions() {
  struct ProtectedPosition {
    QString m_source;
    QString m_expected;
    int m_block;
    int m_column;
    int m_retainedColumn;
  };
  const ProtectedPosition cases[] = {
      {QStringLiteral("| h1 | header2 |\n| --- | --- |\n| a          | b |\n"),
       c_tableSourceAligned, 2, 10, 3},
      {QStringLiteral("| h1 | header2 |\n| --- | --- |\n| a |              |\n"),
       QStringLiteral("| h1  | header2 |\n| --- | ------- |\n| z   |         |\n"), 2, 15, 3},
      {QStringLiteral("| h1 | header2 |\n| ---------- | --- |\n| a | b |\n"), c_tableSourceAligned,
       1, 10, 3},
  };
  for (const auto &item : cases) {
    VMarkdownEditor editor(makeTableSourceConfig(), QSharedPointer<TextEditorParameters>::create());
    editor.setText(item.m_source);
    auto doc = editor.document();
    QTRY_VERIFY_WITH_TIMEOUT(editor.getHighlighter()->getBlockContext(2).m_fresh, 5000);
    replaceTableSource(editor, 2, 2, 1, QStringLiteral("z"));
    selectTableSource(editor, item.m_block, item.m_column, item.m_block, item.m_column);
    const QString edited = doc->toPlainText();
    const int position = editor.getTextEdit()->textCursor().position();
    QTest::qWait(800);
    QCOMPARE(doc->toPlainText(), edited);
    QCOMPARE(editor.getTextEdit()->textCursor().position(), position);
    QCOMPARE(editor.getTextEdit()->textCursor().anchor(), position);

    // Cursor movement, with no new source edit, releases only the deferred table.
    selectTableSource(editor, item.m_block, item.m_retainedColumn, item.m_block,
                      item.m_retainedColumn);
    QTRY_COMPARE_WITH_TIMEOUT(doc->toPlainText(), item.m_expected, 5000);
    QCOMPARE(editor.getTextEdit()->textCursor().position(),
             tableSourcePosition(doc, item.m_block, item.m_retainedColumn));
    QVERIFY(!editor.getTextEdit()->textCursor().hasSelection());
  }

  // An empty field maps by distance from its preceding pipe, not a guessed value start.
  {
    VMarkdownEditor editor(makeTableSourceConfig(), QSharedPointer<TextEditorParameters>::create());
    editor.setText(QStringLiteral("| h1 | header2 |\n| --- | --- |\n| a |  |\n"));
    QTRY_VERIFY_WITH_TIMEOUT(editor.getHighlighter()->getBlockContext(2).m_fresh, 5000);
    replaceTableSource(editor, 2, 2, 1, QStringLiteral("z"));
    selectTableSource(editor, 2, 6, 2, 6);
    QTRY_COMPARE_WITH_TIMEOUT(
        editor.document()->toPlainText(),
        QStringLiteral("| h1  | header2 |\n| --- | ------- |\n| z   |         |\n"), 5000);
    QCOMPARE(editor.getTextEdit()->textCursor().positionInBlock(), 8);
  }

  VMarkdownEditor editor(makeTableSourceConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(640, 480);
  editor.show();
  editor.activateWindow();
  auto edit = editor.getTextEdit();
  edit->setFocus();
  QTRY_VERIFY_WITH_TIMEOUT(edit->hasFocus(), 5000);
  editor.setText(c_tableSource);
  auto doc = editor.document();
  QTRY_VERIFY_WITH_TIMEOUT(editor.getHighlighter()->getBlockContext(2).m_fresh, 5000);
  replaceTableSource(editor, 2, 2, 1, QStringLiteral("z"));
  selectTableSource(editor, 2, 3, 2, 3);
  QInputMethodEvent preedit(QStringLiteral("\u3042"), QList<QInputMethodEvent::Attribute>());
  QCoreApplication::sendEvent(edit, &preedit);
  const auto body = doc->findBlockByNumber(2);
  QVERIFY(body.layout());
  QCOMPARE(body.layout()->preeditAreaText(), QStringLiteral("\u3042"));
  const int preeditPosition = edit->textCursor().position();
  QTest::qWait(800);
  QCOMPARE(doc->toPlainText(), c_tableSourceEdited);
  QCOMPARE(body.layout()->preeditAreaText(), QStringLiteral("\u3042"));
  QCOMPARE(edit->textCursor().position(), preeditPosition);
  QVERIFY(edit->hasFocus());

  QInputMethodEvent commit;
  commit.setCommitString(QStringLiteral("\u3042"));
  QCoreApplication::sendEvent(edit, &commit);
  const QString committed = QStringLiteral("| h1 | header2 |\n| --- | --- |\n| z\u3042 | b |\n");
  const QString aligned =
      QStringLiteral("| h1  | header2 |\n| --- | ------- |\n| z\u3042 | b       |\n");
  QCOMPARE(doc->toPlainText(), committed);
  QTest::qWait(200);
  QCOMPARE(doc->toPlainText(), committed);
  QTRY_COMPARE_WITH_TIMEOUT(doc->toPlainText(), aligned, 5000);
  QCOMPARE(doc->findBlockByNumber(2).layout()->preeditAreaText(), QString());
  QCOMPARE(edit->textCursor().positionInBlock(), 4);
}

void TestMarkdownEditor::testTableSourceFormatUndoRedo() {
  for (bool programmatic : {false, true}) {
    VMarkdownEditor editor(makeTableSourceConfig(), QSharedPointer<TextEditorParameters>::create());
    editor.setText(c_tableSource);
    auto doc = editor.document();
    auto edit = editor.getTextEdit();
    QTRY_VERIFY_WITH_TIMEOUT(editor.getHighlighter()->getBlockContext(2).m_fresh, 5000);
    replaceTableSource(editor, 2, 2, 1, QStringLiteral("z"));
    selectTableSource(editor, 2, 3, 2, 3);
    QTRY_COMPARE_WITH_TIMEOUT(doc->toPlainText(), c_tableSourceAligned, 5000);

    if (programmatic) {
      doc->undo();
    } else {
      edit->undo();
    }
    QCOMPARE(doc->toPlainText(), c_tableSource);
    QVERIFY(doc->isRedoAvailable());
    const int redoSteps = doc->availableRedoSteps();
    QTest::qWait(800);
    QCOMPARE(doc->toPlainText(), c_tableSource);
    QCOMPARE(doc->availableRedoSteps(), redoSteps);
    QVERIFY(doc->isRedoAvailable());

    if (programmatic) {
      doc->redo();
    } else {
      edit->redo();
    }
    QCOMPARE(doc->toPlainText(), c_tableSourceAligned);
    const int undoSteps = doc->availableUndoSteps();
    QTest::qWait(800);
    QCOMPARE(doc->toPlainText(), c_tableSourceAligned);
    QCOMPARE(doc->availableUndoSteps(), undoSteps);
    QVERIFY(!doc->isRedoAvailable());

    // Undo a real edit before its debounce, then branch from the undone state.
    editor.setText(c_tableSource);
    QTRY_VERIFY_WITH_TIMEOUT(editor.getHighlighter()->getBlockContext(2).m_fresh, 5000);
    replaceTableSource(editor, 2, 2, 1, QStringLiteral("z"));
    QTest::qWait(200);
    if (programmatic) {
      doc->undo();
    } else {
      edit->undo();
    }
    QCOMPARE(doc->toPlainText(), c_tableSource);
    QVERIFY(doc->isRedoAvailable());
    QTest::qWait(800);
    QCOMPARE(doc->toPlainText(), c_tableSource);
    QVERIFY(doc->isRedoAvailable());

    replaceTableSource(editor, 2, 2, 1, QStringLiteral("y"));
    selectTableSource(editor, 2, 3, 2, 3);
    QVERIFY(!doc->isRedoAvailable());
    const QString branched =
        QStringLiteral("| h1  | header2 |\n| --- | ------- |\n| y   | b       |\n");
    QTRY_COMPARE_WITH_TIMEOUT(doc->toPlainText(), branched, 5000);
    if (programmatic) {
      doc->undo();
    } else {
      edit->undo();
    }
    QCOMPARE(doc->toPlainText(), c_tableSource);
  }
}

void TestMarkdownEditor::testTableInterruptsListParagraph() {
  auto config = makeTableSourceConfig();
  config->m_inplacePreviewSources = MarkdownEditorConfig::Table;
  config->m_autoFoldPreviewedBlocksEnabled = false;
  VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());
  const QString prefix = QStringLiteral("- before\n- item\n");
  const QString suffix = QStringLiteral("\n- after");
  const QString table = QStringLiteral("  | h1 | header2 |\n  | --- | --- |\n  | a | b |");
  const QString aligned =
      QStringLiteral("  | h1  | header2 |\n  | --- | ------- |\n  | z   | b       |");
  editor.resize(640, 480);
  editor.setText(prefix + table + suffix);
  editor.show();
  selectTableSource(editor, 5, 3, 5, 3);
  auto widgets = [&]() {
    return editor.getTextEdit()->viewport()->findChildren<PreviewWidget *>(
        QString(), Qt::FindDirectChildrenOnly);
  };
  QTRY_COMPARE_WITH_TIMEOUT(widgets().size(), 1, 5000);
  auto preview = widgets().first()->previewContext()->preview();
  QCOMPARE(preview->type(), PreviewElementType::Table);
  QCOMPARE(preview->startPos(), prefix.size());
  QCOMPARE(preview->endPos(), prefix.size() + table.size());
  QCOMPARE(preview->sourceMarkdown(), table);

  replaceTableSource(editor, 4, 4, 1, QStringLiteral("z"));
  QTRY_COMPARE_WITH_TIMEOUT(editor.document()->toPlainText(), prefix + aligned + suffix, 5000);
  QTRY_COMPARE_WITH_TIMEOUT(widgets().size(), 1, 5000);
  QTRY_COMPARE_WITH_TIMEOUT(widgets().first()->previewContext()->preview()->sourceMarkdown(),
                            aligned, 5000);
  preview = widgets().first()->previewContext()->preview();
  QCOMPARE(preview->startPos(), prefix.size());
  QCOMPARE(preview->endPos(), prefix.size() + aligned.size());
}

void TestMarkdownEditor::testTableSourceFormatSyntaxBoundaries() {
  {
    VMarkdownEditor editor(makeTableSourceConfig(), QSharedPointer<TextEditorParameters>::create());
    const QString source = QStringLiteral("> | left | center | right | \u4E2D\u6587 |\n"
                                          "> | :--- | :---: | ---: | --- |\n"
                                          "> | a | b | c\\|d | e |\n");
    // The existing sheet/parser fixture, with explicit full-source expectations.
    const QString expected =
        QStringLiteral("> | left               | center | right | \u4E2D\u6587 |\n"
                       "> | :----------------- | :----: | ----: | ---- |\n"
                       "> | a much wider value |   b    |  c\\|d | e    |\n");
    editor.setText(source);
    QTRY_VERIFY_WITH_TIMEOUT(editor.getHighlighter()->getBlockContext(2).m_fresh, 5000);
    replaceTableSource(editor, 2, 4, 1, QStringLiteral("a much wider value"));
    selectTableSource(editor, 2, 1, 2, 1);
    QTRY_COMPARE_WITH_TIMEOUT(editor.document()->toPlainText(), expected, 5000);
    QCOMPARE(editor.getTextEdit()->textCursor().positionInBlock(), 1);
    QTRY_VERIFY_WITH_TIMEOUT(editor.getHighlighter()->getBlockContext(2).m_fresh, 5000);
  }

  {
    VMarkdownEditor editor(makeTableSourceConfig(), QSharedPointer<TextEditorParameters>::create());
    editor.setText(QStringLiteral("| h1 | header2 |\n| --- |  |\n| a | b |\n"));
    QTRY_VERIFY_WITH_TIMEOUT(editor.getHighlighter()->getBlockContext(2).m_fresh, 5000);
    replaceTableSource(editor, 1, 8, 0, QStringLiteral("---"));
    selectTableSource(editor, 2, 3, 2, 3);
    QTRY_COMPARE_WITH_TIMEOUT(
        editor.document()->toPlainText(),
        QStringLiteral("| h1  | header2 |\n| --- | ------- |\n| a   | b       |\n"), 5000);
  }

  struct UnsupportedSource {
    QString m_source;
    QString m_edited;
    int m_block;
    int m_column;
  };
  const UnsupportedSource unsupported[] = {
      {QStringLiteral("| h1 | header2 |\n| --- |  |\n| a | b |\n"),
       QStringLiteral("| h1 | header2 |\n| --- |  |\n| z | b |\n"), 2, 2},
      {QStringLiteral("| h1 | header2 |\nnot a delimiter\n| a | b |\n"),
       QStringLiteral("| h1 | header2 |\nnot a delimiter\n| z | b |\n"), 2, 2},
      {QStringLiteral("```markdown\n| h1 | header2 |\n| --- | --- |\n| a | b |\n```\n"),
       QStringLiteral("```markdown\n| h1 | header2 |\n| --- | --- |\n| z | b |\n```\n"), 3, 2},
      {QStringLiteral("<table>\n<tr><th>h1</th><th>header2</th></tr>\n"
                      "<tr><td>a</td><td>b</td></tr>\n</table>\n"),
       QStringLiteral("<table>\n<tr><th>h1</th><th>header2</th></tr>\n"
                      "<tr><td>z</td><td>b</td></tr>\n</table>\n"),
       2, 8},
      // These valid quote spellings have different continuation prefixes. Copying
      // the delimiter's prefix over the body would silently rewrite the container.
      {QStringLiteral("> | h1 | header2 |\n> | --- | --- |\n>| a | b |\n"),
       QStringLiteral("> | h1 | header2 |\n> | --- | --- |\n>| z | b |\n"), 2, 3},
      {QStringLiteral("| h1 | header2 |\n| --- | --- |\n| a | b | excess |\n"),
       QStringLiteral("| h1 | header2 |\n| --- | --- |\n| z | b | excess |\n"), 2, 2},
  };
  for (const auto &item : unsupported) {
    VMarkdownEditor editor(makeTableSourceConfig(), QSharedPointer<TextEditorParameters>::create());
    editor.setText(item.m_source);
    QTRY_VERIFY_WITH_TIMEOUT(editor.getHighlighter()->getBlockContext(item.m_block).m_fresh, 5000);
    replaceTableSource(editor, item.m_block, item.m_column, 1, QStringLiteral("z"));
    selectTableSource(editor, item.m_block, item.m_column + 1, item.m_block, item.m_column + 1);
    auto doc = editor.document();
    QCOMPARE(doc->toPlainText(), item.m_edited);
    const int undoSteps = doc->availableUndoSteps();
    QTest::qWait(800);
    QCOMPARE(doc->toPlainText(), item.m_edited);
    QCOMPARE(doc->availableUndoSteps(), undoSteps);
  }

  {
    VMarkdownEditor editor(makeTableSourceConfig(), QSharedPointer<TextEditorParameters>::create());
    editor.setText(QStringLiteral("| h1 | header2 |\n| --- | --- |\n| a |\n"));
    QTRY_VERIFY_WITH_TIMEOUT(editor.getHighlighter()->getBlockContext(2).m_fresh, 5000);
    replaceTableSource(editor, 2, 2, 1, QStringLiteral("z"));
    // The old last pipe closes the first field, not the newly inserted empty one.
    selectTableSource(editor, 2, 4, 2, 4);
    QTRY_COMPARE_WITH_TIMEOUT(
        editor.document()->toPlainText(),
        QStringLiteral("| h1  | header2 |\n| --- | ------- |\n| z   |         |\n"), 5000);
    QCOMPARE(editor.getTextEdit()->textCursor().positionInBlock(), 6);
  }

  {
    VMarkdownEditor editor(makeTableSourceConfig(), QSharedPointer<TextEditorParameters>::create());
    // 100 CJK characters (200 columns) plus one ASCII character exceed the
    // display-width ceiling despite taking only 101 UTF-16 code units.
    const QString wide = QString(100, QChar(0x4E2D)) + QLatin1Char('w');
    const QString source = QStringLiteral("| h1 | header2 |\n| --- | ------- |\n| a | ") + wide +
                           QStringLiteral(" |\n");
    const QString expected =
        QStringLiteral("| h1 | header2 |\n| --- | --- |\n| z | ") + wide + QStringLiteral(" |\n");
    editor.setText(source);
    QTRY_VERIFY_WITH_TIMEOUT(editor.getHighlighter()->getBlockContext(2).m_fresh, 5000);
    replaceTableSource(editor, 2, 2, 1, QStringLiteral("z"));
    selectTableSource(editor, 2, 3, 2, 3);
    QTRY_COMPARE_WITH_TIMEOUT(editor.document()->toPlainText(), expected, 5000);
  }
}

void TestMarkdownEditor::testTableSourceFormatIdempotence() {
  auto config = makeTableSourceConfig();
  VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());
  editor.setText(c_tableSource);
  auto doc = editor.document();
  auto edit = editor.getTextEdit();
  QTRY_VERIFY_WITH_TIMEOUT(editor.getHighlighter()->getBlockContext(2).m_fresh, 5000);
  replaceTableSource(editor, 2, 2, 1, QStringLiteral("z"));
  selectTableSource(editor, 2, 7, 2, 6);
  QTest::qWait(200);
  // Applying the same enabled value must not cancel genuine pending work.
  editor.setConfig(config);
  QTRY_COMPARE_WITH_TIMEOUT(doc->toPlainText(), c_tableSourceAligned, 5000);
  QTRY_VERIFY_WITH_TIMEOUT(editor.getHighlighter()->getBlockContext(2).m_fresh, 5000);
  const auto cursor = edit->textCursor();
  // Fresh AST delivery precedes queued rehighlight/layout work, which itself
  // advances QTextDocument::revision() without changing source. Settle it first.
  QTest::qWait(250);
  const int revision = doc->revision();
  const int undoSteps = doc->availableUndoSteps();
  const int redoSteps = doc->availableRedoSteps();
  const bool undoAvailable = doc->isUndoAvailable();
  const bool redoAvailable = doc->isRedoAvailable();
  QTest::qWait(800);
  QCOMPARE(doc->toPlainText(), c_tableSourceAligned);
  QCOMPARE(edit->textCursor().anchor(), cursor.anchor());
  QCOMPARE(edit->textCursor().position(), cursor.position());
  QCOMPARE(doc->revision(), revision);
  QCOMPARE(doc->availableUndoSteps(), undoSteps);
  QCOMPARE(doc->availableRedoSteps(), redoSteps);
  QCOMPARE(doc->isUndoAvailable(), undoAvailable);
  QCOMPARE(doc->isRedoAvailable(), redoAvailable);

  editor.getHighlighter()->rehighlight();
  editor.setConfig(config);
  QTest::qWait(250);
  const int rehighlightRevision = doc->revision();
  const int reconfiguredUndoSteps = doc->availableUndoSteps();
  const int reconfiguredRedoSteps = doc->availableRedoSteps();
  QTest::qWait(800);
  QCOMPARE(doc->toPlainText(), c_tableSourceAligned);
  QCOMPARE(edit->textCursor().anchor(), cursor.anchor());
  QCOMPARE(edit->textCursor().position(), cursor.position());
  QCOMPARE(edit->textCursor().selectedText(), QStringLiteral("b"));
  QCOMPARE(doc->revision(), rehighlightRevision);
  QCOMPARE(doc->availableUndoSteps(), reconfiguredUndoSteps);
  QCOMPARE(doc->availableRedoSteps(), reconfiguredRedoSteps);

  // A real insert/delete sequence can finish at exactly the loaded baseline.
  // It must not align that otherwise-unaligned table or add an empty command.
  editor.setText(c_tableSource);
  QTRY_VERIFY_WITH_TIMEOUT(editor.getHighlighter()->getBlockContext(2).m_fresh, 5000);
  QTextCursor cancelling(doc);
  cancelling.setPosition(tableSourcePosition(doc, 2, 3));
  cancelling.insertText(QStringLiteral("x"));
  cancelling.deletePreviousChar();
  selectTableSource(editor, 2, 3, 2, 3);
  QTRY_VERIFY_WITH_TIMEOUT(editor.getHighlighter()->getBlockContext(2).m_fresh, 5000);
  QTest::qWait(250);
  const int cancelledRevision = doc->revision();
  const int cancelledUndoSteps = doc->availableUndoSteps();
  const int cancelledRedoSteps = doc->availableRedoSteps();
  QTest::qWait(800);
  QCOMPARE(doc->toPlainText(), c_tableSource);
  QCOMPARE(doc->revision(), cancelledRevision);
  QCOMPARE(doc->availableUndoSteps(), cancelledUndoSteps);
  QCOMPARE(doc->availableRedoSteps(), cancelledRedoSteps);
  QCOMPARE(edit->textCursor().positionInBlock(), 3);
  QVERIFY(!edit->textCursor().hasSelection());
}

namespace {
QSharedPointer<MarkdownEditorConfig> makeListSourceConfig(bool p_enabled = true,
                                                          bool p_tablesEnabled = false) {
  auto config = makeTableSourceConfig(p_tablesEnabled);
  config->m_autoNumberOrderedListsEnabled = p_enabled;
  return config;
}

QSharedPointer<MarkdownEditorConfig> makeViListSourceConfig(bool p_enabled = false) {
  auto config = makeListSourceConfig(p_enabled);
  config->m_textEditorConfig->m_inputMode = InputMode::ViMode;
  return config;
}

// Clipboard-based cut/paste must not leave state behind for another test.
class ClipboardRestore {
public:
  ClipboardRestore() : m_saved(new QMimeData) {
    const auto original = QGuiApplication::clipboard()->mimeData();
    if (original) {
      for (const auto &format : original->formats()) {
        m_saved->setData(format, original->data(format));
      }
    }
  }
  ~ClipboardRestore() { QGuiApplication::clipboard()->setMimeData(m_saved.release()); }

private:
  std::unique_ptr<QMimeData> m_saved;
};

// Compare consumer-visible trees and inert rendered HTML, independently of the
// editor's projection. Only explicitly permitted ordered-list starts may differ.
void verifyListStructurePreserved(const QString &p_before, const QString &p_after,
                                  const QVector<int> &p_starts = {}, bool p_compareXml = true) {
  const auto beforeUtf8 = p_before.toUtf8();
  const auto afterUtf8 = p_after.toUtf8();
  using Tree = std::unique_ptr<cmark_node, decltype(&cmark_node_free)>;
  Tree before(cmark_parse_document(beforeUtf8.constData(), beforeUtf8.size(), CMARK_OPT_DEFAULT),
              &cmark_node_free);
  Tree after(cmark_parse_document(afterUtf8.constData(), afterUtf8.size(), CMARK_OPT_DEFAULT),
             &cmark_node_free);
  QVERIFY(before);
  QVERIFY(after);
  if (!p_starts.isEmpty()) {
    std::unique_ptr<cmark_iter, decltype(&cmark_iter_free)> iter(cmark_iter_new(before.get()),
                                                                 &cmark_iter_free);
    int ordinal = 0;
    cmark_event_type event;
    while ((event = cmark_iter_next(iter.get())) != CMARK_EVENT_DONE) {
      auto node = cmark_iter_get_node(iter.get());
      if (event == CMARK_EVENT_ENTER && cmark_node_get_type(node) == CMARK_NODE_LIST &&
          cmark_node_get_list_type(node) == CMARK_ORDERED_LIST) {
        QVERIFY(ordinal < p_starts.size());
        QVERIFY(cmark_node_set_list_start(node, p_starts[ordinal++]));
      }
    }
    QCOMPARE(ordinal, p_starts.size());
  }
  auto release = cmark_get_default_mem_allocator()->free;
  using Render = std::unique_ptr<char, decltype(release)>;
  if (p_compareXml) {
    Render beforeXml(cmark_render_xml(before.get(), CMARK_OPT_DEFAULT), release);
    Render afterXml(cmark_render_xml(after.get(), CMARK_OPT_DEFAULT), release);
    QVERIFY(beforeXml && afterXml);
    QCOMPARE(QByteArray(afterXml.get()), QByteArray(beforeXml.get()));
  }
  Render beforeHtml(cmark_render_html(before.get(), CMARK_OPT_UNSAFE), release);
  Render afterHtml(cmark_render_html(after.get(), CMARK_OPT_UNSAFE), release);
  QVERIFY(beforeHtml && afterHtml);
  QCOMPARE(QByteArray(afterHtml.get()), QByteArray(beforeHtml.get()));
}
} // namespace

void TestMarkdownEditor::testOrderedListEnterTabStartsNestedList() {
  const QString afterReturn = QStringLiteral("1. first\n2. \n2. second");
  const QString afterTab = QStringLiteral("1. first\n    1. \n2. second");
  for (bool enabled : {false, true}) {
    for (bool fresh : {false, true}) {
      auto config = makeListSourceConfig(enabled);
      config->m_textEditorConfig->m_expandTab = true;
      config->m_textEditorConfig->m_tabStopWidth = 4;
      Fixture fixture(QStringLiteral("1. first\n2. second"), 0, -1, config);
      if (fresh) {
        fixture.waitForFreshListAst();
      }

      fixture.pressReturn();
      QCOMPARE(fixture.text(), afterReturn);
      // Do not pump events: Tab must reset the marker before asynchronous numbering runs.
      QTest::keyClick(fixture.edit(), Qt::Key_Tab);
      QCOMPARE(fixture.text(), afterTab);
      QCOMPARE(fixture.edit()->textCursor().blockNumber(), 1);
      QCOMPARE(fixture.edit()->textCursor().positionInBlock(), 7);
      QVERIFY(!fixture.edit()->textCursor().hasSelection());

      fixture.edit()->undo();
      QCOMPARE(fixture.text(), afterReturn);
      fixture.edit()->redo();
      QCOMPARE(fixture.text(), afterTab);
      QCOMPARE(fixture.edit()->textCursor().blockNumber(), 1);
      QCOMPARE(fixture.edit()->textCursor().positionInBlock(), 7);
      QVERIFY(!fixture.edit()->textCursor().hasSelection());

      QTest::keyClicks(fixture.edit(), QStringLiteral("child"));
      fixture.waitForFreshListAst();
      QTest::qWait(800);
      QCOMPARE(fixture.text(), QStringLiteral("1. first\n    1. child\n2. second"));

      // Empty markers cannot interrupt a paragraph either; inspect the tree after typing.
      const auto utf8 = fixture.text().toUtf8();
      using Tree = std::unique_ptr<cmark_node, decltype(&cmark_node_free)>;
      Tree tree(cmark_parse_document(utf8.constData(), utf8.size(), CMARK_OPT_DEFAULT),
                &cmark_node_free);
      QVERIFY(tree);
      QCOMPARE(cmark_node_get_type(tree.get()), CMARK_NODE_DOCUMENT);
      const auto outer = cmark_node_first_child(tree.get());
      QVERIFY(outer);
      QCOMPARE(cmark_node_get_type(outer), CMARK_NODE_LIST);
      QCOMPARE(cmark_node_get_list_type(outer), CMARK_ORDERED_LIST);
      QVERIFY(!cmark_node_next(outer));

      const auto first = cmark_node_first_child(outer);
      QVERIFY(first);
      QCOMPARE(cmark_node_get_type(first), CMARK_NODE_ITEM);
      const auto second = cmark_node_next(first);
      QVERIFY(second);
      QCOMPARE(cmark_node_get_type(second), CMARK_NODE_ITEM);
      QVERIFY(!cmark_node_next(second));

      const auto paragraph = cmark_node_first_child(first);
      QVERIFY(paragraph);
      QCOMPARE(cmark_node_get_type(paragraph), CMARK_NODE_PARAGRAPH);
      const auto nested = cmark_node_next(paragraph);
      QVERIFY(nested);
      QCOMPARE(cmark_node_get_type(nested), CMARK_NODE_LIST);
      QCOMPARE(cmark_node_get_list_type(nested), CMARK_ORDERED_LIST);
      QCOMPARE(cmark_node_get_list_start(nested), 1);
      QVERIFY(!cmark_node_next(nested));
      const auto child = cmark_node_first_child(nested);
      QVERIFY(child);
      QCOMPARE(cmark_node_get_type(child), CMARK_NODE_ITEM);
      QVERIFY(!cmark_node_next(child));

      const auto secondParagraph = cmark_node_first_child(second);
      QVERIFY(secondParagraph);
      QCOMPARE(cmark_node_get_type(secondParagraph), CMARK_NODE_PARAGRAPH);
      QVERIFY(!cmark_node_next(secondParagraph));
    }
  }
}

void TestMarkdownEditor::testListAstContinuation() {
  struct LocalCase {
    QString m_source;
    QString m_expected;
    int m_column;
  };
  const LocalCase local[] = {
      {QStringLiteral("3) a"), QStringLiteral("3) a\n4) "), 3},
      {QStringLiteral("> - [x] a"), QStringLiteral("> - [x] a\n> - [ ] "), 8},
      {QStringLiteral("+ a"), QStringLiteral("+ a\n+ "), 2},
      {QStringLiteral("* a"), QStringLiteral("* a\n* "), 2},
      {QStringLiteral("0. a"), QStringLiteral("0. a\n1. "), 3},
  };
  for (bool fresh : {false, true}) {
    for (const auto &item : local) {
      Fixture fixture(item.m_source, 0);
      if (fresh) {
        fixture.waitForFreshListAst();
      }
      fixture.pressReturn();
      QCOMPARE(fixture.text(), item.m_expected);
      QCOMPARE(fixture.edit()->textCursor().positionInBlock(), item.m_column);
      fixture.edit()->undo();
      QCOMPARE(fixture.text(), item.m_source);
    }
  }

  // The cold path knows only the visible outer marker/current-line indentation.
  for (bool fresh : {false, true}) {
    Fixture nested(QStringLiteral("- - a"), 0);
    if (fresh) {
      nested.waitForFreshListAst();
    }
    nested.pressReturn();
    QCOMPARE(nested.text(), fresh ? QStringLiteral("- - a\n  - ") : QStringLiteral("- - a\n- "));

    Fixture paragraph(QStringLiteral("- a\n  continuation"), 1);
    if (fresh) {
      paragraph.waitForFreshListAst();
    }
    paragraph.pressReturn();
    QCOMPARE(paragraph.text(), fresh ? QStringLiteral("- a\n  continuation\n- ")
                                     : QStringLiteral("- a\n  continuation\n  "));
  }
  {
    Fixture fixture(QStringLiteral("> - a\ncontinuation"), 1);
    fixture.waitForFreshListAst();
    fixture.pressReturn();
    QCOMPARE(fixture.text(), QStringLiteral("> - a\ncontinuation\n> - "));
  }
  {
    Fixture fixture(QStringLiteral("- first\n\n  3) a\n- second\n\n  7) b"), 2);
    fixture.waitForFreshListAst();
    fixture.pressReturn();
    QCOMPARE(fixture.text(), QStringLiteral("- first\n\n  3) a\n  4) \n- second\n\n  7) b"));
  }
  {
    // A non-one ordered marker cannot interrupt the parent's paragraph.
    Fixture fixture(QStringLiteral("- first\n  3) prose"), 1);
    fixture.waitForFreshListAst();
    fixture.pressReturn();
    QCOMPARE(fixture.text(), QStringLiteral("- first\n  3) prose\n- "));
  }
  for (bool enabled : {false, true}) {
    Fixture fixture(QStringLiteral("3. a\n9. b"), 1, -1, makeListSourceConfig(enabled));
    fixture.waitForFreshListAst();
    fixture.pressReturn();
    QCOMPARE(fixture.text(),
             enabled ? QStringLiteral("3. a\n9. b\n5. ") : QStringLiteral("3. a\n9. b\n10. "));
    if (enabled) {
      QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("3. a\n4. b\n5. "), 5000);
    } else {
      QTest::qWait(800);
      QCOMPARE(fixture.text(), QStringLiteral("3. a\n9. b\n10. "));
    }
  }
}

void TestMarkdownEditor::testListAstExitAndSelection() {
  struct ExitCase {
    QString m_source;
    int m_column;
    QString m_expected;
  };
  const ExitCase exits[] = {
      {QStringLiteral("  - "), 4, QStringLiteral("  ")},
      {QStringLiteral("> - "), 4, QStringLiteral("> ")},
      {QStringLiteral("  -   "), 4, QStringLiteral("  ")},
      {QStringLiteral("> - [x]   "), 10, QStringLiteral("> ")},
  };
  for (bool fresh : {false, true}) {
    for (const auto &item : exits) {
      Fixture fixture(item.m_source, 0, item.m_column);
      if (fresh) {
        fixture.waitForFreshListAst();
      }
      fixture.pressReturn();
      QCOMPARE(fixture.text(), item.m_expected);
      QCOMPARE(fixture.edit()->textCursor().position(), item.m_expected.size());
      fixture.edit()->undo();
      QCOMPARE(fixture.text(), item.m_source);
    }
    for (const auto &marker : {QStringLiteral("- "), QStringLiteral("1. ")}) {
      Fixture fixture(marker + QStringLiteral("text"), 0, marker.size());
      if (fresh) {
        fixture.waitForFreshListAst();
      }
      fixture.pressReturn();
      const auto next = marker == QStringLiteral("- ") ? marker : QStringLiteral("2. ");
      QCOMPARE(fixture.text(), marker + QLatin1Char('\n') + next + QStringLiteral("text"));
      QCOMPARE(fixture.edit()->textCursor().blockNumber(), 1);
      QCOMPARE(fixture.edit()->textCursor().positionInBlock(), next.size());
      fixture.edit()->undo();
      QCOMPARE(fixture.text(), marker + QStringLiteral("text"));
    }
    for (bool backward : {false, true}) {
      const QString source = QStringLiteral("3) alpha\n4) beta");
      Fixture fixture(source);
      if (fresh) {
        fixture.waitForFreshListAst();
      }
      if (backward) {
        fixture.select(1, 5, 0, 5);
      } else {
        fixture.select(0, 5, 1, 5);
      }
      fixture.pressReturn();
      QCOMPARE(fixture.text(), QStringLiteral("3) al\n4) ta"));
      QCOMPARE(fixture.edit()->textCursor().position(), 9);
      QVERIFY(!fixture.edit()->textCursor().hasSelection());
      fixture.edit()->undo();
      QCOMPARE(fixture.text(), source);

      Fixture plain(QStringLiteral("plain\n> - item"));
      if (fresh) {
        plain.waitForFreshListAst();
      }
      if (backward) {
        plain.select(1, 8, 0, 5);
      } else {
        plain.select(0, 5, 1, 8);
      }
      plain.pressReturn();
      QCOMPARE(plain.text(), QStringLiteral("plain\n"));
      QCOMPARE(plain.edit()->textCursor().position(), 6);
      plain.edit()->undo();
      QCOMPARE(plain.text(), QStringLiteral("plain\n> - item"));
    }
  }
  {
    Fixture fixture(QStringLiteral("- \n  - child"), 0);
    fixture.waitForFreshListAst();
    fixture.pressReturn();
    QCOMPARE(fixture.text(), QStringLiteral("- \n- \n  - child"));
    QCOMPARE(fixture.edit()->textCursor().blockNumber(), 1);
    fixture.edit()->undo();
    QCOMPARE(fixture.text(), QStringLiteral("- \n  - child"));
  }
  {
    Fixture fixture(QStringLiteral("- text"), 0, 0);
    fixture.waitForFreshListAst();
    fixture.pressReturn();
    QCOMPARE(fixture.text(), QStringLiteral("\n- text"));
    QCOMPARE(fixture.edit()->textCursor().position(), 1);
  }
}

void TestMarkdownEditor::testListAstCodeAndStaleness() {
  struct VetoCase {
    QString m_source;
    int m_block;
    QString m_expected;
  };
  const VetoCase cases[] = {
      {QStringLiteral("```\n- a\n```"), 1, QStringLiteral("```\n- a\n\n```")},
      {QStringLiteral("    - a"), 0, QStringLiteral("    - a\n    ")},
      {QStringLiteral("<div>\n- a\n</div>"), 1, QStringLiteral("<div>\n- a\n\n</div>")},
      {QStringLiteral("- - -"), 0, QStringLiteral("- - -\n")},
      {QStringLiteral("- a\n  # heading"), 1, QStringLiteral("- a\n  # heading\n  ")},
      {QStringLiteral("- a\n\n      - code"), 2, QStringLiteral("- a\n\n      - code\n      ")},
      {QStringLiteral("- a\n\n  <div>\n  - html\n  </div>"), 3,
       QStringLiteral("- a\n\n  <div>\n  - html\n  \n  </div>")},
      {QStringLiteral("$$\n- a\n$$"), 1, QStringLiteral("$$\n- a\n\n$$")},
      {QStringLiteral("- a\n  ```\n  1. code\n  ```"), 2,
       QStringLiteral("- a\n  ```\n  1. code\n  \n  ```")},
      {QStringLiteral("- a\n  > quoted"), 1, QStringLiteral("- a\n  > quoted\n  > ")},
      {QStringLiteral("- a\n\n  | h | v |\n  | --- | --- |\n  | x | y |"), 4,
       QStringLiteral("- a\n\n  | h | v |\n  | --- | --- |\n  | x | y |\n  ")},
  };
  for (const auto &item : cases) {
    Fixture fixture(item.m_source, item.m_block);
    fixture.waitForFreshListAst();
    fixture.pressReturn();
    QCOMPARE(fixture.text(), item.m_expected);
    fixture.edit()->undo();
    QCOMPARE(fixture.text(), item.m_source);
  }
  {
    Fixture fixture(QStringLiteral("```\n3) code\n```"), 1);
    fixture.waitForFreshListAst();
    fixture.makeAstStale();
    fixture.pressReturn();
    QCOMPARE(fixture.text(), QStringLiteral("```\n3) codex\n\n```"));
  }
  {
    Fixture fixture(QStringLiteral("3) a"), 0);
    fixture.pressReturn();
    QTest::keyClicks(fixture.edit(), QStringLiteral("b"));
    fixture.pressReturn();
    QTest::keyClicks(fixture.edit(), QStringLiteral("c"));
    fixture.pressReturn();
    QCOMPARE(fixture.text(), QStringLiteral("3) a\n4) b\n5) c\n6) "));
  }
  {
    Fixture fixture(QStringLiteral("3. a"), 0);
    fixture.waitForFreshListAst();
    replaceTableSource(*fixture.editor(), 0, 0, 3, QString());
    fixture.moveTo(0);
    fixture.pressReturn();
    QCOMPARE(fixture.text(), QStringLiteral("a\n"));
  }
  {
    Fixture fixture(QStringLiteral("- a\n  continuation"), 1);
    fixture.waitForFreshListAst();
    fixture.makeAstStale();
    fixture.pressReturn();
    QCOMPARE(fixture.text(), QStringLiteral("- a\n  continuationx\n  "));
  }
  for (bool fresh : {false, true}) {
    for (const auto &number : {QStringLiteral("999999999"), QStringLiteral("1000000000")}) {
      Fixture fixture(number + QStringLiteral(". a"), 0);
      if (fresh) {
        fixture.waitForFreshListAst();
      }
      fixture.pressReturn();
      QCOMPARE(fixture.text(), number + QStringLiteral(". a\n"));
    }
  }
  {
    Fixture fixture(QStringLiteral("- - -\n\n3) a"), 0);
    fixture.waitForFreshListAst();
    fixture.pressReturn(); // A fresh structural veto must be one-Return only.
    fixture.moveTo(3);
    fixture.pressCtrlReturn();
    QCOMPARE(fixture.text(), QStringLiteral("- - -\n\n\n3) a"));
    fixture.pressReturn();
    QCOMPARE(fixture.text(), QStringLiteral("- - -\n\n\n3) a\n4) "));
  }
  {
    Fixture fixture(QStringLiteral("3) a"), 0);
    fixture.waitForFreshListAst();
    fixture.pressShiftReturn();
    QCOMPARE(fixture.text(), QStringLiteral("3) a  \n"));
    fixture.moveTo(0);
    QTest::keyClick(fixture.edit(), Qt::Key_Return, Qt::KeypadModifier);
    QCOMPARE(fixture.text(), QStringLiteral("3) a  \n4) \n"));
  }
}

void TestMarkdownEditor::testFoldedTailNavigation_data() {
  QTest::addColumn<QString>("source");
  QTest::addColumn<QString>("operation");
  const QString heading = QStringLiteral("Introduction\n\n# Tail\nhidden");
  const QString fence = QStringLiteral("Introduction\n\n```text\nhidden\n```");
  QTest::newRow("right") << heading << QStringLiteral("right");
  QTest::newRow("down") << heading << QStringLiteral("down");
  QTest::newRow("click-below") << heading << QStringLiteral("click");
  QTest::newRow("empty-tail") << heading + QLatin1Char('\n') << QStringLiteral("right");
  QTest::newRow("nested-tail") << QStringLiteral("Introduction\n\n# Tail\n## Nested\nhidden")
                               << QStringLiteral("down");
  QTest::newRow("fence-tail") << fence << QStringLiteral("click");
  QTest::newRow("shift-right") << heading << QStringLiteral("shift-right");
  QTest::newRow("extend-selection") << heading << QStringLiteral("shift-down");
  QTest::newRow("right-following") << fence + QStringLiteral("\nafter") << QStringLiteral("right");
  QTest::newRow("down-following") << fence + QStringLiteral("\nafter") << QStringLiteral("down");
  QTest::newRow("click-following") << fence + QStringLiteral("\nafter") << QStringLiteral("click");
  QTest::newRow("shift-left-following")
      << fence + QStringLiteral("\nafter") << QStringLiteral("shift-left");
  QTest::newRow("click-above") << heading << QStringLiteral("above");
}

void TestMarkdownEditor::testFoldedTailNavigation() {
  QFETCH(QString, source);
  QFETCH(QString, operation);
  auto config = makeConfig();
  config->m_inplacePreviewSources = MarkdownEditorConfig::NoInplacePreview;
  Fixture fixture(source, 2, -1, config);
  auto editor = fixture.editor();
  auto edit = fixture.edit();
  auto doc = editor->document();
  editor->setSpellCheckEnabled(false);
  editor->resize(900, 480);
  editor->show();
  QVERIFY(QTest::qWaitForWindowExposed(editor));
  QApplication::setActiveWindow(editor);
  edit->setFocus();
  fixture.waitForFreshListAst();
  if (source.contains(QStringLiteral("## Nested"))) {
    fixture.moveTo(3);
    QVERIFY(editor->foldAtCursor());
    fixture.moveTo(2);
  }
  QVERIFY(editor->foldAtCursor());
  QVERIFY(!doc->findBlockByNumber(3).isVisible());
  const int headerEnd = fixture.blockEnd(2);
  const bool following = doc->lastBlock().isVisible();
  const bool extend = operation == QLatin1String("shift-down");
  const bool shift = operation.startsWith(QLatin1String("shift-"));
  const bool left = operation == QLatin1String("shift-left");
  const int start = left ? doc->lastBlock().position() : headerEnd;
  const int anchor = extend ? 0 : start;
  QTextCursor cursor(doc);
  cursor.setPosition(anchor);
  cursor.setPosition(start, shift ? QTextCursor::KeepAnchor : QTextCursor::MoveAnchor);
  edit->setTextCursor(cursor);
  int expected = headerEnd;
  if (operation == QLatin1String("click")) {
    QVERIFY(doc->documentLayout()->documentSize().height() < edit->viewport()->height() - 10);
    QTest::mouseClick(edit->viewport(), Qt::LeftButton, Qt::NoModifier,
                      QPoint(10, edit->viewport()->height() - 10));
    if (following) {
      expected = fixture.blockEnd(doc->blockCount() - 1);
    }
  } else if (operation == QLatin1String("above")) {
    QTest::mouseClick(edit->viewport(), Qt::LeftButton, Qt::NoModifier, QPoint(1, 1));
    expected = 0;
  } else {
    const bool right = operation.endsWith(QLatin1String("right"));
    const auto key = left ? Qt::Key_Left : right ? Qt::Key_Right : Qt::Key_Down;
    QTest::keyClick(edit, key, shift ? Qt::ShiftModifier : Qt::NoModifier);
    if (following && !left) {
      expected = right ? doc->lastBlock().position() : fixture.blockEnd(doc->blockCount() - 1);
    }
  }
  QCOMPARE(edit->textCursor().position(), expected);
  QCOMPARE(edit->textCursor().anchor(), shift ? anchor : expected);
  QVERIFY(edit->textCursor().block().isVisible());
  QCOMPARE(doc->toPlainText(), source);
  const int lastHidden = doc->blockCount() - (following ? 2 : 1);
  for (int block = 3; block <= lastHidden; ++block) {
    QVERIFY(!doc->findBlockByNumber(block).isVisible());
  }
}

void TestMarkdownEditor::testFoldHeaderInsertion_data() {
  QTest::addColumn<bool>("markdown");
  QTest::addColumn<QString>("source");
  QTest::addColumn<int>("last");
  QTest::addColumn<int>("action");
  struct Case {
    const char *name;
    bool markdown;
    QString source;
    int last;
  };
  const Case cases[] = {
      {"syntax", false,
       QStringLiteral("  void f() {\n    if (true) {\n      work();\n    }\n  }\n"
                      "void tail() {\n  work();\n}"),
       4},
      {"heading", true, QStringLiteral("# Heading\nbody\n## Nested\ninner\n# Tail\nmore"), 3},
      {"heading-eof", true, QStringLiteral("# Heading\nbody"), 1},
      {"heading-empty-eof", true, QStringLiteral("# Heading\nbody\n"), 2},
      {"heading-empty-tail", true, QStringLiteral("# Heading\nbody\n\n# Tail\nmore"), 2},
      {"fence", true, QStringLiteral("```text\nbody\n```\ntail"), 2},
      {"quote", true, QStringLiteral("> outer\n> body\n\ntail"), 1},
      {"list", true, QStringLiteral("- ```text\n  body\n  ```\n\ntail"), 2},
  };
  for (const auto &item : cases) {
    for (int action = 0; action < 5; ++action) {
      QTest::newRow(qPrintable(QStringLiteral("%1-%2").arg(item.name).arg(action)))
          << item.markdown << item.source << item.last << action;
    }
  }
}

void TestMarkdownEditor::testFoldHeaderInsertion() {
  QFETCH(bool, markdown);
  QFETCH(QString, source);
  QFETCH(int, last);
  QFETCH(int, action);
  auto config = QSharedPointer<TextEditorConfig>::create();
  config->m_inputMode = action >= 3   ? InputMode::ViMode
                        : action == 2 ? InputMode::VscodeMode
                                      : InputMode::NormalMode;
  auto params = QSharedPointer<TextEditorParameters>::create();
  std::unique_ptr<VTextEditor> editor;
  VMarkdownEditor *mdEditor = nullptr;
  if (markdown) {
    auto mdConfig = QSharedPointer<MarkdownEditorConfig>::create(config);
    mdConfig->m_inplacePreviewSources = MarkdownEditorConfig::NoInplacePreview;
    mdEditor = new VMarkdownEditor(mdConfig, params);
    editor.reset(mdEditor);
  } else {
    editor.reset(new VTextEditor(config, params));
    editor->setSyntax(QStringLiteral("C++"));
  }
  editor->setText(source);
  auto doc = editor->document();
  auto edit = editor->getTextEdit();
  auto settle = [&]() {
    if (mdEditor) {
      QSignalSpy publication(mdEditor->getHighlighter(),
                             &MarkdownHighlighter::foldingRegionsUpdated);
      mdEditor->getHighlighter()->updateHighlight();
      QTRY_VERIFY_WITH_TIMEOUT(!publication.isEmpty(), 5000);
    }
  };
  settle();
  auto moveTo = [&](int block, bool end) {
    QTextCursor cursor(doc->findBlockByNumber(block));
    if (end) {
      cursor.movePosition(QTextCursor::EndOfBlock);
    }
    edit->setTextCursor(cursor);
  };
  const int following = last + 1;
  const bool foldFollowing =
      following + 1 < doc->blockCount() && (source.contains(QStringLiteral("# Tail")) || !markdown);
  if (foldFollowing) {
    moveTo(following, true);
    QVERIFY(editor->foldAtCursor());
    QVERIFY(!doc->findBlockByNumber(following + 1).isVisible());
  }
  moveTo(0, action != 4); // Vi o also works away from EOL.
  QVERIFY(editor->foldAtCursor());
  for (int block = 1; block <= last; ++block) {
    QVERIFY2(!doc->findBlockByNumber(block).isVisible(), qPrintable(QString::number(block)));
  }
  doc->clearUndoRedoStacks();
  if (action == 3) {
    QTest::keyClicks(edit, QStringLiteral("A"));
  }
  if (action == 4) {
    QTest::keyClicks(edit, QStringLiteral("o"));
  } else {
    QTest::keyClick(edit, action == 1 ? Qt::Key_Enter : Qt::Key_Return,
                    action == 1 ? Qt::KeypadModifier : Qt::NoModifier);
  }
  auto lines = source.split(QLatin1Char('\n'));
  const QString indentation = markdown ? QString() : QStringLiteral("  ");
  lines.insert(following, indentation);
  const QString expected = lines.join(QLatin1Char('\n'));
  QCOMPARE(doc->toPlainText(), expected);
  QCOMPARE(edit->textCursor().blockNumber(), following);
  QCOMPARE(edit->textCursor().positionInBlock(), indentation.size());
  QVERIFY(edit->textCursor().block().isVisible());
  settle();
  QCOMPARE(edit->textCursor().blockNumber(), following);
  QVERIFY(edit->textCursor().block().isVisible());
  for (int block = 1; block <= last; ++block) {
    QVERIFY(!doc->findBlockByNumber(block).isVisible());
  }
  if (foldFollowing) {
    QVERIFY(!doc->findBlockByNumber(following + 2).isVisible());
  }
  if (action >= 3) {
    QTest::keyClick(edit, Qt::Key_Escape);
    QTest::keyClicks(edit, QStringLiteral("u"));
  } else {
    edit->undo();
  }
  QCOMPARE(doc->toPlainText(), source);
  settle();
  QVERIFY(!doc->findBlockByNumber(last).isVisible());
  if (action >= 3) {
    QTest::keyClick(edit, Qt::Key_R, Qt::ControlModifier);
  } else {
    edit->redo();
  }
  QCOMPARE(doc->toPlainText(), expected);
  settle();
  QVERIFY(!doc->findBlockByNumber(last).isVisible());
  QVERIFY(doc->findBlockByNumber(following).isVisible());
  // Repeated publication and typing must not absorb the inserted line into a heading.
  moveTo(following, true);
  if (action >= 3) {
    QTest::keyClicks(edit, QStringLiteral("A"));
  }
  QTest::keyClicks(edit, QStringLiteral("new"));
  lines[following] += QStringLiteral("new");
  QCOMPARE(doc->toPlainText(), lines.join(QLatin1Char('\n')));
  settle();
  QCOMPARE(edit->textCursor().blockNumber(), following);
  QVERIFY(edit->textCursor().block().isVisible());
  if (source.startsWith(QLatin1Char('#'))) {
    QVERIFY(!doc->findBlockByNumber(last).isVisible());
  }
}

void TestMarkdownEditor::testFoldHeaderInsertionGuards_data() {
  QTest::addColumn<QString>("operation");
  for (const char *operation :
       {"middle", "selection", "readonly", "expanded", "disabled", "above", "shift", "control"}) {
    QTest::newRow(operation) << QString::fromLatin1(operation);
  }
}

void TestMarkdownEditor::testFoldHeaderInsertionGuards() {
  QFETCH(QString, operation);
  const QString source = QStringLiteral("# Heading\nbody\n# Tail");
  auto config = makeConfig();
  if (operation == QLatin1String("above")) {
    config->m_textEditorConfig->m_inputMode = InputMode::ViMode;
  }
  Fixture fixture(source, 0, -1, config);
  fixture.waitForFreshListAst();
  QVERIFY(fixture.editor()->foldAtCursor());
  QVERIFY(!fixture.editor()->document()->findBlockByNumber(1).isVisible());
  QString expected = source;
  if (operation == QLatin1String("middle")) {
    fixture.select(0, 5, 0, 5);
    expected = QStringLiteral("# Hea\nding\nbody\n# Tail");
  } else if (operation == QLatin1String("selection")) {
    fixture.select(0, 2, 0, 9);
    expected = QStringLiteral("# \n\nbody\n# Tail");
  } else if (operation == QLatin1String("readonly")) {
    fixture.editor()->setReadOnly(true);
  } else if (operation == QLatin1String("expanded")) {
    QVERIFY(fixture.editor()->unfoldAtCursor());
    expected = QStringLiteral("# Heading\n\nbody\n# Tail");
  } else if (operation == QLatin1String("disabled")) {
    config->m_textEditorConfig->m_textFoldingEnabled = false;
    fixture.editor()->setConfig(config);
    expected = QStringLiteral("# Heading\n\nbody\n# Tail");
  } else if (operation == QLatin1String("above")) {
    QTest::keyClicks(fixture.edit(), QStringLiteral("O"));
    QCOMPARE(fixture.text(), QLatin1Char('\n') + source);
    QCOMPARE(fixture.edit()->textCursor().blockNumber(), 0);
    return;
  } else if (operation == QLatin1String("shift")) {
    fixture.pressShiftReturn();
    QCOMPARE(fixture.text(), QStringLiteral("# Heading  \n\nbody\n# Tail"));
    return;
  } else if (operation == QLatin1String("control")) {
    fixture.pressCtrlReturn();
    QCOMPARE(fixture.text(), source);
    return;
  }
  fixture.pressReturn();
  QCOMPARE(fixture.text(), expected);
}

void TestMarkdownEditor::testViListOpenLines() {
  struct MarkerCase {
    QString m_source;
    QString m_above;
    QString m_below;
  };
  const MarkerCase cases[] = {
      {QStringLiteral("- alpha"), QStringLiteral("- "), QStringLiteral("- ")},
      {QStringLiteral("3. alpha"), QStringLiteral("3. "), QStringLiteral("4. ")},
      {QStringLiteral("7) alpha"), QStringLiteral("7) "), QStringLiteral("8) ")},
      {QStringLiteral("> - [x] alpha"), QStringLiteral("> - [ ] "), QStringLiteral("> - [ ] ")},
      {QStringLiteral("- [x] "), QStringLiteral("- [ ] "), QStringLiteral("- [ ] ")},
      {QStringLiteral("9. "), QStringLiteral("9. "), QStringLiteral("10. ")},
  };
  for (bool fresh : {false, true}) {
    for (bool above : {false, true}) {
      for (const auto &item : cases) {
        Fixture fixture(item.m_source, 0, item.m_source.size() / 2, makeViListSourceConfig());
        if (fresh) {
          fixture.waitForFreshListAst();
        }
        QTest::keyClicks(fixture.edit(), above ? QStringLiteral("O") : QStringLiteral("o"));
        const auto prefix = above ? item.m_above : item.m_below;
        QCOMPARE(fixture.text(), above ? prefix + QLatin1Char('\n') + item.m_source
                                       : item.m_source + QLatin1Char('\n') + prefix);
        QCOMPARE(fixture.edit()->textCursor().blockNumber(), above ? 0 : 1);
        QCOMPARE(fixture.edit()->textCursor().positionInBlock(), prefix.size());
      }
    }

    // The preceding block belongs to a different list. O must classify 1), not '-'.
    Fixture fixture(QStringLiteral("- previous\n1) alpha"), 1, 5, makeViListSourceConfig());
    if (fresh) {
      fixture.waitForFreshListAst();
    }
    QTest::keyClicks(fixture.edit(), QStringLiteral("O"));
    QCOMPARE(fixture.text(), QStringLiteral("- previous\n1) \n1) alpha"));
    QCOMPARE(fixture.edit()->textCursor().blockNumber(), 1);
    QCOMPARE(fixture.edit()->textCursor().positionInBlock(), 3);
  }
}

void TestMarkdownEditor::testViListOpenContext() {
  struct ContextCase {
    QString m_source;
    int m_block;
    QString m_cold;
    QString m_fresh;
  };
  const ContextCase cases[] = {
      // Even O on block zero uses the deepest same-line item when fresh.
      {QStringLiteral("- - alpha"), 0, QStringLiteral("- "), QStringLiteral("  - ")},
      {QStringLiteral("- parent\n  continuation"), 1, QStringLiteral("  "), QStringLiteral("- ")},
      {QStringLiteral("- parent\n\n  - child\n    continuation"), 3, QStringLiteral("    "),
       QStringLiteral("  - ")},
      {QStringLiteral("> - parent\ncontinuation"), 1, QString(), QStringLiteral("> - ")},
  };
  for (bool fresh : {false, true}) {
    for (bool above : {false, true}) {
      for (const auto &item : cases) {
        Fixture fixture(item.m_source, item.m_block, 4, makeViListSourceConfig());
        if (fresh) {
          fixture.waitForFreshListAst();
        }
        QTest::keyClicks(fixture.edit(), above ? QStringLiteral("O") : QStringLiteral("o"));
        const auto prefix = fresh ? item.m_fresh : item.m_cold;
        const int insertedBlock = item.m_block + (above ? 0 : 1);
        auto expected = item.m_source.split(QLatin1Char('\n'));
        expected.insert(insertedBlock, prefix);
        QCOMPARE(fixture.text(), expected.join(QLatin1Char('\n')));
        QCOMPARE(fixture.edit()->textCursor().blockNumber(), insertedBlock);
        QCOMPARE(fixture.edit()->textCursor().positionInBlock(), prefix.size());
      }

      // The blank separator makes 3) a nested list, not a lazy parent paragraph.
      const QString source = QStringLiteral("- parent\n\n  3) alpha\n  9) sibling\n- tail");
      Fixture nested(source, 2, 6, makeViListSourceConfig());
      if (fresh) {
        nested.waitForFreshListAst();
      }
      QTest::keyClicks(nested.edit(), above ? QStringLiteral("O") : QStringLiteral("o"));
      auto expected = source.split(QLatin1Char('\n'));
      expected.insert(above ? 2 : 3, above ? QStringLiteral("  3) ") : QStringLiteral("  4) "));
      QCOMPARE(nested.text(), expected.join(QLatin1Char('\n')));
      QCOMPARE(nested.edit()->textCursor().blockNumber(), above ? 2 : 3);
      QCOMPARE(nested.edit()->textCursor().positionInBlock(), 5);
    }
  }

  struct CodeCase {
    QString m_source;
    int m_block;
    QString m_indent;
  };
  const CodeCase code[] = {
      {QStringLiteral("```\n- code\n```"), 1, QString()},
      {QStringLiteral("    - code"), 0, QStringLiteral("    ")},
      {QStringLiteral("- parent\n\n      3) code"), 2, QStringLiteral("      ")},
  };
  for (bool above : {false, true}) {
    for (const auto &item : code) {
      Fixture fixture(item.m_source, item.m_block, 4, makeViListSourceConfig());
      fixture.waitForFreshListAst();
      QTest::keyClicks(fixture.edit(), above ? QStringLiteral("O") : QStringLiteral("o"));
      const int insertedBlock = item.m_block + (above ? 0 : 1);
      auto expected = item.m_source.split(QLatin1Char('\n'));
      expected.insert(insertedBlock, item.m_indent);
      QCOMPARE(fixture.text(), expected.join(QLatin1Char('\n')));
      QCOMPARE(fixture.edit()->textCursor().blockNumber(), insertedBlock);
      QCOMPARE(fixture.edit()->textCursor().positionInBlock(), item.m_indent.size());
    }
  }
}

void TestMarkdownEditor::testViListOpenNumbering() {
  const QString untouched = QStringLiteral("\n\nseparate\n\n7. keep\n3. odd");
  const QString source = QStringLiteral("5. alpha\n9. beta\n2. gamma") + untouched;
  for (bool enabled : {false, true}) {
    for (bool above : {false, true}) {
      Fixture fixture(source, 1, 5, makeViListSourceConfig(enabled));
      fixture.waitForFreshListAst();
      QTest::keyClicks(fixture.edit(), above ? QStringLiteral("O") : QStringLiteral("o"));
      const auto prefix =
          QString::number(enabled ? (above ? 6 : 7) : (above ? 9 : 10)) + QStringLiteral(". ");
      const int insertedBlock = above ? 1 : 2;
      auto lines = source.split(QLatin1Char('\n'));
      lines.insert(insertedBlock, prefix);
      QCOMPARE(fixture.text(), lines.join(QLatin1Char('\n')));
      QCOMPARE(fixture.edit()->textCursor().blockNumber(), insertedBlock);
      QCOMPARE(fixture.edit()->textCursor().positionInBlock(), prefix.size());
      QTest::keyClicks(fixture.edit(), QStringLiteral("new"));
      QTest::keyClick(fixture.edit(), Qt::Key_Escape);
      lines[insertedBlock] += QStringLiteral("new");
      QString expected = lines.join(QLatin1Char('\n'));
      QCOMPARE(fixture.text(), expected);
      if (enabled) {
        expected = (above ? QStringLiteral("5. alpha\n6. new\n7. beta\n8. gamma")
                          : QStringLiteral("5. alpha\n6. beta\n7. new\n8. gamma")) +
                   untouched;
        QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), expected, 5000);
      } else {
        QTest::qWait(800); // Disabled numbering must leave every authored sibling alone.
        QCOMPARE(fixture.text(), expected);
      }
      QTest::keyClick(fixture.edit(), Qt::Key_U);
      QCOMPARE(fixture.text(), source);
      QTest::keyClick(fixture.edit(), Qt::Key_R, Qt::ControlModifier);
      QCOMPARE(fixture.text(), expected);
    }
  }

  Fixture first(QStringLiteral("7) alpha\n3) beta"), 0, 5, makeViListSourceConfig(true));
  first.waitForFreshListAst();
  QTest::keyClicks(first.edit(), QStringLiteral("O"));
  QCOMPARE(first.text(), QStringLiteral("7) \n7) alpha\n3) beta"));
  QCOMPARE(first.edit()->textCursor().position(), 3);
  QTest::keyClicks(first.edit(), QStringLiteral("new"));
  QTest::keyClick(first.edit(), Qt::Key_Escape);
  QTRY_COMPARE_WITH_TIMEOUT(first.text(), QStringLiteral("7) new\n8) alpha\n9) beta"), 5000);
}

void TestMarkdownEditor::testViListOpenUndoAndReplay() {
  const QString origin = QStringLiteral("- [x] alpha\n");
  const QString tail = QStringLiteral("- [ ] tail");
  const QString source = origin + tail;
  const QString inserted = QStringLiteral("- [ ] new\n");
  for (bool above : {false, true}) {
    for (int count : {1, 3}) {
      Fixture fixture(source, 0, 8, makeViListSourceConfig());
      fixture.waitForFreshListAst();
      if (count > 1) {
        QTest::keyClicks(fixture.edit(), QString::number(count));
      }
      QTest::keyClicks(fixture.edit(), above ? QStringLiteral("O") : QStringLiteral("o"));
      QTest::keyClicks(fixture.edit(), QStringLiteral("new"));
      QTest::keyClick(fixture.edit(), Qt::Key_Escape);
      const auto expected =
          above ? inserted.repeated(count) + source : origin + inserted.repeated(count) + tail;
      QCOMPARE(fixture.text(), expected);
      QTest::keyClick(fixture.edit(), Qt::Key_U);
      QCOMPARE(fixture.text(), source);
      QTest::keyClick(fixture.edit(), Qt::Key_R, Qt::ControlModifier);
      QCOMPARE(fixture.text(), expected);

      // Repeats must capture only "new", not the generated unchecked task prefix.
      fixture.moveTo(above ? count - 1 : count);
      QTest::keyClick(fixture.edit(), Qt::Key_Period);
      QCOMPARE(fixture.text(), above ? inserted.repeated(count * 2) + source
                                     : origin + inserted.repeated(count * 2) + tail);
      QTest::keyClick(fixture.edit(), Qt::Key_U);
      QCOMPARE(fixture.text(), expected);
    }
  }
  // A cold provisional 10. shrinks to 3. while insert mode is still active.
  // The repeat start must follow that rewrite without capturing marker bytes.
  Fixture numbered(QStringLiteral("1. alpha\n9. beta\n10. gamma"), 1, 7,
                   makeViListSourceConfig(true));
  numbered.waitForFreshListAst();
  numbered.makeAstStale();
  QTest::keyClicks(numbered.edit(), QStringLiteral("3onew"));
  QCOMPARE(numbered.blockText(2), QStringLiteral("10. new"));
  QTRY_COMPARE_WITH_TIMEOUT(numbered.text(), QStringLiteral("1. alpha\n2. betax\n3. new\n4. gamma"),
                            5000);
  QTest::keyClick(numbered.edit(), Qt::Key_Escape);
  QTRY_COMPARE_WITH_TIMEOUT(numbered.text(),
                            QStringLiteral("1. alpha\n2. betax\n3. new\n4. new\n5. new\n6. gamma"),
                            5000);
}

void TestMarkdownEditor::testViAltGrMouseSelection() {
  Fixture fixture(QStringLiteral("word e\u0301"), 0, 0, makeViListSourceConfig());
  QVERIFY(!renderConcealEditor(fixture).isNull());
  auto *edit = fixture.edit();
  QKeyEvent altGr(QEvent::KeyPress, Qt::Key_AltGr, Qt::GroupSwitchModifier);
  QApplication::sendEvent(edit, &altGr);

  // Clicking past the line must put the block caret on the whole final grapheme.
  auto cursor = edit->textCursor();
  cursor.movePosition(QTextCursor::End);
  QTest::mouseClick(edit->viewport(), Qt::LeftButton, Qt::NoModifier,
                    edit->cursorRect(cursor).center() + QPoint(16, 0));
  QCOMPARE(edit->textCursor().position(), 5);

  // AltGr must not leave Vi thinking that this mouse selection is a key event.
  cursor.setPosition(2);
  QTest::mouseDClick(edit->viewport(), Qt::LeftButton, Qt::NoModifier,
                     edit->cursorRect(cursor).center());
  QCOMPARE(edit->selectedText(), QStringLiteral("word"));
  QTest::keyClick(edit, Qt::Key_D);
  QCOMPARE(fixture.text(), QStringLiteral(" e\u0301"));
}

void TestMarkdownEditor::testViRecursiveMacroRecovery() {
  Fixture fixture(QStringLiteral("abcdefgh"), 0, 0, makeViListSourceConfig());
  auto *edit = fixture.edit();
  auto *vi = dynamic_cast<KateViI::KateViInputMode *>(edit->getInputMode().data());
  QVERIFY(vi);
  QScopedValueRollback<KateVi::Macros> restore(*vi->globalState()->macros());

  // The register is empty while recording. Replaying it branches recursively;
  // no enclosing frame may run the trailing deletion after the depth limit.
  QTest::keyClicks(edit, QStringLiteral("qa2@axq"));
  QCOMPARE(fixture.text(), QStringLiteral("bcdefgh"));
  edit->document()->clearUndoRedoStacks();
  QTest::keyClicks(edit, QStringLiteral("@a"));
  QCOMPARE(fixture.text(), QStringLiteral("bcdefgh"));
  QVERIFY(!edit->document()->isUndoAvailable());

  // A fresh recording, counted replay, undo, @@ and dot all still work.
  QTest::keyClicks(edit, QStringLiteral("qbxq2@b"));
  QCOMPARE(fixture.text(), QStringLiteral("efgh"));
  QTest::keyClick(edit, Qt::Key_U);
  QCOMPARE(fixture.text(), QStringLiteral("cdefgh"));
  QTest::keyClicks(edit, QStringLiteral("0@@."));
  QCOMPARE(fixture.text(), QStringLiteral("efgh"));
}

void TestMarkdownEditor::testViCountedMacroBudget() {
  Fixture fixture(QStringLiteral("abcdefgh"), 0, 0, makeViListSourceConfig());
  auto *edit = fixture.edit();
  auto *vi = dynamic_cast<KateViI::KateViInputMode *>(edit->getInputMode().data());
  QVERIFY(vi);
  QScopedValueRollback<KateVi::Macros> restore(*vi->globalState()->macros());

  // b invokes an empty a while it is recorded. Redefine a with 40 keys so
  // both counts separately fit the budget but the first nested replay cannot.
  QTest::keyClicks(edit, QStringLiteral("qaqqb100@axq"));
  QCOMPARE(fixture.text(), QStringLiteral("bcdefgh"));
  QTest::keyClicks(edit,
                   QStringLiteral("qax") + QString(39, QLatin1Char('l')) + QStringLiteral("q0"));
  QCOMPARE(fixture.text(), QStringLiteral("cdefgh"));
  edit->document()->clearUndoRedoStacks();
  QTest::keyClicks(edit, QStringLiteral("50@b"));
  QCOMPARE(fixture.text(), QStringLiteral("cdefgh"));
  QVERIFY(!edit->document()->isUndoAvailable());
  QTest::keyClick(edit, Qt::Key_X);
  QCOMPARE(fixture.text(), QStringLiteral("defgh"));
}

void TestMarkdownEditor::testViRecursiveMappingRecovery() {
  Fixture fixture(QStringLiteral("abcdef"), 0, 0, makeViListSourceConfig());
  auto *edit = fixture.edit();
  auto *vi = dynamic_cast<KateViI::KateViInputMode *>(edit->getInputMode().data());
  QVERIFY(vi);
  using KateVi::Mappings;
  auto *mappings = vi->globalState()->mappings();
  QScopedValueRollback<Mappings> restore(*mappings);
  const auto mode = Mappings::NormalModeMapping;
  mappings->add(mode, QStringLiteral("z"), QStringLiteral("xdg"), Mappings::Recursive);
  mappings->add(mode, QStringLiteral("g"), QStringLiteral("g"), Mappings::Recursive);
  // An ambiguous prefix must not restart recursive expansion on a timer.
  mappings->add(mode, QStringLiteral("gg"), QStringLiteral("x"), Mappings::NonRecursive);
  QTest::keyClick(edit, Qt::Key_Z);
  QCOMPARE(fixture.text(), QStringLiteral("bcdef"));

  // The pending d, mapping prefix and edit block must all have unwound.
  QTest::keyClick(edit, Qt::Key_X);
  QCOMPARE(fixture.text(), QStringLiteral("cdef"));
  QTest::keyClick(edit, Qt::Key_U);
  QCOMPARE(fixture.text(), QStringLiteral("bcdef"));
  QTest::keyClick(edit, Qt::Key_U);
  QCOMPARE(fixture.text(), QStringLiteral("abcdef"));
  QTest::keyClicks(edit, QStringLiteral("0gg"));
  QCOMPARE(fixture.text(), QStringLiteral("bcdef"));
}

void TestMarkdownEditor::testViWordSearch_data() {
  QTest::addColumn<int>("origin");
  QTest::addColumn<QString>("keys");
  QTest::addColumn<int>("target");
  // cat scat catnap cat Cat cat
  // 0    5   9      16  20  24
  QTest::newRow("whole-forward") << 1 << QStringLiteral("*") << 16;
  QTest::newRow("whole-backward") << 17 << QStringLiteral("#") << 0;
  QTest::newRow("partial-forward") << 1 << QStringLiteral("g*") << 5;
  QTest::newRow("partial-backward") << 17 << QStringLiteral("g#") << 9;
  QTest::newRow("smart-case") << 1 << QStringLiteral("2*") << 20;
  QTest::newRow("count-wrap") << 17 << QStringLiteral("2#") << 24;
  QTest::newRow("large-count") << 0 << QStringLiteral("10001*") << 16;
  QTest::newRow("partial-count") << 17 << QStringLiteral("2g#") << 5;
  QTest::newRow("repeat-partial") << 0 << QStringLiteral("g*n") << 9;
  QTest::newRow("reverse-partial") << 17 << QStringLiteral("g#N") << 16;
  QTest::newRow("repeat-backward") << 17 << QStringLiteral("#n") << 24;
  QTest::newRow("counted-repeat") << 1 << QStringLiteral("*2n") << 24;
}

void TestMarkdownEditor::testViWordSearch() {
  QFETCH(int, origin);
  QFETCH(QString, keys);
  QFETCH(int, target);
  const auto source = QStringLiteral("cat scat catnap cat Cat cat");
  for (bool visual : {false, true}) {
    Fixture fixture(source, 0, origin, makeViListSourceConfig());
    auto *edit = fixture.edit();
    if (visual) {
      QTest::keyClick(edit, Qt::Key_V);
    }
    QTest::keyClicks(edit, keys);
    QCOMPARE(edit->textCursor().position(), target);
    QCOMPARE(edit->hasSelection(), visual);
    if (visual) {
      QCOMPARE(edit->getSelection().start(), qMin(origin, target));
      QCOMPARE(edit->getSelection().end(), qMax(origin, target) + 1);
    }
    QCOMPARE(fixture.text(), source);
    QVERIFY(!edit->document()->isUndoAvailable());
  }
}

void TestMarkdownEditor::testViWordSearchUnicodeAndFolds() {
  for (const auto &source :
       {QStringLiteral("猫 猫狗 A猫 猫_ 猫2 猫\u0301 \U0001f600 猫"),
        QStringLiteral("e\u0301_x7 e\u0301_x7z e\u0301_x7"), QStringLiteral("Cat cat CAT Cat")}) {
    Fixture fixture(source, 0, 0, makeViListSourceConfig());
    fixture.editor()->setReadOnly(true);
    QKeyEvent next(QEvent::KeyPress, Qt::Key_8, Qt::ShiftModifier, QStringLiteral("*"));
    QApplication::sendEvent(fixture.edit(), &next);
    QCOMPARE(fixture.edit()->textCursor().position(), source.lastIndexOf(QLatin1Char(' ')) + 1);
    QKeyEvent prev(QEvent::KeyPress, Qt::Key_3, Qt::ShiftModifier, QStringLiteral("#"));
    QApplication::sendEvent(fixture.edit(), &prev);
    QCOMPARE(fixture.edit()->textCursor().position(), 0);
  }

  const auto source = QStringLiteral("# cat\ninside cat\nmore\n# Next\nlast cat");
  Fixture fixture(source, 0, 3, makeViListSourceConfig());
  auto *editor = fixture.editor();
  QSignalSpy published(editor->getHighlighter(), &MarkdownHighlighter::foldingRegionsUpdated);
  editor->getHighlighter()->updateHighlight();
  QTRY_VERIFY_WITH_TIMEOUT(!published.isEmpty(), 5000);
  QVERIFY(editor->foldAtCursor());
  QVERIFY(!editor->document()->findBlockByNumber(1).isVisible());
  QTest::keyClicks(fixture.edit(), QStringLiteral("*"));
  QCOMPARE(editor->getCursorPosition(), qMakePair(1, 7));
  QVERIFY(editor->document()->findBlockByNumber(1).isVisible());
  QTest::keyClicks(fixture.edit(), QStringLiteral("n"));
  QCOMPARE(editor->getCursorPosition(), qMakePair(4, 5));
  QCOMPARE(fixture.text(), source);
}

void TestMarkdownEditor::testViWordSearchOperators() {
  const auto source = QStringLiteral("left cat tail\nxx cat end");
  for (bool backwards : {false, true}) {
    Fixture fixture(source, backwards ? 1 : 0, backwards ? 3 : 5, makeViListSourceConfig());
    QTest::keyClicks(fixture.edit(), backwards ? QStringLiteral("d#") : QStringLiteral("d*"));
    QCOMPARE(fixture.text(), QStringLiteral("left cat end"));
    QTest::keyClick(fixture.edit(), Qt::Key_U);
    QCOMPARE(fixture.text(), source);
  }
  Fixture counted(QStringLiteral("cat 1 cat 2 cat 3 cat 4 cat end"), 0, 0,
                  makeViListSourceConfig());
  QTest::keyClicks(counted.edit(), QStringLiteral("2d2*"));
  QCOMPARE(counted.text(), QStringLiteral("cat end"));

  Fixture partial(QStringLiteral("cat scat!"), 0, 0, makeViListSourceConfig());
  QTest::keyClicks(partial.edit(), QStringLiteral("dg*"));
  QCOMPARE(partial.text(), QStringLiteral("cat!"));

  // No word under the caret: no operator, no scan ahead, no stale keys in dot.
  Fixture empty(QStringLiteral(" cat cat"), 0, 0, makeViListSourceConfig());
  QTest::keyClicks(empty.edit(), QStringLiteral("d*"));
  QCOMPARE(empty.text(), QStringLiteral(" cat cat"));
  QCOMPARE(empty.edit()->textCursor().position(), 0);
  QTest::keyClicks(empty.edit(), QStringLiteral("x."));
  QCOMPARE(empty.text(), QStringLiteral("at cat"));
}

namespace {
// Give the real command bar a visible host so replay dispatches to the focused
// widget, just as it does when the status widget is embedded by the application.
class ViSearchFixture : public Fixture {
public:
  explicit ViSearchFixture(const QString &p_source)
      : Fixture(p_source, 0, 0, makeViListSourceConfig()),
        status(editor()->inputModeStatusWidget()) {
    if (status) {
      status->setParent(editor());
      status->resize(540, 32);
      status->show();
      prompt = status->findChild<QLineEdit *>();
    }
    editor()->resize(600, 300);
    editor()->show();
    editor()->activateWindow();
    edit()->setFocus();
  }

  ~ViSearchFixture() {
    if (status) {
      status->setParent(nullptr);
    }
  }

  QSharedPointer<QWidget> status;
  QLineEdit *prompt = nullptr;
};
} // namespace

void TestMarkdownEditor::testViSearchHistory() {
  ViSearchFixture fixture(QStringLiteral("x CAT cat cat Cat"));
  auto *edit = fixture.edit();
  auto *prompt = fixture.prompt;
  QVERIFY(prompt);
  QTRY_VERIFY(edit->hasFocus());
  auto *vi = dynamic_cast<KateViI::KateViInputMode *>(edit->getInputMode().data());
  QVERIFY(vi);
  auto *history = vi->globalState()->searchHistory();
  QScopedValueRollback<KateVi::History> restore(*history);
  history->clear();
  const auto sensitive = QStringLiteral("cat\\C");
  const auto insensitive = QStringLiteral("CAT\\c");
  QTest::keyClicks(edit, QStringLiteral("/"));
  QVERIFY(prompt->hasFocus());
  QTest::keyClicks(prompt, sensitive);
  QTest::keyClick(prompt, Qt::Key_Return);
  QCOMPARE(edit->textCursor().position(), 6);
  QTest::keyClicks(edit, QStringLiteral("n?"));
  QCOMPARE(edit->textCursor().position(), 10);
  QVERIFY(prompt->hasFocus());
  QTest::keyClicks(prompt, insensitive);
  QTest::keyClick(prompt, Qt::Key_Return);
  QCOMPARE(edit->textCursor().position(), 6);
  QTest::keyClicks(edit, QStringLiteral("n"));
  QCOMPARE(edit->textCursor().position(), 2);
  QTest::keyClicks(edit, QStringLiteral("/"));
  QTest::keyClicks(prompt, QStringLiteral("discard"));
  QTest::keyClick(prompt, Qt::Key_Escape);
  QCOMPARE(history->items(), (QStringList{sensitive, insensitive}));
  QTest::keyClicks(edit, QStringLiteral("/"));
  QTest::keyClick(prompt, Qt::Key_Up);
  QCOMPARE(prompt->text(), insensitive);
  QTest::keyClick(prompt, Qt::Key_Return);
  QCOMPARE(edit->textCursor().position(), 6);

  // A generated word pattern must remain a usable whole-word search in history.
  fixture.editor()->setText(QStringLiteral("cat scat cat"));
  fixture.select(0, 0, 0, 0);
  QTest::keyClicks(edit, QStringLiteral("*"));
  QCOMPARE(edit->textCursor().position(), 9);
  QTest::keyClicks(edit, QStringLiteral("0/"));
  QTest::keyClick(prompt, Qt::Key_Up);
  QVERIFY(prompt->text().contains(QStringLiteral("cat")));
  QTest::keyClick(prompt, Qt::Key_Return);
  QCOMPARE(edit->textCursor().position(), 9);
}

void TestMarkdownEditor::testViSearchReplay() {
  ViSearchFixture fixture(QStringLiteral("one cap two cap three cap four cap"));
  auto *edit = fixture.edit();
  QVERIFY(fixture.prompt);
  QTRY_VERIFY(edit->hasFocus());
  auto *vi = dynamic_cast<KateViI::KateViInputMode *>(edit->getInputMode().data());
  QVERIFY(vi);
  QScopedValueRollback<KateVi::Macros> restore(*vi->globalState()->macros());
  QTest::keyClicks(edit, QStringLiteral("qad/"));
  QVERIFY(fixture.prompt->hasFocus());
  QTest::keyClicks(fixture.prompt, QStringLiteral("cap"));
  QTest::keyClick(fixture.prompt, Qt::Key_Return);
  QVERIFY(edit->hasFocus());
  QTest::keyClicks(edit, QStringLiteral("q"));
  QCOMPARE(fixture.text(), QStringLiteral("cap two cap three cap four cap"));
  QTest::keyClicks(edit, QStringLiteral("@a"));
  QCOMPARE(fixture.text(), QStringLiteral("cap three cap four cap"));
  QVERIFY(edit->hasFocus());
  QTest::keyClicks(edit, QStringLiteral("."));
  QCOMPARE(fixture.text(), QStringLiteral("cap four cap"));
  QVERIFY(edit->hasFocus());
  QTest::keyClicks(edit, QStringLiteral("d*"));
  QCOMPARE(fixture.text(), QStringLiteral("cap"));
}

void TestMarkdownEditor::testViSearchVisualRestore() {
  ViSearchFixture fixture(QStringLiteral("cat rain cat"));
  auto *edit = fixture.edit();
  QVERIFY(fixture.prompt);
  QTRY_VERIFY(edit->hasFocus());
  QTest::keyClicks(edit, QStringLiteral("vl/"));
  QVERIFY(fixture.prompt->hasFocus());
  QCOMPARE(edit->selectedText(), QStringLiteral("ca"));
  QInputMethodEvent commit;
  commit.setCommitString(QStringLiteral("rain"));
  QApplication::sendEvent(fixture.prompt, &commit);
  QCOMPARE(edit->selectedText(), QStringLiteral("cat r"));
  fixture.status->hide();
  QTRY_COMPARE(edit->selectedText(), QStringLiteral("ca"));
  QCOMPARE(fixture.editor()->getEditorMode(), EditorMode::ViModeVisual);
  QTest::keyClick(edit, Qt::Key_D);
  QCOMPARE(fixture.text(), QStringLiteral("t rain cat"));
}

void TestMarkdownEditor::testViSearchLiteralArguments() {
  ViSearchFixture fixture(QStringLiteral("word/second end"));
  auto *edit = fixture.edit();
  QVERIFY(fixture.prompt);
  QTRY_VERIFY(edit->hasFocus());
  QTest::keyClicks(edit, QStringLiteral("f/"));
  QCOMPARE(edit->textCursor().position(), 4);
  QVERIFY(!fixture.prompt->isVisible());
  QTest::keyClicks(edit, QStringLiteral("r?"));
  QCOMPARE(fixture.text(), QStringLiteral("word?second end"));
  QVERIFY(!fixture.prompt->isVisible());
  QTest::keyClicks(edit, QStringLiteral("ldiw"));
  QCOMPARE(fixture.text(), QStringLiteral("word? end"));
}

void TestMarkdownEditor::testViSearchFindIndependence() {
  const auto source = QStringLiteral("cat red cat red cat");
  ViSearchFixture fixture(source);
  auto *edit = fixture.edit();
  QVERIFY(fixture.prompt);
  QTRY_VERIFY(edit->hasFocus());
  auto *count =
      fixture.status->findChild<QLabel *>(QStringLiteral("SearchCount.EmulatedCommandBar.KateVi"));
  QVERIFY(count);
  const auto findHighlights = [edit]() {
    int hits = 0;
    const auto selections = edit->extraSelections();
    for (const auto &selection : selections) {
      if (selection.cursor.selectedText() == QLatin1String("red")) {
        ++hits;
      }
    }
    return hits;
  };
  auto result = fixture.editor()->findText({QStringLiteral("red")}, FindFlag::None);
  QCOMPARE(result.m_totalMatches, 2);
  QCOMPARE(edit->textCursor().position(), 4);
  QTRY_VERIFY(findHighlights() >= 2);
  QTest::keyClicks(edit, QStringLiteral("/"));
  QTest::keyClicks(fixture.prompt, QStringLiteral("cat"));
  QTest::keyClick(fixture.prompt, Qt::Key_Return);
  QCOMPARE(edit->textCursor().position(), 8);
  QTRY_COMPARE(count->text(), QStringLiteral("[2/3]"));
  QVERIFY(findHighlights() >= 2);
  QTest::keyClicks(edit, QStringLiteral(":"));
  QTest::keyClicks(fixture.prompt, QStringLiteral("noh"));
  QTest::keyClick(fixture.prompt, Qt::Key_Return);
  QVERIFY(count->text().isEmpty());
  QVERIFY(findHighlights() >= 2);
  QTest::keyClicks(edit, QStringLiteral("n"));
  QCOMPARE(edit->textCursor().position(), 16);
  result = fixture.editor()->findText({QStringLiteral("red")}, FindFlag::None);
  QVERIFY(result.m_wrapped);
  QCOMPARE(edit->textCursor().position(), 4);
  fixture.editor()->clearSearchHighlight();
  QTRY_COMPARE(findHighlights(), 0);
  QTest::keyClicks(edit, QStringLiteral("n"));
  QCOMPARE(edit->textCursor().position(), 8);
  QCOMPARE(fixture.text(), source);
}

void TestMarkdownEditor::testViSubstituteBasicAndFlags() {
  ViSearchFixture fixture(QStringLiteral("foo bar foo\nFOO baz Foo\nfoo/bar foo/bar"));
  auto *edit = fixture.edit();
  auto *prompt = fixture.prompt;
  QVERIFY(prompt);
  QTRY_VERIFY(edit->hasFocus());
  auto *response = fixture.status->findChild<QLabel *>(
      QStringLiteral("CommandResponseMessage.EmulatedCommandBar.KateVi"));
  QVERIFY(response);

  const auto runEx = [edit, prompt](const QString &p_cmd) {
    QTest::keyClicks(edit, QStringLiteral(":"));
    QVERIFY(prompt->hasFocus());
    QTest::keyClicks(prompt, p_cmd);
    QTest::keyClick(prompt, Qt::Key_Return);
  };

  // First match only on current line (default range `.`).
  runEx(QStringLiteral("s/foo/qux/"));
  QCOMPARE(fixture.text(), QStringLiteral("qux bar foo\nFOO baz Foo\nfoo/bar foo/bar"));
  QCOMPARE(response->text(), QStringLiteral("1 substitutions on 1 lines"));

  // Optional trailing delimiter preserves trailing space in replacement.
  runEx(QStringLiteral("s/qux/ "));
  QCOMPARE(fixture.text(), QStringLiteral("  bar foo\nFOO baz Foo\nfoo/bar foo/bar"));
  // Cursor moves to first non-blank on modified line.
  QCOMPARE(edit->textCursor().blockNumber(), 0);
  QCOMPARE(edit->textCursor().positionInBlock(), 2);

  // Single-step undo and redo.
  QTest::keyClick(edit, Qt::Key_U);
  QCOMPARE(fixture.text(), QStringLiteral("qux bar foo\nFOO baz Foo\nfoo/bar foo/bar"));
  QTest::keyClick(edit, Qt::Key_U);
  QCOMPARE(fixture.text(), QStringLiteral("foo bar foo\nFOO baz Foo\nfoo/bar foo/bar"));
  QTest::keyClick(edit, Qt::Key_R, Qt::ControlModifier);
  QCOMPARE(fixture.text(), QStringLiteral("qux bar foo\nFOO baz Foo\nfoo/bar foo/bar"));
  QTest::keyClick(edit, Qt::Key_U);

  // Global replacement across all lines with `%` and SmartCase (all lowercase => case-insensitive).
  runEx(QStringLiteral("%s/foo/X/g"));
  QCOMPARE(fixture.text(), QStringLiteral("X bar X\nX baz X\nX/bar X/bar"));
  QCOMPARE(response->text(), QStringLiteral("6 substitutions on 3 lines"));
  // One undo reverts all lines atomically.
  QTest::keyClick(edit, Qt::Key_U);
  QCOMPARE(fixture.text(), QStringLiteral("foo bar foo\nFOO baz Foo\nfoo/bar foo/bar"));

  // SmartCase with uppercase is case-sensitive; `i` overrides to insensitive; last of i/I wins.
  runEx(QStringLiteral("%s/Foo/Y/g"));
  QCOMPARE(fixture.text(), QStringLiteral("foo bar foo\nFOO baz Y\nfoo/bar foo/bar"));
  QTest::keyClick(edit, Qt::Key_U);

  runEx(QStringLiteral("%s/Foo/Y/gi"));
  QCOMPARE(fixture.text(), QStringLiteral("Y bar Y\nY baz Y\nY/bar Y/bar"));
  QTest::keyClick(edit, Qt::Key_U);

  runEx(QStringLiteral("%s/foo/Y/gI"));
  QCOMPARE(fixture.text(), QStringLiteral("Y bar Y\nFOO baz Foo\nY/bar Y/bar"));
  QTest::keyClick(edit, Qt::Key_U);

  runEx(QStringLiteral("%s/foo/Y/giI"));
  QCOMPARE(fixture.text(), QStringLiteral("Y bar Y\nFOO baz Foo\nY/bar Y/bar"));
  QTest::keyClick(edit, Qt::Key_U);

  // \C and \c inside pattern.
  runEx(QStringLiteral("%s/foo\\C/Z/g"));
  QCOMPARE(fixture.text(), QStringLiteral("Z bar Z\nFOO baz Foo\nZ/bar Z/bar"));
  QTest::keyClick(edit, Qt::Key_U);

  // Alternate delimiter and escaped delimiter.
  fixture.select(2, 0, 2, 0);
  runEx(QStringLiteral("s#foo/bar#a\\#b#g"));
  QCOMPARE(fixture.text(), QStringLiteral("foo bar foo\nFOO baz Foo\na#b a#b"));
  QTest::keyClick(edit, Qt::Key_U);

  // `:substitute` full name + `n` count-only flag does not mutate or push undo.
  edit->document()->clearUndoRedoStacks();
  runEx(QStringLiteral("%substitute/foo/NOPE/gn"));
  QCOMPARE(fixture.text(), QStringLiteral("foo bar foo\nFOO baz Foo\nfoo/bar foo/bar"));
  QCOMPARE(response->text(), QStringLiteral("6 matches on 3 lines"));
  QVERIFY(!edit->document()->isUndoAvailable());

  // Empty pattern reuses last search pattern (which was just set to `foo`).
  runEx(QStringLiteral("1s//ONE/"));
  QCOMPARE(fixture.text(), QStringLiteral("ONE bar foo\nFOO baz Foo\nfoo/bar foo/bar"));
  QTest::keyClick(edit, Qt::Key_U);

  // Command-line keystrokes must not contaminate subsequent dot-repeat.
  fixture.select(0, 0, 0, 0);
  runEx(QStringLiteral("s/foo/abc/"));
  QCOMPARE(fixture.text(), QStringLiteral("abc bar foo\nFOO baz Foo\nfoo/bar foo/bar"));
  QTest::keyClicks(edit, QStringLiteral("x."));
  QCOMPARE(fixture.text(), QStringLiteral("c bar foo\nFOO baz Foo\nfoo/bar foo/bar"));
}

void TestMarkdownEditor::testViSubstituteRangesAndVisual() {
  ViSearchFixture fixture(QStringLiteral("cat 1\ncat 2\ncat 3\ncat 4\ncat 5"));
  auto *edit = fixture.edit();
  auto *prompt = fixture.prompt;
  QVERIFY(prompt);
  QTRY_VERIFY(edit->hasFocus());
  auto *response = fixture.status->findChild<QLabel *>(
      QStringLiteral("CommandResponseMessage.EmulatedCommandBar.KateVi"));
  QVERIFY(response);

  const auto runEx = [edit, prompt](const QString &p_cmd) {
    QTest::keyClicks(edit, QStringLiteral(":"));
    QVERIFY(prompt->hasFocus());
    QTest::keyClicks(prompt, p_cmd);
    QTest::keyClick(prompt, Qt::Key_Return);
  };

  // Explicit numeric range (and reversed numeric range swapped).
  runEx(QStringLiteral("2,4s/cat/dog/"));
  QCOMPARE(fixture.text(), QStringLiteral("cat 1\ndog 2\ndog 3\ndog 4\ncat 5"));
  QCOMPARE(edit->textCursor().blockNumber(), 3);
  QTest::keyClick(edit, Qt::Key_U);

  runEx(QStringLiteral("4,2s/cat/dog/"));
  QCOMPARE(fixture.text(), QStringLiteral("cat 1\ndog 2\ndog 3\ndog 4\ncat 5"));
  QTest::keyClick(edit, Qt::Key_U);

  // Relative range via counted `:` (`2:` prefills `.,.+1`).
  fixture.select(1, 0, 1, 0);
  QTest::keyClicks(edit, QStringLiteral("2:"));
  QVERIFY(prompt->hasFocus());
  QCOMPARE(prompt->text(), QStringLiteral(".,.+1"));
  QTest::keyClicks(prompt, QStringLiteral("s/cat/fox/"));
  QTest::keyClick(prompt, Qt::Key_Return);
  QCOMPARE(fixture.text(), QStringLiteral("cat 1\nfox 2\nfox 3\ncat 4\ncat 5"));
  QTest::keyClick(edit, Qt::Key_U);

  // User marks `'a,'b`.
  fixture.select(1, 0, 1, 0);
  QTest::keyClicks(edit, QStringLiteral("ma"));
  fixture.select(3, 0, 3, 0);
  QTest::keyClicks(edit, QStringLiteral("mb"));
  runEx(QStringLiteral("'a,'bs/cat/owl/"));
  QCOMPARE(fixture.text(), QStringLiteral("cat 1\nowl 2\nowl 3\nowl 4\ncat 5"));
  QTest::keyClick(edit, Qt::Key_U);

  // Visual line selection `:'<,'>s/.../.../` exits Visual mode to Normal mode and keeps cursor.
  fixture.select(1, 0, 1, 0);
  QTest::keyClicks(edit, QStringLiteral("Vj:"));
  QVERIFY(prompt->hasFocus());
  QCOMPARE(prompt->text(), QStringLiteral("'<,'>"));
  QTest::keyClicks(prompt, QStringLiteral("s/cat/bee/"));
  QTest::keyClick(prompt, Qt::Key_Return);
  QCOMPARE(fixture.text(), QStringLiteral("cat 1\nbee 2\nbee 3\ncat 4\ncat 5"));
  QCOMPARE(fixture.editor()->getEditorMode(), EditorMode::ViModeNormal);
  QVERIFY(!edit->textCursor().hasSelection());
  QCOMPARE(edit->textCursor().blockNumber(), 2);
  QTest::keyClick(edit, Qt::Key_U);

  // Reversed Visual selection (`Vk:`) and cancelled Visual `:` exit cleanly.
  fixture.select(3, 0, 3, 0);
  QTest::keyClicks(edit, QStringLiteral("Vk:"));
  QVERIFY(prompt->hasFocus());
  QTest::keyClicks(prompt, QStringLiteral("s/cat/elk/"));
  QTest::keyClick(prompt, Qt::Key_Return);
  QCOMPARE(fixture.text(), QStringLiteral("cat 1\ncat 2\nelk 3\nelk 4\ncat 5"));
  QCOMPARE(fixture.editor()->getEditorMode(), EditorMode::ViModeNormal);
  QTest::keyClick(edit, Qt::Key_U);

  fixture.select(1, 0, 1, 0);
  QTest::keyClicks(edit, QStringLiteral("Vj:"));
  QVERIFY(prompt->hasFocus());
  QTest::keyClick(prompt, Qt::Key_Escape);
  QCOMPARE(fixture.editor()->getEditorMode(), EditorMode::ViModeNormal);
  QVERIFY(!edit->textCursor().hasSelection());

  // Out-of-range and unset mark leave buffer and undo history untouched.
  edit->document()->clearUndoRedoStacks();
  runEx(QStringLiteral("1,99s/cat/bad/"));
  QCOMPARE(response->text(), QStringLiteral("Invalid range"));
  QCOMPARE(fixture.text(), QStringLiteral("cat 1\ncat 2\ncat 3\ncat 4\ncat 5"));
  QVERIFY(!edit->document()->isUndoAvailable());

  runEx(QStringLiteral("'z,$s/cat/bad/"));
  QCOMPARE(response->text(), QStringLiteral("Mark not set"));
  QVERIFY(!edit->document()->isUndoAvailable());
}

void TestMarkdownEditor::testViSubstituteCapturesZeroWidthAndErrors() {
  ViSearchFixture fixture(QStringLiteral("alpha=123\nbeta=456\n\n😀x"));
  auto *edit = fixture.edit();
  auto *prompt = fixture.prompt;
  QVERIFY(prompt);
  QTRY_VERIFY(edit->hasFocus());
  auto *response = fixture.status->findChild<QLabel *>(
      QStringLiteral("CommandResponseMessage.EmulatedCommandBar.KateVi"));
  QVERIFY(response);

  const auto runEx = [edit, prompt](const QString &p_cmd) {
    QTest::keyClicks(edit, QStringLiteral(":"));
    QVERIFY(prompt->hasFocus());
    QTest::keyClicks(prompt, p_cmd);
    QTest::keyClick(prompt, Qt::Key_Return);
  };
  // Missing previous search pattern reports error without modifying buffer.
  runEx(QStringLiteral("s//world/"));
  QCOMPARE(response->text(), QStringLiteral("No previous search pattern"));
  QCOMPARE(fixture.blockText(0), QStringLiteral("alpha=123"));

  // Captures & escapes: \1, \2, &, \0, \\, \&, \t.
  runEx(QStringLiteral("1s/(\\w+)=(\\d+)/\\2:\\1[&|\\0]\\&\\\\\\t/"));
  QCOMPARE(fixture.blockText(0), QStringLiteral("123:alpha[alpha=123|alpha=123]&\\\t"));
  QTest::keyClick(edit, Qt::Key_U);

  // Escaped delimiter semantics: `&` as delimiter with `\&` literal, and `.` as delimiter with `\.`
  // literal.
  runEx(QStringLiteral("1s&alpha&\\&&"));
  QCOMPARE(fixture.blockText(0), QStringLiteral("&=123"));
  QTest::keyClick(edit, Qt::Key_U);

  fixture.editor()->setText(QStringLiteral("foo.bar foo-bar\nbeta=456\n\n😀x"));
  fixture.select(0, 0, 0, 0);
  runEx(QStringLiteral("1s.foo\\.bar.X.g"));
  QCOMPARE(fixture.blockText(0), QStringLiteral("X foo-bar"));
  fixture.editor()->setText(QStringLiteral("a-bz\nbeta=456\n\n😀x"));
  fixture.select(0, 0, 0, 0);
  runEx(QStringLiteral("1s-[a\\-z]-X-g"));
  QCOMPARE(fixture.blockText(0), QStringLiteral("XXbX"));
  fixture.editor()->setText(QStringLiteral("alpha=123\nbeta=456\n\n😀x"));
  fixture.select(0, 0, 0, 0);

  // Multiline replacement with \n shifts subsequent lines; cursor lands on real last modified line.
  runEx(QStringLiteral("1,2s/=/\\n  /"));
  QCOMPARE(fixture.text(), QStringLiteral("alpha\n  123\nbeta\n  456\n\n😀x"));
  // Original line 1 (beta=456) shifted down by 1 due to newline inserted on line 0 => line 2.
  QCOMPARE(edit->textCursor().blockNumber(), 2);
  QTest::keyClick(edit, Qt::Key_U);
  QCOMPARE(fixture.text(), QStringLiteral("alpha=123\nbeta=456\n\n😀x"));

  // Zero-width matches: ^, $, empty line, and surrogate-safe global zero-width.
  runEx(QStringLiteral("1,3s/^/> /"));
  QCOMPARE(fixture.text(), QStringLiteral("> alpha=123\n> beta=456\n> \n😀x"));
  QTest::keyClick(edit, Qt::Key_U);

  runEx(QStringLiteral("4s/$/!/"));
  QCOMPARE(fixture.blockText(3), QStringLiteral("😀x!"));
  QTest::keyClick(edit, Qt::Key_U);

  runEx(QStringLiteral("4s//|/g"));
  // Empty pattern still reuses previous pattern ("$"), so use explicit empty lookahead `(?=.)`.
  QTest::keyClick(edit, Qt::Key_U);
  runEx(QStringLiteral("4s/(?=.)/|/g"));
  QCOMPARE(fixture.blockText(3), QStringLiteral("|😀|x"));
  QTest::keyClick(edit, Qt::Key_U);

  // Error handling: invalid regex, unsupported flag, pattern not found vs `e` flag.

  edit->document()->clearUndoRedoStacks();
  runEx(QStringLiteral("s/[unclosed/x/"));
  QCOMPARE(response->text(), QStringLiteral("Invalid regular expression"));
  QVERIFY(!edit->document()->isUndoAvailable());

  runEx(QStringLiteral("s/alpha/x/c"));
  QCOMPARE(response->text(), QStringLiteral("Unsupported substitute flag: c"));
  QVERIFY(!edit->document()->isUndoAvailable());

  runEx(QStringLiteral("s/missing/x/"));
  QCOMPARE(response->text(), QStringLiteral("Pattern not found"));

  runEx(QStringLiteral("s/missing/x/e"));
  QVERIFY(!response->isVisible());

  // Read-only buffer rejects mutating :s but allows :s/.../.../n.
  fixture.editor()->setReadOnly(true);
  runEx(QStringLiteral("%s/alpha/NOPE/g"));
  QCOMPARE(response->text(), QStringLiteral("Cannot modify read-only buffer"));
  QCOMPARE(fixture.blockText(0), QStringLiteral("alpha=123"));

  runEx(QStringLiteral("%s/\\d+/NOPE/gn"));
  QCOMPARE(response->text(), QStringLiteral("2 matches on 2 lines"));
  QCOMPARE(fixture.blockText(0), QStringLiteral("alpha=123"));
  fixture.editor()->setReadOnly(false);
}

void TestMarkdownEditor::testViSubstitutePersistentConcealAndSearchHighlights() {
  // 1. Persistent concealment: `:s` matches raw Markdown source and replaces raw
  //    source directly, including hidden `**` markers, with atomic undo.
  {
    auto config = makeConcealConfig(true);
    config->m_concealRules.set(MarkdownConcealElement::StrongMarkers,
                               MarkdownConcealHideSyntax{true});
    Fixture f(QStringLiteral("**bold**a"), -1, -1, config);
    auto status = f.editor()->inputModeStatusWidget();
    QVERIFY(status);
    status->setParent(f.editor());
    status->resize(540, 32);
    status->show();
    f.editor()->resize(600, 300);
    f.editor()->show();
    f.editor()->activateWindow();
    QVERIFY(QTest::qWaitForWindowExposed(f.editor()));
    waitForConcealPublication(f);
    f.edit()->setFocus();
    QTRY_VERIFY(f.edit()->hasFocus());
    QTest::keyClick(f.edit(), Qt::Key_Escape);
    auto *prompt =
        status->findChild<QLineEdit *>(QStringLiteral("CommandText.EmulatedCommandBar.KateVi"));
    QVERIFY(prompt);

    QTest::keyClicks(f.edit(), QStringLiteral(":"));
    QVERIFY(prompt->hasFocus());
    QTest::keyClicks(prompt, QStringLiteral("s/\\*\\*/X/g"));
    QTest::keyClick(prompt, Qt::Key_Return);
    QCOMPARE(f.text(), QStringLiteral("XboldXa"));

    QTest::keyClick(f.edit(), Qt::Key_U);
    QCOMPARE(f.text(), QStringLiteral("**bold**a"));

    status->setParent(nullptr);
  }

  // 2. Explicit `:s` pattern clears stale search highlights from an earlier `/`
  //    and updates the pattern used by `n` and `:s//.../`.
  {
    ViSearchFixture fixture(QStringLiteral("foo bar foo bar baz"));
    auto *edit = fixture.edit();
    auto *prompt = fixture.prompt;
    QVERIFY(prompt);
    QTRY_VERIFY(edit->hasFocus());
    auto *count = fixture.status->findChild<QLabel *>(
        QStringLiteral("SearchCount.EmulatedCommandBar.KateVi"));
    QVERIFY(count);

    QTest::keyClicks(edit, QStringLiteral("/"));
    QTest::keyClicks(prompt, QStringLiteral("foo"));
    QTest::keyClick(prompt, Qt::Key_Return);
    QTRY_COMPARE(count->text(), QStringLiteral("[2/2]"));

    QTest::keyClicks(edit, QStringLiteral(":"));
    QTest::keyClicks(prompt, QStringLiteral("s/bar/BAR/"));
    QTest::keyClick(prompt, Qt::Key_Return);
    QCOMPARE(fixture.text(), QStringLiteral("foo BAR foo bar baz"));
    // Wait past SearchHighlights' 80ms rescan debounce to confirm stale `foo`
    // highlights were cleared and do not repopulate after the document edit.
    QTest::qWait(150);
    QVERIFY(count->text().isEmpty());
    for (const auto &sel : edit->extraSelections()) {
      QVERIFY(sel.cursor.selectedText() != QLatin1String("foo"));
    }

    // Subsequent `n` searches for `bar` (the new pattern from `:s`), not `foo`.
    fixture.select(0, 0, 0, 0);
    QTest::keyClicks(edit, QStringLiteral("n"));
    QCOMPARE(edit->textCursor().position(), 4);
  }
}

void TestMarkdownEditor::testViListInsertReturn() {
  struct ReturnCase {
    QString m_source;
    int m_column;
    QString m_expected;
    int m_caret;
  };
  const ReturnCase cases[] = {
      {QStringLiteral("3) alpha"), 5, QStringLiteral("3) al\n4) pha"), 3},
      {QStringLiteral("- [x] alpha"), 8, QStringLiteral("- [x] al\n- [ ] pha"), 6},
      {QStringLiteral("> - [x] "), 8, QStringLiteral("> "), 2},
  };
  for (bool fresh : {false, true}) {
    for (const auto &item : cases) {
      Fixture fixture(item.m_source, 0, item.m_column, makeViListSourceConfig());
      if (fresh) {
        fixture.waitForFreshListAst();
      }
      QTest::keyClick(fixture.edit(), Qt::Key_I);
      fixture.pressReturn();
      QCOMPARE(fixture.text(), item.m_expected);
      QCOMPARE(fixture.edit()->textCursor().positionInBlock(), item.m_caret);
    }
  }
}

void TestMarkdownEditor::testListAutoNumberStructuralEdits() {
  {
    Fixture fixture(QStringLiteral("1. a\n2. b\n3. c"), 0, -1, makeListSourceConfig());
    fixture.waitForFreshListAst();
    fixture.pressReturn();
    QTest::keyClicks(fixture.edit(), QStringLiteral("x"));
    QCOMPARE(fixture.text(), QStringLiteral("1. a\n2. x\n2. b\n3. c"));
    QTest::qWait(200);
    QCOMPARE(fixture.text(), QStringLiteral("1. a\n2. x\n2. b\n3. c"));
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("1. a\n2. x\n3. b\n4. c"), 5000);
    QCOMPARE(fixture.edit()->textCursor().blockNumber(), 1);
    QCOMPARE(fixture.edit()->textCursor().positionInBlock(), 4);
  }
  for (bool fresh : {false, true}) {
    // The cold case deletes the first marker before the initial highlight or
    // asynchronously seeded baseline can be delivered.
    Fixture fixture(QStringLiteral("1. a\n2. b\n3. c"), 0, -1, makeListSourceConfig());
    if (fresh) {
      fixture.waitForFreshListAst();
    }
    fixture.select(0, 0, 1, 0);
    QTest::keyClick(fixture.edit(), Qt::Key_Backspace);
    QCOMPARE(fixture.text(), QStringLiteral("2. b\n3. c"));
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("1. b\n2. c"), 5000);
    fixture.edit()->undo();
    QCOMPARE(fixture.text(), QStringLiteral("1. a\n2. b\n3. c"));
  }
  {
    Fixture fixture(QStringLiteral("1. a\n8. b\n9. c"), 2, -1, makeListSourceConfig());
    fixture.waitForFreshListAst();
    fixture.select(1, 4, 2, 4);
    QTest::keyClick(fixture.edit(), Qt::Key_Delete);
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("1. a\n2. b"), 5000);
  }
  {
    Fixture fixture(QStringLiteral("1. a\n2. b\n3. c"), 0, -1, makeListSourceConfig());
    fixture.waitForFreshListAst();
    replaceTableSource(*fixture.editor(), 0, 0, 1, QStringLiteral("5"));
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("5. a\n6. b\n7. c"), 5000);
  }
  {
    Fixture fixture(QStringLiteral("1. a\n2. b\n3. c"), 0, -1, makeListSourceConfig());
    fixture.waitForFreshListAst();
    QTextCursor cursor(fixture.editor()->document());
    cursor.beginEditBlock();
    cursor.setPosition(5, QTextCursor::KeepAnchor);
    cursor.removeSelectedText();
    cursor.setPosition(0);
    cursor.setPosition(1, QTextCursor::KeepAnchor);
    cursor.insertText(QStringLiteral("5"));
    cursor.endEditBlock();
    // Explicitly changing the first survivor wins over the deleted old start.
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("5. b\n6. c"), 5000);
  }
  {
    ClipboardRestore clipboard;
    const QString source = QStringLiteral("1. a\n8. moved\n9. c\n\nseparator\n\n"
                                          "5. d\n9. e\n\nuntouched\n\n7. keep\n3. odd");
    Fixture fixture(source, 0, -1, makeListSourceConfig());
    fixture.waitForFreshListAst();
    fixture.select(1, 0, 2, 0);
    fixture.edit()->cut();
    QCOMPARE(fixture.text(), QStringLiteral("1. a\n9. c\n\nseparator\n\n"
                                            "5. d\n9. e\n\nuntouched\n\n7. keep\n3. odd"));
    fixture.select(6, 0, 6, 0);
    fixture.edit()->paste();
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(),
                              QStringLiteral("1. a\n2. c\n\nseparator\n\n5. d\n6. moved\n7. e\n\n"
                                             "untouched\n\n7. keep\n3. odd"),
                              5000);
  }
  {
    const QString source = QStringLiteral("1. a\n8. b\n\nmiddle\n\n7. keep\n3. odd\n\n"
                                          "last\n\n5. c\n9. d");
    Fixture fixture(source, 5, -1, makeListSourceConfig());
    fixture.waitForFreshListAst();
    auto doc = fixture.editor()->document();
    QTextCursor cursor(doc);
    cursor.beginEditBlock();
    cursor.setPosition(tableSourcePosition(doc, 11, 0));
    cursor.setPosition(cursor.position() + 1, QTextCursor::KeepAnchor);
    cursor.insertText(QStringLiteral("3"));
    cursor.setPosition(tableSourcePosition(doc, 1, 0));
    cursor.setPosition(cursor.position() + 1, QTextCursor::KeepAnchor);
    cursor.insertText(QStringLiteral("4"));
    cursor.endEditBlock();
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(),
                              QStringLiteral("1. a\n2. b\n\nmiddle\n\n7. keep\n3. odd\n\n"
                                             "last\n\n5. c\n6. d"),
                              5000);
    QCOMPARE(fixture.edit()->textCursor().blockNumber(), 5);
    fixture.edit()->undo();
    QCOMPARE(fixture.text(), source);
  }

  struct MembershipCase {
    QString m_source;
    int m_block;
    int m_column;
    int m_length;
    QString m_insert;
    QString m_expected;
  };
  const MembershipCase membership[] = {
      // Removing the separator merges two old lists; the earlier start wins.
      {QStringLiteral("3. a\n8. b\n\nseparator\n\n7. c\n2. d"), 1, 4, 13, QStringLiteral("\n"),
       QStringLiteral("3. a\n4. b\n5. c\n6. d")},
      // The earliest surviving fragment keeps its start; later fragments restart.
      {QStringLiteral("3. a\n8. b\n9. c\n2. d"), 2, 0, 0, QStringLiteral("\nseparator\n\n"),
       QStringLiteral("3. a\n4. b\n\nseparator\n\n1. c\n2. d")},
      // A newly authored first marker outranks the old list's start.
      {QStringLiteral("7. a\n9. b"), 0, 0, 0, QStringLiteral("2. new\n"),
       QStringLiteral("2. new\n3. a\n4. b")},
      // Inserting an identical list at column zero must not steal old identities.
      {QStringLiteral("7. a\n3. b"), 0, 0, 0, QStringLiteral("7. a\n3. b\n\nbreak\n\n"),
       QStringLiteral("7. a\n8. b\n\nbreak\n\n7. a\n3. b")},
      // A child edit does not dirty the parent's unchanged direct sibling order.
      {QStringLiteral("5. parent\n\n   2. child\n   8. sibling\n9. other"), 3, 0, 0,
       QStringLiteral("   1. added\n"),
       QStringLiteral("5. parent\n\n   2. child\n   3. added\n   4. sibling\n9. other")},
  };
  for (const auto &item : membership) {
    Fixture fixture(item.m_source, 0, -1, makeListSourceConfig());
    fixture.waitForFreshListAst();
    replaceTableSource(*fixture.editor(), item.m_block, item.m_column, item.m_length,
                       item.m_insert);
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), item.m_expected, 5000);
  }
  {
    Fixture fixture(QStringLiteral("7. a\n3. b"), 0, -1, makeListSourceConfig());
    fixture.waitForFreshListAst();
    QTextCursor cursor(fixture.editor()->document());
    cursor.beginEditBlock();
    cursor.insertText(QStringLiteral("Intro.\n\n"));
    cursor.movePosition(QTextCursor::End);
    cursor.insertText(QStringLiteral("\n\nAfterward."));
    cursor.endEditBlock();
    const auto edited = fixture.text();
    const int undoSteps = fixture.editor()->document()->availableUndoSteps();
    QTest::qWait(800);
    QCOMPARE(fixture.text(), QStringLiteral("Intro.\n\n7. a\n3. b\n\nAfterward."));
    QCOMPARE(fixture.editor()->document()->availableUndoSteps(), undoSteps);
    QCOMPARE(fixture.text(), edited);
  }
  for (bool enabled : {false, true}) {
    Fixture fixture(QStringLiteral("5. parent\n8. \n9. tail"), 1, -1,
                    makeListSourceConfig(enabled));
    fixture.waitForFreshListAst();
    QTest::keyClick(fixture.edit(), Qt::Key_Tab);
    QCOMPARE(fixture.blockText(1), QStringLiteral("    1. "));
    if (enabled) {
      QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("5. parent\n    1. \n6. tail"),
                                5000);
    }
    QTest::keyClick(fixture.edit(), Qt::Key_Backtab, Qt::ShiftModifier);
    if (enabled) {
      QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("5. parent\n6. \n7. tail"), 5000);
    } else {
      QCOMPARE(fixture.text(), QStringLiteral("5. parent\n6. \n9. tail"));
    }
  }
  {
    Fixture fixture(QStringLiteral("01. a\n1. b\n0001. c"), 1, -1, makeListSourceConfig());
    fixture.waitForFreshListAst();
    QTest::keyClicks(fixture.edit(), QStringLiteral("x"));
    QTest::qWait(800);
    QCOMPARE(fixture.text(), QStringLiteral("01. a\n1. bx\n0001. c"));
    replaceTableSource(*fixture.editor(), 1, 0, 0, QStringLiteral("1. added\n"));
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("1. a\n2. added\n3. bx\n4. c"), 5000);
  }
  {
    ClipboardRestore clipboard;
    Fixture fixture(QStringLiteral("intro\n\n"), 2, 0, makeListSourceConfig());
    fixture.waitForFreshListAst();
    QGuiApplication::clipboard()->setText(QStringLiteral("0) a\n9) b"));
    fixture.edit()->paste();
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("intro\n\n0) a\n1) b"), 5000);
  }
}

void TestMarkdownEditor::testListAutoNumberSplit() {
  const QString fenceList = QStringLiteral("1. Nested code block\n2. List item 2");
  const QString openFence = QStringLiteral("```cpp\n#include <iostream>\n");
  const QString fenced =
      QStringLiteral("1. Nested code block\n") + openFence + QStringLiteral("```\n2. List item 2");
  const QString fencedRestarted =
      QStringLiteral("1. Nested code block\n") + openFence + QStringLiteral("```\n1. List item 2");
  for (bool fresh : {false, true}) {
    // A parsed, still-open fence must not erase the later marker's identity.
    const QString ending = fresh ? QStringLiteral("\n") : QString();
    Fixture fixture(fenceList + ending, 0, -1, makeListSourceConfig());
    if (fresh) {
      fixture.waitForFreshListAst();
    }
    replaceTableSource(*fixture.editor(), 1, 0, 0, openFence);
    fixture.waitForFreshListAst();
    QTest::qWait(800); // Let the no-numbering idle pass run before closing the fence.
    QCOMPARE(fixture.text(), QStringLiteral("1. Nested code block\n") + openFence +
                                 QStringLiteral("2. List item 2") + ending);
    replaceTableSource(*fixture.editor(), 3, 0, 0, QStringLiteral("```\n"));
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), fencedRestarted + ending, 5000);
    verifyListStructurePreserved(fenced + ending, fixture.text(), {1, 1});
  }
  {
    // Other lists still normalize while the paused split retains its baseline.
    const QString prefix = QStringLiteral("3. before\n9. before tail\n\nbreak\n\n");
    const QString normalizedPrefix = QStringLiteral("3. before\n4. before tail\n\nbreak\n\n");
    Fixture fixture(prefix + fenceList, 0, -1, makeListSourceConfig());
    fixture.waitForFreshListAst();
    replaceTableSource(*fixture.editor(), 6, 0, 0, openFence);
    fixture.waitForFreshListAst();
    QTest::qWait(800);
    replaceTableSource(*fixture.editor(), 1, 0, 1, QStringLiteral("8"));
    const QString pending =
        QStringLiteral("1. Nested code block\n") + openFence + QStringLiteral("2. List item 2");
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), normalizedPrefix + pending, 5000);
    replaceTableSource(*fixture.editor(), 8, 0, 0, QStringLiteral("```\n"));
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), normalizedPrefix + fencedRestarted, 5000);
  }
  for (const auto &replacement : {QStringLiteral("7"), QStringLiteral("2.")}) {
    // Preserve an explicitly changed number or a wholly retyped marker, even
    // when it was edited while hidden inside the open fence.
    Fixture fixture(fenceList, 0, -1, makeListSourceConfig());
    fixture.waitForFreshListAst();
    replaceTableSource(*fixture.editor(), 1, 0, 0, openFence);
    fixture.waitForFreshListAst();
    QTest::qWait(800);
    replaceTableSource(*fixture.editor(), 3, 0, replacement.size(), replacement);
    fixture.waitForFreshListAst();
    QTest::qWait(800);
    replaceTableSource(*fixture.editor(), 3, 0, 0, QStringLiteral("```\n"));
    fixture.waitForFreshListAst();
    QTest::qWait(800);
    const QString marker =
        replacement == QStringLiteral("7") ? QStringLiteral("7.") : QStringLiteral("2.");
    QCOMPARE(fixture.text(), QStringLiteral("1. Nested code block\n") + openFence +
                                 QStringLiteral("```\n") + marker + QStringLiteral(" List item 2"));
  }

  const QString source = QStringLiteral("1. very simple questions\n2. Test the list;\n"
                                        "3. List item 2;\n4. very good\n5. hahahaha");
  const QString separated = QStringLiteral("1. very simple questions\n\nabcjdkejj\n\n"
                                           "2. Test the list;\n3. List item 2;\n"
                                           "4. very good\n5. hahahaha");
  const QString restarted = QStringLiteral("1. very simple questions\n\nabcjdkejj\n\n"
                                           "1. Test the list;\n2. List item 2;\n"
                                           "3. very good\n4. hahahaha");
  const QString independent = QStringLiteral("\n\nindependent\n\n7) keep\n3) authored");
  for (bool fresh : {false, true}) {
    Fixture fixture(source + independent, 0, -1, makeListSourceConfig());
    if (fresh) {
      fixture.waitForFreshListAst();
    }
    replaceTableSource(*fixture.editor(), 1, 0, 0, QStringLiteral("\nabcjdkejj\n\n"));
    QCOMPARE(fixture.text(), separated + independent);
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), restarted + independent, 5000);
    verifyListStructurePreserved(separated + independent, fixture.text(), {1, 1, 7});
    fixture.edit()->undo();
    QCOMPARE(fixture.text(), source + independent);
    fixture.waitForFreshListAst();
    QTest::qWait(800);
    QCOMPARE(fixture.text(), source + independent);
    QVERIFY(fixture.editor()->document()->isRedoAvailable());
    fixture.edit()->redo();
    QCOMPARE(fixture.text(), restarted + independent);
  }
  {
    // Already separate lists are authored input, not a structural split event.
    Fixture fixture(separated, 0, -1, makeListSourceConfig());
    const bool modified = fixture.editor()->document()->isModified();
    const int undoSteps = fixture.editor()->document()->availableUndoSteps();
    fixture.waitForFreshListAst();
    QTest::qWait(800);
    QCOMPARE(fixture.text(), separated);
    QCOMPARE(fixture.editor()->document()->isModified(), modified);
    QCOMPARE(fixture.editor()->document()->availableUndoSteps(), undoSteps);
  }
  {
    // A blank between nonempty items makes a loose list, not a second list.
    Fixture fixture(QStringLiteral("3. a\n8. b\n9. c"), 0, -1, makeListSourceConfig());
    fixture.waitForFreshListAst();
    replaceTableSource(*fixture.editor(), 1, 0, 0, QStringLiteral("\n"));
    QTest::qWait(800);
    QCOMPARE(fixture.text(), QStringLiteral("3. a\n\n8. b\n9. c"));
    replaceTableSource(*fixture.editor(), 1, 0, 0, QStringLiteral("\nbreak\n"));
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("3. a\n\nbreak\n\n1. b\n2. c"), 5000);
  }
  {
    // An explicit first-number edit in the split transaction takes precedence.
    Fixture fixture(QStringLiteral("3. a\n8. b\n9. c\n2. d"), 0, -1, makeListSourceConfig());
    fixture.waitForFreshListAst();
    QTextCursor cursor(fixture.editor()->document());
    const int start = tableSourcePosition(fixture.editor()->document(), 2, 0);
    cursor.beginEditBlock();
    cursor.setPosition(start);
    cursor.setPosition(start + 1, QTextCursor::KeepAnchor);
    cursor.insertText(QStringLiteral("5"));
    cursor.setPosition(start);
    cursor.insertText(QStringLiteral("\nbreak\n\n"));
    cursor.endEditBlock();
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("3. a\n4. b\n\nbreak\n\n5. c\n6. d"),
                              5000);
  }
  {
    // Both later fragments restart, while the original zero start survives.
    Fixture fixture(QStringLiteral("0. a\n8. b\n9. c\n2. d\n4. e\n5. f"), 0, -1,
                    makeListSourceConfig());
    fixture.waitForFreshListAst();
    QTextCursor cursor(fixture.editor()->document());
    cursor.beginEditBlock();
    cursor.setPosition(tableSourcePosition(fixture.editor()->document(), 4, 0));
    cursor.insertText(QStringLiteral("\nsecond break\n\n"));
    cursor.setPosition(tableSourcePosition(fixture.editor()->document(), 2, 0));
    cursor.insertText(QStringLiteral("\nfirst break\n\n"));
    cursor.endEditBlock();
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(),
                              QStringLiteral("0. a\n1. b\n\nfirst break\n\n1. c\n2. d\n\n"
                                             "second break\n\n1. e\n2. f"),
                              5000);
  }
  {
    // Restarting a two-digit fragment keeps its child under the same item.
    Fixture fixture(QStringLiteral("10. a\n11. b\n    - child\n12. c"), 0, -1,
                    makeListSourceConfig());
    fixture.waitForFreshListAst();
    replaceTableSource(*fixture.editor(), 1, 0, 0, QStringLiteral("\nbreak\n\n"));
    const QString authored = fixture.text();
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(),
                              QStringLiteral("10. a\n\nbreak\n\n1. b\n   - child\n2. c"), 5000);
    verifyListStructurePreserved(authored, fixture.text(), {10, 1});
  }
}

void TestMarkdownEditor::testListAutoNumberNestedWidths() {
  struct WidthCase {
    QString m_source;
    int m_block;
    int m_length;
    QString m_insert;
    QString m_expected;
    QVector<int> m_starts;
  };
  const WidthCase cases[] = {
      {QStringLiteral("9. a\n9. b\n   - child"),
       1,
       0,
       QStringLiteral("10. new\n"),
       QStringLiteral("9. a\n10. new\n11. b\n    - child"),
       {}},
      {QStringLiteral("9. gone\n10. b\n    - child\n11. c"),
       0,
       8,
       QString(),
       QStringLiteral("9. b\n   - child\n10. c"),
       {9}},
      // The old tab spans three consumed columns plus one child-relative column.
      {QStringLiteral("9. a\n9. b\n\t- child"),
       1,
       0,
       QStringLiteral("10. new\n"),
       QStringLiteral("9. a\n10. new\n11. b\n     - child"),
       {}},
      // Keep authored opening-line whitespace; padding is not just digit width.
      {QStringLiteral("9. a\n9.   b\n     - child"),
       1,
       0,
       QStringLiteral("10. new\n"),
       QStringLiteral("9. a\n10. new\n11.   b\n      - child"),
       {}},
      {QStringLiteral("9. a\n9.\tb\n    - child"),
       1,
       0,
       QStringLiteral("10. new\n"),
       QStringLiteral("9. a\n10. new\n11.\tb\n    - child"),
       {}},
      {QStringLiteral("[^n]: 9. a\n      9. b\n         - child\n\nref [^n]"),
       1,
       0,
       QStringLiteral("      10. new\n"),
       QStringLiteral("[^n]: 9. a\n      10. new\n      11. b\n          - child\n\nref [^n]"),
       {}},
      {QStringLiteral("- outer\n  > 9. a\n  > 9. b\n  >    - child"),
       2,
       0,
       QStringLiteral("  > 10. new\n"),
       QStringLiteral("- outer\n  > 9. a\n  > 10. new\n  > 11. b\n  >     - child"),
       {}},
      {QStringLiteral("9. a\n9. b\n   continuation\nlazy\n \t \n   ```cpp\n"
                      "   9. not a list\n   int n = 9;\n   ```\n\n   - child"),
       1,
       0,
       QStringLiteral("10. new\n"),
       QStringLiteral("9. a\n10. new\n11. b\n    continuation\nlazy\n \t \n    ```cpp\n"
                      "    9. not a list\n    int n = 9;\n    ```\n\n    - child"),
       {}},
      {QStringLiteral("9. a\n\n9. b\n\n   continuation"),
       2,
       0,
       QStringLiteral("10. new\n\n"),
       QStringLiteral("9. a\n\n10. new\n\n11. b\n\n    continuation"),
       {}},
      {QStringLiteral("0) a\n9) b"),
       1,
       0,
       QStringLiteral("8) new\n"),
       QStringLiteral("0) a\n1) new\n2) b"),
       {}},
      {QStringLiteral("999999998. a\n1. b"),
       1,
       1,
       QStringLiteral("2"),
       QStringLiteral("999999998. a\n999999999. b"),
       {}},
  };
  for (const auto &item : cases) {
    Fixture fixture(item.m_source, 0, -1, makeListSourceConfig());
    fixture.waitForFreshListAst();
    replaceTableSource(*fixture.editor(), item.m_block, 0, item.m_length, item.m_insert);
    const QString authored = fixture.text();
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), item.m_expected, 5000);
    verifyListStructurePreserved(authored, fixture.text(), item.m_starts);
    fixture.edit()->undo();
    QCOMPARE(fixture.text(), item.m_source);
  }
  {
    const QString source = QStringLiteral("9. 9. a\n   9. b\n      - child\n9. tail");
    Fixture fixture(source, 0, -1, makeListSourceConfig());
    fixture.waitForFreshListAst();
    auto doc = fixture.editor()->document();
    QTextCursor cursor(doc);
    cursor.beginEditBlock();
    cursor.setPosition(tableSourcePosition(doc, 3, 0));
    cursor.insertText(QStringLiteral("10. outer-new\n"));
    cursor.setPosition(tableSourcePosition(doc, 1, 0));
    cursor.insertText(QStringLiteral("   10. inner-new\n"));
    cursor.endEditBlock();
    const QString authored = fixture.text();
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(),
                              QStringLiteral("9. 9. a\n   10. inner-new\n   11. b\n       - child\n"
                                             "10. outer-new\n11. tail"),
                              5000);
    verifyListStructurePreserved(authored, fixture.text());
  }
  {
    Fixture fixture(QStringLiteral("3. a\n8. b\n2. c\n4. d"), 0, -1, makeListSourceConfig());
    fixture.waitForFreshListAst();
    QTextCursor cursor(fixture.editor()->document());
    cursor.beginEditBlock();
    cursor.setPosition(tableSourcePosition(fixture.editor()->document(), 2, 1));
    cursor.setPosition(cursor.position() + 1, QTextCursor::KeepAnchor);
    cursor.insertText(QStringLiteral(")"));
    cursor.setPosition(tableSourcePosition(fixture.editor()->document(), 1, 1));
    cursor.setPosition(cursor.position() + 1, QTextCursor::KeepAnchor);
    cursor.insertText(QStringLiteral(")"));
    cursor.endEditBlock();
    const QString authored = fixture.text();
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("3. a\n1) b\n2) c\n1. d"), 5000);
    verifyListStructurePreserved(authored, fixture.text(), {3, 1, 1});
  }
  {
    Fixture fixture(QStringLiteral("5. keep\n2. odd\n\nplain\n\n"), 5, 0, makeListSourceConfig());
    fixture.waitForFreshListAst();
    QTextCursor cursor(fixture.editor()->document());
    cursor.movePosition(QTextCursor::End);
    cursor.insertText(QStringLiteral("> 000000000) a\n> 9) b"));
    const QString authored = fixture.text();
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(),
                              QStringLiteral("5. keep\n2. odd\n\nplain\n\n> 0) a\n> 1) b"), 5000);
    verifyListStructurePreserved(authored, fixture.text());
  }
  {
    // Overflow rejects its whole connected list, but not an independent valid one.
    Fixture fixture(QStringLiteral("999999999. a\n1. b\n   - child\n\nbreak\n\n3. c\n9. d"), 0, -1,
                    makeListSourceConfig());
    fixture.waitForFreshListAst();
    auto doc = fixture.editor()->document();
    QTextCursor cursor(doc);
    cursor.beginEditBlock();
    cursor.setPosition(tableSourcePosition(doc, 7, 0));
    cursor.setPosition(cursor.position() + 1, QTextCursor::KeepAnchor);
    cursor.insertText(QStringLiteral("8"));
    cursor.setPosition(tableSourcePosition(doc, 1, 0));
    cursor.setPosition(cursor.position() + 1, QTextCursor::KeepAnchor);
    cursor.insertText(QStringLiteral("2"));
    cursor.endEditBlock();
    const QString authored = fixture.text();
    const QString expected =
        QStringLiteral("999999999. a\n2. b\n   - child\n\nbreak\n\n3. c\n4. d");
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), expected, 5000);
    verifyListStructurePreserved(authored, fixture.text());
    const int undoSteps = doc->availableUndoSteps();
    QTest::qWait(800);
    QCOMPARE(fixture.text(), expected);
    QCOMPARE(doc->availableUndoSteps(), undoSteps);
  }
}

void TestMarkdownEditor::testListAutoNumberConfigAndReplay() {
  const QString source = QStringLiteral("1. a\n8. b\n9. c");
  const QString edited = QStringLiteral("1. a\n7. b\n9. c");
  const QString numbered = QStringLiteral("1. a\n2. b\n3. c");
  for (int load = 0; load < 3; ++load) {
    Fixture fixture(QStringLiteral("previous document"), 0, -1, makeListSourceConfig());
    if (load == 0) {
      fixture.editor()->setText(source);
    } else if (load == 1) {
      fixture.edit()->setPlainText(source);
    } else {
      fixture.editor()->document()->clear();
      fixture.editor()->setText(source);
    }
    auto doc = fixture.editor()->document();
    const bool modified = doc->isModified();
    const int undoSteps = doc->availableUndoSteps();
    const int redoSteps = doc->availableRedoSteps();
    fixture.waitForFreshListAst();
    QTest::qWait(800);
    QCOMPARE(fixture.text(), source);
    QCOMPARE(doc->isModified(), modified);
    QCOMPARE(doc->availableUndoSteps(), undoSteps);
    QCOMPARE(doc->availableRedoSteps(), redoSteps);
  }
  {
    auto config = makeListSourceConfig(false);
    Fixture fixture(source, 0, -1, config);
    fixture.waitForFreshListAst();
    fixture.pressReturn();
    QTest::keyClicks(fixture.edit(), QStringLiteral("x"));
    QTest::qWait(800);
    QCOMPARE(fixture.text(), QStringLiteral("1. a\n2. x\n8. b\n9. c"));
    // Automatic enablement never gates an explicit toolbar conversion.
    fixture.editor()->setText(QStringLiteral("a\nb"));
    fixture.selectAll();
    MarkdownUtils::typeOrderedList(fixture.edit());
    QCOMPARE(fixture.text(), QStringLiteral("1. a\n2. b"));

    fixture.editor()->setText(source);
    fixture.waitForFreshListAst();
    auto doc = fixture.editor()->document();
    const bool modified = doc->isModified();
    config->m_autoNumberOrderedListsEnabled = true;
    fixture.editor()->setConfig(config);
    // Config application can itself add Qt format commands, independently of
    // automatic source numbering. No later idle work may add another command.
    const int undoSteps = doc->availableUndoSteps();
    fixture.waitForFreshListAst();
    QTest::qWait(800);
    QCOMPARE(fixture.text(), source);
    QCOMPARE(doc->isModified(), modified);
    QCOMPARE(doc->availableUndoSteps(), undoSteps);

    replaceTableSource(*fixture.editor(), 1, 0, 1, QStringLiteral("7"));
    QTest::qWait(200);
    config->m_autoNumberOrderedListsEnabled = false;
    fixture.editor()->setConfig(config);
    QTest::qWait(800);
    QCOMPARE(fixture.text(), edited);
    config->m_autoNumberOrderedListsEnabled = true;
    fixture.editor()->setConfig(config);
    fixture.waitForFreshListAst();
    const int enabledUndoSteps = doc->availableUndoSteps();
    QTest::qWait(800);
    QCOMPARE(fixture.text(), edited);
    QCOMPARE(doc->availableUndoSteps(), enabledUndoSteps);

    replaceTableSource(*fixture.editor(), 2, 0, 1, QStringLiteral("6"));
    QTest::qWait(200);
    fixture.editor()->setConfig(config); // Same values must keep the pending edit.
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), numbered, 5000);
    fixture.waitForFreshListAst();
    const auto cursor = fixture.edit()->textCursor();
    fixture.editor()->getHighlighter()->rehighlight();
    fixture.editor()->setConfig(config);
    const int settledUndoSteps = doc->availableUndoSteps();
    const int settledRedoSteps = doc->availableRedoSteps();
    QTest::qWait(800);
    QCOMPARE(fixture.text(), numbered);
    QCOMPARE(fixture.edit()->textCursor().position(), cursor.position());
    QCOMPARE(fixture.edit()->textCursor().anchor(), cursor.anchor());
    QCOMPARE(doc->availableUndoSteps(), settledUndoSteps);
    QCOMPARE(doc->availableRedoSteps(), settledRedoSteps);
  }
  for (bool programmatic : {false, true}) {
    Fixture fixture(source, 1, -1, makeListSourceConfig());
    fixture.waitForFreshListAst();
    auto doc = fixture.editor()->document();
    replaceTableSource(*fixture.editor(), 1, 0, 1, QStringLiteral("7"));
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), numbered, 5000);
    if (programmatic) {
      doc->undo();
    } else {
      fixture.edit()->undo();
    }
    QCOMPARE(fixture.text(), source);
    QVERIFY(doc->isRedoAvailable());
    const int redoSteps = doc->availableRedoSteps();
    QTest::qWait(800);
    QCOMPARE(fixture.text(), source);
    QCOMPARE(doc->availableRedoSteps(), redoSteps);
    if (programmatic) {
      doc->redo();
    } else {
      fixture.edit()->redo();
    }
    QCOMPARE(fixture.text(), numbered);
    const int undoSteps = doc->availableUndoSteps();
    QTest::qWait(800);
    QCOMPARE(fixture.text(), numbered);
    QCOMPARE(doc->availableUndoSteps(), undoSteps);

    fixture.editor()->setText(source);
    fixture.waitForFreshListAst();
    replaceTableSource(*fixture.editor(), 1, 0, 1, QStringLiteral("7"));
    if (programmatic) {
      doc->undo();
    } else {
      fixture.edit()->undo();
    }
    QCOMPARE(fixture.text(), source);
    const int pendingRedoSteps = doc->availableRedoSteps();
    QVERIFY(doc->isRedoAvailable());
    QTest::qWait(800);
    QCOMPARE(fixture.text(), source);
    QCOMPARE(doc->availableRedoSteps(), pendingRedoSteps);
    if (programmatic) {
      doc->redo();
    } else {
      fixture.edit()->redo();
    }
    QCOMPARE(fixture.text(), edited); // Replay itself must not normalize.
    QTest::qWait(800);
    QCOMPARE(fixture.text(), edited);
    replaceTableSource(*fixture.editor(), 2, 0, 1, QStringLiteral("6"));
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), numbered, 5000);
    if (programmatic) {
      doc->undo();
    } else {
      fixture.edit()->undo();
    }
    QCOMPARE(fixture.text(), edited);
    replaceTableSource(*fixture.editor(), 1, 0, 1, QStringLiteral("4"));
    QVERIFY(!doc->isRedoAvailable());
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), numbered, 5000);
  }
  {
    Fixture fixture(source, 1, -1, makeListSourceConfig());
    fixture.waitForFreshListAst();
    auto doc = fixture.editor()->document();
    QTextCursor cursor(doc);
    cursor.setPosition(tableSourcePosition(doc, 1, 0));
    cursor.insertText(QStringLiteral("4. temporary\n"));
    cursor.setPosition(tableSourcePosition(doc, 1, 0), QTextCursor::KeepAnchor);
    cursor.removeSelectedText();
    QCOMPARE(fixture.text(), source);
    fixture.waitForFreshListAst();
    const int undoSteps = doc->availableUndoSteps();
    const int redoSteps = doc->availableRedoSteps();
    QTest::qWait(800);
    QCOMPARE(fixture.text(), source);
    QCOMPARE(doc->availableUndoSteps(), undoSteps);
    QCOMPARE(doc->availableRedoSteps(), redoSteps);
  }
  {
    // A bare cursor edit may have its own formatting undo step, but none is lost.
    Fixture fixture(source, 1, -1, makeListSourceConfig());
    fixture.waitForFreshListAst();
    auto doc = fixture.editor()->document();
    QTextCursor cursor(doc);
    cursor.setPosition(tableSourcePosition(doc, 1, 0));
    cursor.insertText(QStringLiteral("4. new\n"));
    const QString authored = fixture.text();
    const QString expected = QStringLiteral("1. a\n2. new\n3. b\n4. c");
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), expected, 5000);
    doc->undo();
    QVERIFY(fixture.text() == source || fixture.text() == authored);
    if (fixture.text() == authored) {
      doc->undo();
    }
    QCOMPARE(fixture.text(), source);
    QTest::qWait(800);
    QCOMPARE(fixture.text(), source);
    doc->redo();
    if (fixture.text() == authored) {
      doc->redo();
    }
    QCOMPARE(fixture.text(), expected);
  }
  for (bool undoEnabled : {false, true}) {
    Fixture fixture(source, 0, -1, makeListSourceConfig());
    fixture.waitForFreshListAst();
    auto doc = fixture.editor()->document();
    doc->setUndoRedoEnabled(undoEnabled);
    doc->clear();
    if (undoEnabled) {
      QTest::qWait(800); // Also cover a clear with no paired insertion at all.
      QCOMPARE(fixture.text(), QString());
    }
    QTextCursor cursor(doc);
    cursor.insertText(QStringLiteral("0. a\n8. b"));
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("0. a\n1. b"), 5000);
    QCOMPARE(doc->isUndoRedoEnabled(), undoEnabled);
    if (!undoEnabled) {
      QVERIFY(!doc->isUndoAvailable());
      QVERIFY(!doc->isRedoAvailable());
    }
  }
  {
    Fixture fixture(QStringLiteral("replace all visible text\n"), 0, -1, makeListSourceConfig());
    fixture.waitForFreshListAst();
    QTextCursor cursor(fixture.editor()->document());
    cursor.select(QTextCursor::Document);
    cursor.insertText(QStringLiteral("5. a\n1. b"));
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("5. a\n6. b"), 5000);
  }
}

void TestMarkdownEditor::testListAutoNumberProtectedPositions() {
  const QString source = QStringLiteral("9. a\n9. \u4E2De\u0301\U0001F600 tail\n   continuation");
  const QString expected =
      QStringLiteral("9. a\n10. new\n11. \u4E2De\u0301\U0001F600 tail\n    continuation");
  struct PositionCase {
    int m_anchorBlock;
    int m_anchorColumn;
    int m_positionBlock;
    int m_positionColumn;
    int m_mappedAnchor;
    int m_mappedPosition;
    QString m_selected;
  };
  const PositionCase positions[] = {
      {2, 8, 2, 8, 9, 9, QString()}, // Caret after the surrogate pair.
      {2, 4, 2, 8, 5, 9, QStringLiteral("e\u0301\U0001F600")},
      {2, 8, 2, 4, 9, 5, QStringLiteral("e\u0301\U0001F600")},
      {1, 7, 2, 8, 7, 9, QStringLiteral("\u202911. \u4E2De\u0301\U0001F600")},
      {2, 8, 1, 7, 9, 7, QStringLiteral("\u202911. \u4E2De\u0301\U0001F600")},
  };
  for (const auto &item : positions) {
    Fixture fixture(source, 0, -1, makeListSourceConfig());
    fixture.waitForFreshListAst();
    replaceTableSource(*fixture.editor(), 1, 0, 0, QStringLiteral("10. new\n"));
    selectTableSource(*fixture.editor(), item.m_anchorBlock, item.m_anchorColumn,
                      item.m_positionBlock, item.m_positionColumn);
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), expected, 5000);
    const auto cursor = fixture.edit()->textCursor();
    auto doc = fixture.editor()->document();
    QCOMPARE(cursor.anchor(), tableSourcePosition(doc, item.m_anchorBlock, item.m_mappedAnchor));
    QCOMPARE(cursor.position(),
             tableSourcePosition(doc, item.m_positionBlock, item.m_mappedPosition));
    QCOMPARE(cursor.selectedText(), item.m_selected);
  }
  {
    Fixture fixture(source, 0, -1, makeListSourceConfig());
    fixture.waitForFreshListAst();
    replaceTableSource(*fixture.editor(), 1, 0, 0, QStringLiteral("10. new\n"));
    auto doc = fixture.editor()->document();
    selectTableSource(*fixture.editor(), 0, 4, 0, 4);
    fixture.edit()->setOverriddenSelection(tableSourcePosition(doc, 2, 4),
                                           tableSourcePosition(doc, 2, 8));
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), expected, 5000);
    QCOMPARE(fixture.edit()->getSelection().start(), tableSourcePosition(doc, 2, 5));
    QCOMPARE(fixture.edit()->getSelection().end(), tableSourcePosition(doc, 2, 9));
    QCOMPARE(fixture.edit()->selectedText(), QStringLiteral("e\u0301\U0001F600"));
    QCOMPARE(fixture.edit()->textCursor().position(), 4);
    QVERIFY(!fixture.edit()->textCursor().hasSelection());
  }
  {
    Fixture fixture(QStringLiteral("9. gone\n10. body\n    continuation"), 0, -1,
                    makeListSourceConfig());
    fixture.waitForFreshListAst();
    replaceTableSource(*fixture.editor(), 0, 0, 8, QString());
    selectTableSource(*fixture.editor(), 0, 1, 0, 1);
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("9. body\n   continuation"), 5000);
    QCOMPARE(fixture.edit()->textCursor().positionInBlock(), 1);
  }
  {
    const QString suffix =
        QStringLiteral("\n\n") + QStringLiteral("ordinary prose\n").repeated(200);
    Fixture fixture(source + suffix, 1, 8, makeListSourceConfig());
    fixture.editor()->resize(640, 480);
    fixture.editor()->show();
    fixture.editor()->activateWindow();
    fixture.edit()->setFocus();
    QTRY_VERIFY_WITH_TIMEOUT(fixture.edit()->hasFocus(), 5000);
    fixture.waitForFreshListAst();
    auto scroll = fixture.edit()->verticalScrollBar();
    QTRY_VERIFY_WITH_TIMEOUT(scroll->maximum() > 20, 5000);
    replaceTableSource(*fixture.editor(), 1, 0, 1, QStringLiteral("8"));
    fixture.waitForFreshListAst();
    QTest::qWait(100);
    scroll->setValue(scroll->maximum() / 2);
    const int savedScroll = scroll->value();
    const QString numbered =
        QStringLiteral("9. a\n10. \u4E2De\u0301\U0001F600 tail\n    continuation") + suffix;
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), numbered, 5000);
    QCOMPARE(scroll->value(), savedScroll);
    QCOMPARE(fixture.edit()->textCursor().positionInBlock(), 9);
  }
  {
    Fixture fixture(QStringLiteral("1. a\n8. b\n9. c"), 1, -1, makeListSourceConfig());
    fixture.editor()->resize(640, 480);
    fixture.editor()->show();
    fixture.editor()->activateWindow();
    auto edit = fixture.edit();
    edit->setFocus();
    QTRY_VERIFY_WITH_TIMEOUT(edit->hasFocus(), 5000);
    fixture.waitForFreshListAst();
    replaceTableSource(*fixture.editor(), 1, 0, 1, QStringLiteral("7"));
    fixture.moveTo(1);
    QInputMethodEvent preedit(QStringLiteral("\u3042"), QList<QInputMethodEvent::Attribute>());
    QCoreApplication::sendEvent(edit, &preedit);
    const auto body = fixture.editor()->document()->findBlockByNumber(1);
    QVERIFY(body.layout());
    QCOMPARE(body.layout()->preeditAreaText(), QStringLiteral("\u3042"));
    const int position = edit->textCursor().position();
    QTest::qWait(800);
    QCOMPARE(fixture.text(), QStringLiteral("1. a\n7. b\n9. c"));
    QCOMPARE(body.layout()->preeditAreaText(), QStringLiteral("\u3042"));
    QCOMPARE(edit->textCursor().position(), position);
    QVERIFY(edit->hasFocus());

    QInputMethodEvent commit;
    commit.setCommitString(QStringLiteral("\u3042"));
    QCoreApplication::sendEvent(edit, &commit);
    QCOMPARE(fixture.text(), QStringLiteral("1. a\n7. b\u3042\n9. c"));
    QTest::qWait(200);
    QCOMPARE(fixture.text(), QStringLiteral("1. a\n7. b\u3042\n9. c"));
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("1. a\n2. b\u3042\n3. c"), 5000);
    QCOMPARE(body.layout()->preeditAreaText(), QString());
    QCOMPARE(edit->textCursor().positionInBlock(), 5);
  }
  {
    Fixture fixture(QStringLiteral("1. a\n8. b"), 1, -1, makeListSourceConfig());
    fixture.waitForFreshListAst();
    replaceTableSource(*fixture.editor(), 1, 0, 1, QStringLiteral("7"));
    fixture.edit()->setReadOnly(true);
    QTest::qWait(800);
    QCOMPARE(fixture.text(), QStringLiteral("1. a\n7. b"));
    fixture.edit()->setReadOnly(false);
    fixture.moveTo(0);
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("1. a\n2. b"), 5000);
  }
}

void TestMarkdownEditor::testListAndTableSourceFormatting() {
  const QString source = QStringLiteral("9. a\n9. b\n\n   | h1 | header2 |\n"
                                        "   | --- | --- |\n   | a | b |\n");
  const QString aligned = QStringLiteral("9. a\n10. new\n11. b\n\n    | h1  | header2 |\n"
                                         "    | --- | ------- |\n    | z   | b       |\n");
  for (int disabledMode : {0, 1, 2}) {
    auto config = makeListSourceConfig(true, true);
    Fixture fixture(source, 1, -1, config);
    fixture.waitForFreshListAst();
    auto doc = fixture.editor()->document();
    QTextCursor cursor(doc);
    cursor.beginEditBlock();
    cursor.setPosition(tableSourcePosition(doc, 5, 5));
    cursor.setPosition(cursor.position() + 1, QTextCursor::KeepAnchor);
    cursor.insertText(QStringLiteral("z"));
    cursor.setPosition(tableSourcePosition(doc, 1, 0));
    cursor.insertText(QStringLiteral("10. new\n"));
    cursor.endEditBlock();
    const QString authored = fixture.text();
    fixture.moveTo(1);
    if (disabledMode != 0) {
      QTest::qWait(200);
      if (disabledMode == 1) {
        config->m_autoFormatTableSourceEnabled = false;
      } else {
        config->m_autoNumberOrderedListsEnabled = false;
      }
      fixture.editor()->setConfig(config);
    }
    QString expected = aligned;
    if (disabledMode == 1) {
      expected = QStringLiteral("9. a\n10. new\n11. b\n\n    | h1 | header2 |\n"
                                "    | --- | --- |\n    | z | b |\n");
    } else if (disabledMode == 2) {
      expected = QStringLiteral("9. a\n10. new\n9. b\n\n   | h1  | header2 |\n"
                                "   | --- | ------- |\n   | z   | b       |\n");
    }
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), expected, 5000);
    fixture.waitForFreshListAst();
    // Exact source, including the four-column container, keeps this a table
    // inside b rather than accidentally turning it into a top-level/code block.
    // Alignment intentionally rewrites delimiter-cell source in the XML tree.
    verifyListStructurePreserved(authored, fixture.text(), {}, false);
    const int undoSteps = doc->availableUndoSteps();
    const int redoSteps = doc->availableRedoSteps();
    const auto savedCursor = fixture.edit()->textCursor();
    QTest::qWait(800);
    QCOMPARE(fixture.text(), expected);
    QCOMPARE(doc->availableUndoSteps(), undoSteps);
    QCOMPARE(doc->availableRedoSteps(), redoSteps);
    QCOMPARE(fixture.edit()->textCursor().position(), savedCursor.position());
    QCOMPARE(fixture.edit()->textCursor().anchor(), savedCursor.anchor());
  }
  {
    // Disjoint plans share one undo transaction rather than competing schedulers.
    const QString prefix = QStringLiteral("1. a\n8. b\n\nseparate\n\n");
    Fixture fixture(prefix + c_tableSource, 0, -1, makeListSourceConfig(true, true));
    fixture.waitForFreshListAst();
    auto doc = fixture.editor()->document();
    QTextCursor cursor(doc);
    cursor.beginEditBlock();
    cursor.setPosition(tableSourcePosition(doc, 7, 2));
    cursor.setPosition(cursor.position() + 1, QTextCursor::KeepAnchor);
    cursor.insertText(QStringLiteral("z"));
    cursor.setPosition(tableSourcePosition(doc, 1, 0));
    cursor.setPosition(cursor.position() + 1, QTextCursor::KeepAnchor);
    cursor.insertText(QStringLiteral("7"));
    cursor.endEditBlock();
    const QString expected = QStringLiteral("1. a\n2. b\n\nseparate\n\n") + c_tableSourceAligned;
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), expected, 5000);
    fixture.edit()->undo();
    QCOMPARE(fixture.text(), prefix + c_tableSource);
    fixture.edit()->redo();
    QCOMPARE(fixture.text(), expected);
    QTest::qWait(800);
    QCOMPARE(fixture.text(), expected);
  }
}

void TestMarkdownEditor::testListAutoNumberStaleWorker() {
  QString source;
  for (int i = 0; i < 1500; ++i) {
    source += QStringLiteral("1. item%1\n").arg(i);
  }
  source.chop(1);
  const QString inserted = QStringLiteral("1. new\n");
  QString withInsertion = QStringLiteral("1. item0\n2. new\n");
  for (int i = 1; i < 1500; ++i) {
    withInsertion += QStringLiteral("%1. item%2\n").arg(i + 2).arg(i);
  }
  withInsertion.chop(1);

  // Schedule a competing consumer operation around the idle boundary. The
  // contract is the final source, not whether a particular machine has already
  // started/finished the worker when this event is delivered.
  for (int action : {0, 1, 2}) {
    auto config = makeListSourceConfig();
    Fixture fixture(source, 0, -1, config);
    fixture.waitForFreshListAst();
    auto doc = fixture.editor()->document();
    replaceTableSource(*fixture.editor(), 1, 0, 0, inserted);
    bool delivered = false;
    QString allowedAtDisable;
    bool loadedUndoAvailable = false;
    const QString replacement = QStringLiteral("7. replacement\n2. stays authored");
    QTimer::singleShot(500, fixture.editor(), [&]() {
      if (action == 0) {
        replaceTableSource(*fixture.editor(), 1500, 0, doc->findBlockByNumber(1500).text().size(),
                           QStringLiteral("7. item1499 changed"));
      } else if (action == 1) {
        fixture.editor()->setText(replacement);
        loadedUndoAvailable = doc->isUndoAvailable();
      } else {
        config->m_autoNumberOrderedListsEnabled = false;
        fixture.editor()->setConfig(config);
        allowedAtDisable = fixture.text();
      }
      delivered = true;
    });
    QTRY_VERIFY_WITH_TIMEOUT(delivered, 5000);
    if (action == 0) {
      QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), withInsertion + QStringLiteral(" changed"), 5000);
      // The final authored edit and any formatter step remain replayable.
      const QString settled = fixture.text();
      doc->undo();
      const QString undone = fixture.text();
      QVERIFY(undone != settled);
      QVERIFY(doc->isRedoAvailable());
      const int redoSteps = doc->availableRedoSteps();
      QTest::qWait(800);
      QCOMPARE(fixture.text(), undone);
      QCOMPARE(doc->availableRedoSteps(), redoSteps);
      doc->redo();
      QCOMPARE(fixture.text(), settled);
    } else if (action == 1) {
      fixture.waitForFreshListAst();
      QTest::qWait(800);
      QCOMPARE(fixture.text(), replacement);
      QVERIFY(!doc->isModified());
      QCOMPARE(doc->isUndoAvailable(), loadedUndoAvailable);
      QVERIFY(!doc->isRedoAvailable());
      // The new epoch remains usable after an old completion has been discarded.
      replaceTableSource(*fixture.editor(), 1, 0, 1, QStringLiteral("4"));
      QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("7. replacement\n8. stays authored"),
                                5000);
      fixture.edit()->undo();
      QCOMPARE(fixture.text(), replacement);
    } else {
      const int undoSteps = doc->availableUndoSteps();
      QTest::qWait(800);
      QCOMPARE(fixture.text(), allowedAtDisable);
      QCOMPARE(doc->availableUndoSteps(), undoSteps);
      // Config application may put Qt format commands above the source edit.
      int undos = 0;
      do {
        QVERIFY(doc->isUndoAvailable());
        doc->undo();
        ++undos;
      } while (fixture.text() == allowedAtDisable && undos < 8);
      QVERIFY(fixture.text() != allowedAtDisable);
      while (undos-- > 0) {
        QVERIFY(doc->isRedoAvailable());
        doc->redo();
      }
      QCOMPARE(fixture.text(), allowedAtDisable);
    }
  }
  {
    auto closing = std::make_unique<Fixture>(source, 0, -1, makeListSourceConfig());
    closing->waitForFreshListAst();
    replaceTableSource(*closing->editor(), 1, 0, 0, inserted);
    bool closed = false;
    QObject lifetime;
    QTimer::singleShot(500, &lifetime, [&]() {
      closing.reset();
      closed = true;
    });
    QTRY_VERIFY_WITH_TIMEOUT(closed, 5000);
    Fixture successor(QStringLiteral("4. a\n9. b"), 0, -1, makeListSourceConfig());
    successor.waitForFreshListAst();
    replaceTableSource(*successor.editor(), 1, 0, 1, QStringLiteral("7"));
    QTRY_COMPARE_WITH_TIMEOUT(successor.text(), QStringLiteral("4. a\n5. b"), 5000);
    successor.edit()->undo();
    QCOMPARE(successor.text(), QStringLiteral("4. a\n9. b"));
  }
}

namespace {
const QColor c_listGuideColor(QStringLiteral("#ed00a8"));
const QColor c_listActiveColor(QStringLiteral("#a4efd0"));
const QColor c_listSelectionColor(QStringLiteral("#315cb7"));
const QColor c_listCursorLineColor(QStringLiteral("#e7cc74"));
const QColor c_listSyntaxColor(QStringLiteral("#efb572"));

QSharedPointer<MarkdownEditorConfig>
makeListDecorationConfig(const QColor &p_guide = c_listGuideColor,
                         const QColor &p_active = c_listActiveColor,
                         const QColor &p_cursorLine = QColor(), int p_fontSize = 12) {
  QJsonObject styles;
  styles.insert(
      QStringLiteral("Text"),
      QJsonObject{{QStringLiteral("font-family"), QStringLiteral("Arial")},
                  {QStringLiteral("font-size"), p_fontSize},
                  {QStringLiteral("text-color"), QStringLiteral("#202020")},
                  {QStringLiteral("selected-text-color"), QStringLiteral("#ffffff")},
                  {QStringLiteral("selected-background-color"), c_listSelectionColor.name()},
                  {QStringLiteral("background-color"), QStringLiteral("#ffffff")}});
  styles.insert(QStringLiteral("SelectedText"),
                QJsonObject{{QStringLiteral("text-color"), QStringLiteral("#ffffff")},
                            {QStringLiteral("background-color"), c_listSelectionColor.name()}});
  if (p_cursorLine.isValid()) {
    styles.insert(QStringLiteral("CursorLine"),
                  QJsonObject{{QStringLiteral("background-color"), p_cursorLine.name()}});
  }
  QJsonObject markdownStyles;
  if (p_guide.isValid()) {
    markdownStyles.insert(QStringLiteral("ListItemGuide"),
                          QJsonObject{{QStringLiteral("text-color"), p_guide.name()}});
  }
  if (p_active.isValid()) {
    markdownStyles.insert(QStringLiteral("ActiveListItem"),
                          QJsonObject{{QStringLiteral("background-color"), p_active.name()}});
  }
  const QJsonObject json{
      {QStringLiteral("metadata"),
       QJsonObject{{QStringLiteral("type"), QStringLiteral("vtextedit")}}},
      {QStringLiteral("editor-styles"), styles},
      {QStringLiteral("markdown-editor-styles"), markdownStyles},
      {QStringLiteral("markdown-syntax-styles"),
       QJsonObject{{QStringLiteral("CODE"),
                    QJsonObject{{QStringLiteral("background-color"), c_listSyntaxColor.name()}}}}}};
  auto textConfig = QSharedPointer<TextEditorConfig>::create();
  textConfig->m_theme = Theme::createThemeFromContent(
      QString::fromUtf8(QJsonDocument(json).toJson(QJsonDocument::Compact)));
  Q_ASSERT(textConfig->m_theme);
  textConfig->m_inputMode = InputMode::NormalMode;
  textConfig->m_lineNumberType = VTextEditor::LineNumberType::None;
  auto config = QSharedPointer<MarkdownEditorConfig>::create(textConfig);
  config->m_inplacePreviewSources = MarkdownEditorConfig::NoInplacePreview;
  config->m_autoFoldPreviewedBlocksEnabled = false;
  config->m_autoNumberOrderedListsEnabled = false;
  config->m_autoFormatTableSourceEnabled = false;
  return config;
}

void showListDecorationFixture(Fixture &p_fixture, const QSize &p_size = QSize(640, 480)) {
  p_fixture.editor()->setSpellCheckEnabled(false);
  p_fixture.editor()->resize(p_size);
  p_fixture.editor()->show();
  QVERIFY(QTest::qWaitForWindowExposed(p_fixture.editor()));
  p_fixture.editor()->activateWindow();
  p_fixture.edit()->setFocus();
  QTRY_VERIFY_WITH_TIMEOUT(p_fixture.edit()->hasFocus(), 5000);
  p_fixture.waitForFreshListAst();
  QTest::qWait(50);
  QCoreApplication::processEvents();
}

// Coordinates remain document-local even when the image represents a clipped
// viewport or has a different device pixel ratio. No internal layout access.
struct ListDecorationRaster {
  QImage m_image;
  QRectF m_clip;
  qreal m_dpr = 1;
};

ListDecorationRaster renderListDecorations(Fixture &p_fixture, qreal p_dpr = 1,
                                           QRectF p_clip = QRectF(), bool p_selections = false) {
  auto doc = p_fixture.editor()->document();
  auto layout = doc->documentLayout();
  if (p_clip.isNull()) {
    const auto size = layout->documentSize();
    p_clip = QRectF(0, 0, qMax(size.width(), doc->pageSize().width()), size.height() + 16);
  }
  ListDecorationRaster result;
  result.m_clip = p_clip;
  result.m_dpr = p_dpr;
  result.m_image = QImage(qCeil(p_clip.width() * p_dpr), qCeil(p_clip.height() * p_dpr),
                          QImage::Format_ARGB32_Premultiplied);
  result.m_image.setDevicePixelRatio(p_dpr);
  result.m_image.fill(Qt::white);
  QPainter painter(&result.m_image);
  painter.translate(-p_clip.topLeft());
  painter.setClipRect(p_clip);
  QAbstractTextDocumentLayout::PaintContext context;
  context.clip = p_clip;
  context.palette = p_fixture.edit()->palette();
  // Most checks deliberately inspect the underlay without a selection. The
  // precedence checks pass the editor's real extra selections and selection.
  if (p_selections) {
    for (const auto &extra : p_fixture.edit()->extraSelections()) {
      QAbstractTextDocumentLayout::Selection selection;
      selection.cursor = extra.cursor;
      selection.format = extra.format;
      context.selections.append(selection);
    }
    if (p_fixture.edit()->textCursor().hasSelection()) {
      QAbstractTextDocumentLayout::Selection selection;
      selection.cursor = p_fixture.edit()->textCursor();
      selection.format.setForeground(context.palette.brush(QPalette::HighlightedText));
      selection.format.setBackground(context.palette.brush(QPalette::Highlight));
      context.selections.append(selection);
    }
  }
  layout->draw(&painter, context);
  return result;
}

QRect listDecorationPixels(const ListDecorationRaster &p_raster, QRectF p_rect = QRectF()) {
  if (p_rect.isNull()) {
    return p_raster.m_image.rect();
  }
  p_rect = p_rect.intersected(p_raster.m_clip);
  if (p_rect.isEmpty()) {
    return QRect();
  }
  p_rect.translate(-p_raster.m_clip.topLeft());
  return QRect(QPoint(qCeil(p_rect.left() * p_raster.m_dpr), qCeil(p_rect.top() * p_raster.m_dpr)),
               QPoint(qCeil(p_rect.right() * p_raster.m_dpr) - 1,
                      qCeil(p_rect.bottom() * p_raster.m_dpr) - 1))
      .intersected(p_raster.m_image.rect());
}

int listDecorationColorCount(const ListDecorationRaster &p_raster, const QColor &p_color,
                             const QRectF &p_rect = QRectF()) {
  const auto pixels = listDecorationPixels(p_raster, p_rect);
  int count = 0;
  for (int y = pixels.top(); !pixels.isEmpty() && y <= pixels.bottom(); ++y) {
    for (int x = pixels.left(); x <= pixels.right(); ++x) {
      count += p_raster.m_image.pixelColor(x, y) == p_color;
    }
  }
  return count;
}

QRectF listDecorationColorBounds(const ListDecorationRaster &p_raster, const QColor &p_color) {
  QRect bounds;
  for (int y = 0; y < p_raster.m_image.height(); ++y) {
    for (int x = 0; x < p_raster.m_image.width(); ++x) {
      if (p_raster.m_image.pixelColor(x, y) == p_color) {
        bounds |= QRect(x, y, 1, 1);
      }
    }
  }
  if (bounds.isEmpty()) {
    return QRectF();
  }
  return QRectF(bounds.x() / p_raster.m_dpr, bounds.y() / p_raster.m_dpr,
                bounds.width() / p_raster.m_dpr, bounds.height() / p_raster.m_dpr)
      .translated(p_raster.m_clip.topLeft());
}

QRectF listDecorationLineBand(Fixture &p_fixture, int p_block, int p_line = 0) {
  auto doc = p_fixture.editor()->document();
  const auto block = doc->findBlockByNumber(p_block);
  const auto line = block.layout()->lineAt(p_line);
  return QRectF(0, doc->documentLayout()->blockBoundingRect(block).top() + line.y(),
                qMax(doc->pageSize().width(), doc->documentLayout()->documentSize().width()),
                line.height());
}

qreal listDecorationMarkerX(Fixture &p_fixture, int p_block, int p_start, int p_end) {
  const auto block = p_fixture.editor()->document()->findBlockByNumber(p_block);
  const auto line = block.layout()->lineForTextPosition(p_start);
  return (line.cursorToX(p_start) + line.cursorToX(p_end)) / 2;
}

void verifyListGuideBand(const ListDecorationRaster &p_raster, qreal p_x, const QRectF &p_band,
                         bool p_present, const QColor &p_color = c_listGuideColor) {
  // Exactly one physical pixel of horizontal tolerance, independent of DPR.
  const int center = qFloor((p_x - p_raster.m_clip.left()) * p_raster.m_dpr);
  const auto band = listDecorationPixels(p_raster, p_band.adjusted(0, 1, 0, -1));
  QVERIFY(!band.isEmpty());
  for (int y : {band.top(), band.center().y(), band.bottom()}) {
    int count = 0;
    for (int x = qMax(0, center - 1); x <= qMin(center + 1, p_raster.m_image.width() - 1); ++x) {
      count += p_raster.m_image.pixelColor(x, y) == p_color;
    }
    if (p_present) {
      QVERIFY2(count == 1,
               qPrintable(QStringLiteral("hairline count %1 at x=%2 y=%3 bandTop=%4 DPR=%5")
                              .arg(count)
                              .arg(p_x)
                              .arg(y)
                              .arg(p_band.top())
                              .arg(p_raster.m_dpr)));
    } else {
      QCOMPARE(count, 0);
    }
  }
}

void verifyListActiveRow(Fixture &p_fixture, const ListDecorationRaster &p_raster, int p_block,
                         bool p_present, const QColor &p_color = c_listActiveColor) {
  const auto band = listDecorationLineBand(p_fixture, p_block);
  // Well inside the content edge, away from this fixture's short source text.
  const qreal x = band.width() - p_fixture.editor()->document()->documentMargin() - 24;
  const int px = qFloor((x - p_raster.m_clip.left()) * p_raster.m_dpr);
  const int py = qFloor((band.center().y() - p_raster.m_clip.top()) * p_raster.m_dpr);
  QVERIFY(p_raster.m_image.rect().contains(px, py));
  QCOMPARE(p_raster.m_image.pixelColor(px, py) == p_color, p_present);
}

void verifyListInkPreserved(const ListDecorationRaster &p_plain,
                            const ListDecorationRaster &p_guided) {
  QCOMPARE(p_plain.m_image.size(), p_guided.m_image.size());
  QCOMPARE(p_plain.m_clip, p_guided.m_clip);
  int ink = 0;
  for (int y = 0; y < p_plain.m_image.height(); ++y) {
    for (int x = 0; x < p_plain.m_image.width(); ++x) {
      const auto pixel = p_plain.m_image.pixel(x, y);
      if (pixel != qRgb(255, 255, 255)) {
        ++ink;
        QVERIFY2(pixel == p_guided.m_image.pixel(x, y),
                 qPrintable(QStringLiteral("guide altered glyph pixel (%1, %2)").arg(x).arg(y)));
      }
    }
  }
  QVERIFY(ink > 0);
}

QVector<QRectF> listDecorationBlockRects(Fixture &p_fixture) {
  QVector<QRectF> result;
  auto doc = p_fixture.editor()->document();
  for (auto block = doc->firstBlock(); block.isValid(); block = block.next()) {
    result.append(doc->documentLayout()->blockBoundingRect(block));
  }
  return result;
}

QSharedPointer<PreviewItem> makeListDecorationPreview(QTextDocument *p_doc, int p_block,
                                                      int p_height) {
  const auto block = p_doc->findBlockByNumber(p_block);
  auto item = QSharedPointer<PreviewItem>::create();
  item->m_blockNumber = p_block;
  item->m_blockPos = block.position();
  item->m_startPos = block.position();
  item->m_endPos = block.position() + qMax(1, block.length() - 1);
  item->m_isBlockwise = true;
  item->m_name = QStringLiteral("list_decoration_preview_%1_%2").arg(p_block).arg(p_height);
  item->m_image = QPixmap(120, p_height);
  item->m_image.fill(Qt::transparent);
  // Transparent interior makes a misplaced guide observable even though image
  // painting itself follows the guide pass. The border locates the reservation.
  QPainter painter(&item->m_image);
  painter.fillRect(0, 0, 120, 2, Qt::red);
  painter.fillRect(0, p_height - 2, 120, 2, Qt::red);
  painter.fillRect(0, 0, 2, p_height, Qt::red);
  painter.fillRect(118, 0, 2, p_height, Qt::red);
  return item;
}
} // namespace

void TestMarkdownEditor::testListItemGuides() {
  // This slot uses no active color and can run before active tint is implemented.
  const QString source = QStringLiteral("1. parent\n   continuation\n   - child\n"
                                        "     child text\n2. sibling\n\noutside");
  Fixture fixture(source, 1, -1, makeListDecorationConfig(c_listGuideColor, QColor()));
  showListDecorationFixture(fixture);
  const qreal parentX = listDecorationMarkerX(fixture, 0, 0, 2);
  const qreal childX = listDecorationMarkerX(fixture, 2, 3, 4);
  for (qreal dpr : {1.0, 2.0}) {
    const auto raster = renderListDecorations(fixture, dpr);
    for (int block : {1, 2, 3}) {
      verifyListGuideBand(raster, parentX, listDecorationLineBand(fixture, block), true);
    }
    verifyListGuideBand(raster, childX, listDecorationLineBand(fixture, 1), false);
    verifyListGuideBand(raster, childX, listDecorationLineBand(fixture, 2), false);
    verifyListGuideBand(raster, childX, listDecorationLineBand(fixture, 3), true);
    for (int block : {4, 6}) {
      QCOMPARE(listDecorationColorCount(raster, c_listGuideColor,
                                        listDecorationLineBand(fixture, block)),
               0);
    }
  }
  QCOMPARE(fixture.text(), source);

  {
    Fixture single(QStringLiteral("- only"), 0, -1,
                   makeListDecorationConfig(c_listGuideColor, QColor()));
    showListDecorationFixture(single);
    QCOMPARE(listDecorationColorCount(renderListDecorations(single), c_listGuideColor), 0);
  }
  {
    Fixture markers(QStringLiteral("9) parent\n   continuation\n\n- [x] task\n"
                                   "  continuation\n\noutside"),
                    0, -1, makeListDecorationConfig(c_listGuideColor, QColor()));
    showListDecorationFixture(markers);
    const auto raster = renderListDecorations(markers, 2);
    verifyListGuideBand(raster, listDecorationMarkerX(markers, 0, 0, 2),
                        listDecorationLineBand(markers, 1), true);
    verifyListGuideBand(raster, listDecorationMarkerX(markers, 3, 0, 1),
                        listDecorationLineBand(markers, 4), true);
    verifyListGuideBand(raster, listDecorationMarkerX(markers, 3, 2, 5),
                        listDecorationLineBand(markers, 4), false);
  }

  // A quote marker is text, while the following tab is a real whitespace run.
  // Surrogates and bidi text must retain exactly their undecorated glyph pixels.
  const QString quote = QStringLiteral(
      "> - \U0001F600 abc \u05d0\u05d1\n>\t continued abc\n>   - child\n>     tail\n\noutside");
  const QString wrapped = QStringLiteral("- parent\n  ") + QString(220, QLatin1Char('W')) +
                          QStringLiteral("\n\noutside");
  for (const auto &text :
       {quote, QStringLiteral("- parent\nlazy continuation\n\noutside"), wrapped}) {
    Fixture occlusion(text, 1, -1, makeListDecorationConfig(QColor(), QColor()));
    showListDecorationFixture(occlusion, QSize(260, 480));
    const auto rects = listDecorationBlockRects(occlusion);
    const auto plain1 = renderListDecorations(occlusion);
    const auto plain2 = renderListDecorations(occlusion, 2);
    occlusion.editor()->setConfig(makeListDecorationConfig(c_listGuideColor, QColor()));
    occlusion.waitForFreshListAst();
    QCOMPARE(listDecorationBlockRects(occlusion), rects);
    const auto guided1 = renderListDecorations(occlusion);
    const auto guided2 = renderListDecorations(occlusion, 2);
    verifyListInkPreserved(plain1, guided1);
    verifyListInkPreserved(plain2, guided2);
    const qreal x =
        listDecorationMarkerX(occlusion, 0, text == quote ? 2 : 0, text == quote ? 3 : 1);
    if (text == quote) {
      verifyListGuideBand(guided2, x, listDecorationLineBand(occlusion, 1), true);
      verifyListGuideBand(guided2, x, listDecorationLineBand(occlusion, 3), true);
    } else if (text == wrapped) {
      const auto layout = occlusion.editor()->document()->findBlockByNumber(1).layout();
      QVERIFY(layout->lineCount() > 2);
      verifyListGuideBand(guided2, x, listDecorationLineBand(occlusion, 1), true);
      for (int line = 1; line < layout->lineCount(); ++line) {
        verifyListGuideBand(guided2, x, listDecorationLineBand(occlusion, 1, line), false);
      }
    } else {
      verifyListGuideBand(guided1, x, listDecorationLineBand(occlusion, 1), false);
      verifyListGuideBand(guided2, x, listDecorationLineBand(occlusion, 1), false);
    }
    QCOMPARE(occlusion.text(), text);
  }

  QString longItem = QStringLiteral("- parent\n");
  for (int i = 0; i < 70; ++i) {
    longItem += QStringLiteral("  continuation %1 with enough words to wrap on resize\n").arg(i);
  }
  longItem += QStringLiteral("\noutside");
  Fixture scrolled(longItem, 22, -1, makeListDecorationConfig(c_listGuideColor, QColor()));
  showListDecorationFixture(scrolled, QSize(460, 260));
  for (int zoom : {0, 2, 0}) {
    scrolled.editor()->resize(zoom == 2 ? 300 : 460, 260);
    scrolled.editor()->zoom(zoom);
    QCoreApplication::processEvents();
    scrolled.moveTo(22);
    TextEditUtils::scrollBlockInPage(scrolled.edit(), 20, TextEditUtils::PagePosition::Top);
    QCoreApplication::processEvents();
    const int first = TextEditUtils::firstVisibleBlock(scrolled.edit()).blockNumber();
    QVERIFY(first > 0);
    const QRectF clip(0, TextEditUtils::contentOffsetAtTop(scrolled.edit()),
                      scrolled.edit()->viewport()->width(), scrolled.edit()->viewport()->height());
    QVERIFY(listDecorationLineBand(scrolled, 0).bottom() < clip.top());
    const qreal x = listDecorationMarkerX(scrolled, 0, 0, 1);
    for (qreal dpr : {1.0, 2.0}) {
      const auto raster = renderListDecorations(scrolled, dpr, clip);
      verifyListGuideBand(raster, x, listDecorationLineBand(scrolled, first + 1), true);
    }
    auto doc = scrolled.editor()->document();
    const auto block = doc->findBlockByNumber(first + 1);
    const auto line = block.layout()->lineAt(0);
    const QPointF point(line.cursorToX(5),
                        listDecorationLineBand(scrolled, first + 1).center().y());
    QCOMPARE(doc->documentLayout()->hitTest(point, Qt::FuzzyHit), block.position() + 5);
    QCOMPARE(scrolled.text(), longItem);
  }
}

void TestMarkdownEditor::testListItemActiveBackground() {
  const QString source = QStringLiteral("1. parent\n   continuation\n   - child\n"
                                        "     child text\n2. sibling\n\noutside");
  Fixture fixture(source, 1, -1, makeListDecorationConfig());
  showListDecorationFixture(fixture);
  auto verifyScope = [&](const QList<int> &rows) {
    const auto raster = renderListDecorations(fixture);
    for (int block : {0, 1, 2, 3, 4, 6}) {
      verifyListActiveRow(fixture, raster, block, rows.contains(block));
    }
  };
  verifyScope({0, 1, 2, 3});
  fixture.moveTo(3);
  verifyScope({2, 3});
  fixture.moveTo(4);
  verifyScope({4});
  fixture.moveTo(6);
  verifyScope({});
  fixture.select(1, 3, 3, 5);
  verifyScope({2, 3});
  fixture.select(3, 5, 1, 3);
  verifyScope({0, 1, 2, 3});
  fixture.edit()->setOverriddenSelection(
      fixture.editor()->document()->findBlockByNumber(3).position(), fixture.blockEnd(3));
  verifyScope({0, 1, 2, 3});
  fixture.edit()->clearOverriddenSelection();
  QCOMPARE(fixture.text(), source);

  {
    Fixture sameLine(QStringLiteral("- - child\n    child text\n\n  outer tail\n\noutside"), 0, 1,
                     makeListDecorationConfig());
    showListDecorationFixture(sameLine);
    auto raster = renderListDecorations(sameLine);
    for (int block : {0, 1, 2, 3}) {
      verifyListActiveRow(sameLine, raster, block, true);
    }
    sameLine.select(0, 4, 0, 4);
    raster = renderListDecorations(sameLine);
    verifyListActiveRow(sameLine, raster, 0, true);
    verifyListActiveRow(sameLine, raster, 1, true);
    verifyListActiveRow(sameLine, raster, 3, false);
    sameLine.select(0, 4, 0, 1);
    verifyListActiveRow(sameLine, renderListDecorations(sameLine), 3, true);
    sameLine.select(0, 1, 0, 4);
    verifyListActiveRow(sameLine, renderListDecorations(sameLine), 3, false);
  }
  {
    Fixture indented(QStringLiteral("  - parent\n    body\n\noutside"), 0, 0,
                     makeListDecorationConfig());
    showListDecorationFixture(indented);
    QCOMPARE(listDecorationColorCount(renderListDecorations(indented), c_listActiveColor), 0);
    indented.select(0, 2, 0, 2);
    verifyListActiveRow(indented, renderListDecorations(indented), 1, true);
  }
  for (const auto &source : {QStringLiteral("- parent\nlazy continuation\n\noutside"),
                             QStringLiteral("- parent\n\n  continuation\n\noutside")}) {
    Fixture owned(source, 0, -1, makeListDecorationConfig());
    showListDecorationFixture(owned);
    const auto raster = renderListDecorations(owned, 2);
    verifyListActiveRow(owned, raster, 1, true); // Lazy text or an ITEM-owned blank row.
    verifyListActiveRow(owned, raster, owned.editor()->document()->blockCount() - 1, false);
  }
  {
    Fixture wrapped(QStringLiteral("- parent\n  ") + QString(180, QLatin1Char('W')), 1, -1,
                    makeListDecorationConfig());
    showListDecorationFixture(wrapped, QSize(260, 480));
    const auto layout = wrapped.editor()->document()->findBlockByNumber(1).layout();
    QVERIFY(layout->lineCount() > 2);
    const auto raster = renderListDecorations(wrapped, 2);
    for (int line = 0; line < layout->lineCount(); ++line) {
      QVERIFY(listDecorationColorCount(raster, c_listActiveColor,
                                       listDecorationLineBand(wrapped, 1, line)) > 0);
    }
  }
}

void TestMarkdownEditor::testListItemDecorationsFreshness() {
  {
    Fixture typing(QStringLiteral("- parent\n  before\n  after\n- sibling\n"
                                  "  typing\n  untouched\n\noutside"),
                   4, -1, makeListDecorationConfig());
    showListDecorationFixture(typing);
    const qreal parentX = listDecorationMarkerX(typing, 0, 0, 1);
    const qreal siblingX = listDecorationMarkerX(typing, 3, 0, 1);
    // Render synchronously after each edit, before another full parse can run.
    // Guides in the untouched item and the active item's untouched rows stay visible.
    for (const auto character : QStringLiteral("xyz")) {
      typing.edit()->insertPlainText(QString(character));
      const auto raster = renderListDecorations(typing);
      for (int block : {1, 2}) {
        verifyListGuideBand(raster, parentX, listDecorationLineBand(typing, block), true);
        verifyListActiveRow(typing, raster, block, false);
      }
      for (int block : {4, 5}) {
        verifyListGuideBand(raster, siblingX, listDecorationLineBand(typing, block), true);
      }
      for (int block : {3, 4, 5}) {
        verifyListActiveRow(typing, raster, block, true);
      }
      verifyListActiveRow(typing, raster, 7, false);
    }
    QCOMPARE(typing.blockText(4), QStringLiteral("  typingxyz"));
  }

  {
    const QString source = QStringLiteral("intro\n\n1. parent\n   body\n   - - child\n"
                                          "       tail\n\n     outer tail\n2. sibling\n"
                                          "   end\n\noutside");
    Fixture stable(source, 2, -1, makeListDecorationConfig());
    showListDecorationFixture(stable);
    const qreal parentX = listDecorationMarkerX(stable, 2, 0, 2);
    const qreal outerX = listDecorationMarkerX(stable, 4, 3, 4);
    const qreal innerX = listDecorationMarkerX(stable, 4, 5, 6);
    const qreal siblingX = listDecorationMarkerX(stable, 8, 0, 2);
    auto verifyStable = [&]() {
      // Lookup must use the same block/column ordering as the cached anchors,
      // including two markers on one line after an edit in a preceding block.
      for (int column : {4, 6}) {
        stable.select(4, column, 4, column);
        for (qreal dpr : {1.0, 2.0}) {
          const auto raster = renderListDecorations(stable, dpr);
          verifyListGuideBand(raster, parentX, listDecorationLineBand(stable, 3), true);
          for (qreal x : {parentX, outerX, innerX}) {
            verifyListGuideBand(raster, x, listDecorationLineBand(stable, 5), true);
          }
          verifyListGuideBand(raster, siblingX, listDecorationLineBand(stable, 9), true);
          verifyListActiveRow(stable, raster, 3, false);
          verifyListActiveRow(stable, raster, 5, true);
          verifyListActiveRow(stable, raster, 7, column == 4);
          verifyListActiveRow(stable, raster, 9, false);
        }
      }
    };
    verifyStable();
    auto doc = stable.editor()->document();
    const QString added = QStringLiteral("xyz\U0001F680");
    for (int block : {0, 2, 3, 7}) {
      QTextCursor edit(doc->findBlockByNumber(block));
      edit.movePosition(QTextCursor::EndOfBlock);
      const int end = edit.position();
      edit.insertText(added);
      verifyStable(); // No event processing or parse between the edit and draw.
      edit.setPosition(end, QTextCursor::KeepAnchor);
      edit.removeSelectedText();
      verifyStable();
    }
    QCOMPARE(stable.text(), source);
    stable.waitForFreshListAst();
    verifyStable();
  }

  const QString source = QStringLiteral("- parent\n  continuation\n\noutside");
  Fixture fixture(source, 1, -1, makeListDecorationConfig());
  showListDecorationFixture(fixture);
  auto doc = fixture.editor()->document();
  auto verifyAbsent = [&]() {
    const auto raster = renderListDecorations(fixture);
    QCOMPARE(listDecorationColorCount(raster, c_listGuideColor), 0);
    QCOMPARE(listDecorationColorCount(raster, c_listActiveColor), 0);
  };
  auto verifyRestored = [&]() {
    fixture.moveTo(1);
    const auto raster = renderListDecorations(fixture);
    verifyListGuideBand(raster, listDecorationMarkerX(fixture, 0, 0, 1),
                        listDecorationLineBand(fixture, 1), true);
    verifyListActiveRow(fixture, raster, 1, true);
  };
  verifyRestored();
  QTextCursor edit(doc);
  edit.setPosition(0);
  edit.setPosition(2, QTextCursor::KeepAnchor);
  edit.removeSelectedText();
  // Structural edits may leave stale decoration until the full result replaces it.
  verifyListActiveRow(fixture, renderListDecorations(fixture), 1, true);
  fixture.waitForFreshListAst();
  verifyAbsent();
  doc->undo();
  verifyAbsent();
  fixture.waitForFreshListAst();
  QCOMPARE(fixture.text(), source);
  verifyRestored();
  doc->redo();
  verifyListActiveRow(fixture, renderListDecorations(fixture), 1, true);
  fixture.waitForFreshListAst();
  verifyAbsent();

  edit.setPosition(0);
  edit.insertText(QStringLiteral("- "));
  verifyAbsent(); // The retained result has no list until a new full result arrives.
  fixture.waitForFreshListAst();
  verifyRestored();
  fixture.waitForFreshListAst(); // Matched updateHighlight() re-publication remains visible.
  verifyRestored();

  const auto rects = listDecorationBlockRects(fixture);
  const auto size = doc->documentLayout()->documentSize();
  const int revision = doc->revision();
  const int undoSteps = doc->availableUndoSteps();
  const int redoSteps = doc->availableRedoSteps();
  const bool modified = doc->isModified();
  for (int block : {0, 1, 3, 1, 0, 3}) {
    fixture.moveTo(block);
    renderListDecorations(fixture);
    renderListDecorations(fixture, 2);
  }
  QCoreApplication::processEvents();
  QCOMPARE(fixture.text(), source);
  QCOMPARE(doc->revision(), revision);
  QCOMPARE(doc->availableUndoSteps(), undoSteps);
  QCOMPARE(doc->availableRedoSteps(), redoSteps);
  QCOMPARE(doc->isModified(), modified);
  QCOMPARE(doc->documentLayout()->documentSize(), size);
  QCOMPARE(listDecorationBlockRects(fixture), rects);

  fixture.editor()->setText(QStringLiteral("1. parent\n   continuation\n2. sibling\n   tail"));
  fixture.waitForFreshListAst();
  edit = QTextCursor(doc);
  edit.setPosition(doc->findBlockByNumber(2).position());
  edit.insertText(QStringLiteral("\nabcjdkejj\n\n")); // testListAutoNumberSplit separator.
  fixture.waitForFreshListAst();
  fixture.moveTo(1);
  auto raster = renderListDecorations(fixture);
  verifyListActiveRow(fixture, raster, 1, true);
  verifyListActiveRow(fixture, raster, 3, false);
  QCOMPARE(listDecorationColorCount(raster, c_listGuideColor, listDecorationLineBand(fixture, 3)),
           0);
  fixture.moveTo(6);
  raster = renderListDecorations(fixture);
  verifyListActiveRow(fixture, raster, 0, false);
  verifyListActiveRow(fixture, raster, 5, true);
  verifyListActiveRow(fixture, raster, 6, true);
  verifyListGuideBand(raster, listDecorationMarkerX(fixture, 5, 0, 2),
                      listDecorationLineBand(fixture, 6), true);
  QCOMPARE(fixture.text(), QStringLiteral("1. parent\n   continuation\n\nabcjdkejj\n\n"
                                          "2. sibling\n   tail")); // Numbering is disabled.
  doc->clear();
  fixture.waitForFreshListAst();
  verifyAbsent();
  fixture.editor()->setText(source);
  verifyAbsent();
  fixture.waitForFreshListAst();
  verifyRestored();
}

void TestMarkdownEditor::testListItemDecorationsGeometry() {
  const QString source = QStringLiteral("1. parent \U0001F600 \u05d0\u05d1\n"
                                        "   continuation\n   - child\n     child text\n\noutside");
  Fixture fixture(source, 1, -1, makeListDecorationConfig(QColor(), QColor()));
  showListDecorationFixture(fixture);
  auto doc = fixture.editor()->document();
  const auto rects = listDecorationBlockRects(fixture);
  const auto size = doc->documentLayout()->documentSize();
  const auto cursorRect = fixture.edit()->cursorRect();
  const int cursorPosition = fixture.edit()->textCursor().position();
  const auto body = doc->findBlockByNumber(1);
  const auto line = body.layout()->lineAt(0);
  const QPointF hitPoint(line.cursorToX(5), listDecorationLineBand(fixture, 1).center().y());
  const int hit = doc->documentLayout()->hitTest(hitPoint, Qt::FuzzyHit);
  QCOMPARE(hit, body.position() + 5);
  const QColor otherGuide(QStringLiteral("#004ee8"));
  const QColor otherActive(QStringLiteral("#f0c1e5"));
  const QList<QPair<QColor, QColor>> colors{{c_listGuideColor, QColor()},
                                            {QColor(), c_listActiveColor},
                                            {c_listGuideColor, c_listActiveColor},
                                            {otherGuide, otherActive},
                                            {QColor(), QColor()}};
  for (const auto &colorsForConfig : colors) {
    // A complete new config/theme, not a mutation of TextEditorConfig::defaultTheme().
    fixture.editor()->setConfig(
        makeListDecorationConfig(colorsForConfig.first, colorsForConfig.second));
    fixture.waitForFreshListAst();
    QCoreApplication::processEvents();
    QCOMPARE(listDecorationBlockRects(fixture), rects);
    QCOMPARE(doc->documentLayout()->documentSize(), size);
    QCOMPARE(fixture.edit()->cursorRect(), cursorRect);
    QCOMPARE(fixture.edit()->textCursor().position(), cursorPosition);
    QCOMPARE(doc->documentLayout()->hitTest(hitPoint, Qt::FuzzyHit), hit);
    for (qreal dpr : {1.0, 2.0}) {
      const auto raster = renderListDecorations(fixture, dpr);
      if (colorsForConfig.first.isValid()) {
        verifyListGuideBand(raster, listDecorationMarkerX(fixture, 0, 0, 2),
                            listDecorationLineBand(fixture, 1), true, colorsForConfig.first);
      }
      if (colorsForConfig.second.isValid()) {
        verifyListActiveRow(fixture, raster, 1, true, colorsForConfig.second);
        verifyListActiveRow(fixture, raster, 3, true, colorsForConfig.second);
      }
      for (const auto &oldColor : {c_listGuideColor, otherGuide}) {
        if (oldColor != colorsForConfig.first) {
          QCOMPARE(listDecorationColorCount(raster, oldColor), 0);
        }
      }
      for (const auto &oldColor : {c_listActiveColor, otherActive}) {
        if (oldColor != colorsForConfig.second) {
          QCOMPARE(listDecorationColorCount(raster, oldColor), 0);
        }
      }
    }
    QCOMPARE(fixture.text(), source);
  }

  {
    Fixture precedence(
        QStringLiteral("- parent\n  `code` body\n  tail\n\noutside"), 1, -1,
        makeListDecorationConfig(c_listGuideColor, c_listActiveColor, c_listCursorLineColor));
    showListDecorationFixture(precedence);
    auto raster = renderListDecorations(precedence, 1, QRectF(), true);
    verifyListActiveRow(precedence, raster, 1, true, c_listCursorLineColor);
    verifyListActiveRow(precedence, raster, 2, true);
    precedence.select(1, 9, 1, 13);
    raster = renderListDecorations(precedence, 1, QRectF(), true);
    const auto selectionBand = listDecorationLineBand(precedence, 1);
    QVERIFY(listDecorationColorCount(raster, c_listSelectionColor, selectionBand) > 0);
    // Syntax background survives the tint on a different, non-current source row.
    precedence.moveTo(2);
    raster = renderListDecorations(precedence, 2, QRectF(), true);
    QVERIFY(listDecorationColorCount(raster, c_listSyntaxColor,
                                     listDecorationLineBand(precedence, 1)) > 0);
    verifyListActiveRow(precedence, raster, 1, true);
  }

  QString sourceRows = QStringLiteral("- parent\n");
  for (int i = 0; i < 60; ++i) {
    sourceRows += QStringLiteral("  row %1 with wrapping words and more wrapping words\n").arg(i);
  }
  sourceRows += QStringLiteral("\noutside");
  Fixture scrolled(sourceRows, 25, -1, makeListDecorationConfig());
  showListDecorationFixture(scrolled, QSize(340, 260));
  for (int zoom : {2, 0}) {
    scrolled.editor()->zoom(zoom);
    scrolled.editor()->resize(zoom == 2 ? 280 : 340, 260);
    QCoreApplication::processEvents();
    scrolled.moveTo(25);
    TextEditUtils::scrollBlockInPage(scrolled.edit(), 23, TextEditUtils::PagePosition::Top);
    QCoreApplication::processEvents();
    const int top = TextEditUtils::contentOffsetAtTop(scrolled.edit());
    const int first = TextEditUtils::firstVisibleBlock(scrolled.edit()).blockNumber();
    QVERIFY(first > 0);
    const QRectF clip(0, top, scrolled.edit()->viewport()->width(),
                      scrolled.edit()->viewport()->height());
    const auto raster = renderListDecorations(scrolled, 2, clip);
    const auto band = listDecorationLineBand(scrolled, first + 1);
    verifyListGuideBand(raster, listDecorationMarkerX(scrolled, 0, 0, 1), band, true);
    QVERIFY(listDecorationColorCount(raster, c_listActiveColor, band) > 0);
    const auto enabledRects = listDecorationBlockRects(scrolled);
    const auto enabledCursor = scrolled.edit()->cursorRect();
    // setConfig() applies the theme's font independently of zoom. Keep the
    // presented font identical so this comparison isolates decoration colors.
    const int pointSize = scrolled.editor()->editorFontPointSize();
    scrolled.editor()->setConfig(makeListDecorationConfig(QColor(), QColor(), QColor(), pointSize));
    scrolled.waitForFreshListAst();
    QCOMPARE(listDecorationBlockRects(scrolled), enabledRects);
    QCOMPARE(scrolled.edit()->cursorRect(), enabledCursor);
    QCOMPARE(TextEditUtils::contentOffsetAtTop(scrolled.edit()), top);
    const auto disabled = renderListDecorations(scrolled, 2, clip);
    QCOMPARE(listDecorationColorCount(disabled, c_listGuideColor), 0);
    QCOMPARE(listDecorationColorCount(disabled, c_listActiveColor), 0);
    scrolled.editor()->setConfig(
        makeListDecorationConfig(c_listGuideColor, c_listActiveColor, QColor(), pointSize));
    scrolled.waitForFreshListAst();
    QCOMPARE(scrolled.text(), sourceRows);
  }
}

void TestMarkdownEditor::testListItemDecorationsFoldingAndPreviews() {
  {
    const QString source = QStringLiteral("- parent\n  ```text\n  alpha\n  beta\n  ```\n"
                                          "  after\n\noutside");
    Fixture fixture(source, 2, -1, makeListDecorationConfig());
    showListDecorationFixture(fixture);
    auto doc = fixture.editor()->document();
    const qreal expandedHeight = doc->documentLayout()->documentSize().height();
    const auto expandedRects = listDecorationBlockRects(fixture);
    QVERIFY(fixture.editor()->foldAtCursor());
    QTRY_VERIFY_WITH_TIMEOUT(!doc->findBlockByNumber(2).isVisible(), 5000);
    QVERIFY(!doc->findBlockByNumber(3).isVisible());
    const qreal foldedHeight = doc->documentLayout()->documentSize().height();
    QVERIFY(foldedHeight < expandedHeight);
    QCOMPARE(doc->documentLayout()->blockBoundingRect(doc->findBlockByNumber(2)).height(), 0.0);
    QCOMPARE(doc->documentLayout()->blockBoundingRect(doc->findBlockByNumber(3)).height(), 0.0);
    auto raster = renderListDecorations(fixture);
    verifyListGuideBand(raster, listDecorationMarkerX(fixture, 0, 0, 1),
                        listDecorationLineBand(fixture, 5), true);
    verifyListActiveRow(fixture, raster, 5, true);
    QCOMPARE(doc->documentLayout()->documentSize().height(), foldedHeight);
    QVERIFY(fixture.editor()->unfoldAtCursor());
    QTRY_VERIFY_WITH_TIMEOUT(doc->findBlockByNumber(2).isVisible(), 5000);
    QVERIFY(doc->findBlockByNumber(3).isVisible());
    QCOMPARE(listDecorationBlockRects(fixture), expandedRects);
    QCOMPARE(doc->documentLayout()->documentSize().height(), expandedHeight);
    fixture.moveTo(2);
    raster = renderListDecorations(fixture);
    verifyListActiveRow(fixture, raster, 2, true);

    auto mgr = fixture.editor()->getPreviewMgr();
    mgr->setPreviewEnabled(PreviewData::CodeBlock, true);
    qreal previousAfter = 0;
    for (int height : {60, 130}) {
      mgr->updateCodeBlocks({makeListDecorationPreview(doc, 2, height)});
      QCoreApplication::processEvents();
      raster = renderListDecorations(fixture, 2);
      const auto imageRect = listDecorationColorBounds(raster, Qt::red);
      QVERIFY(!imageRect.isEmpty());
      QVERIFY2(qAbs(imageRect.height() - height) <= 1,
               qPrintable(QStringLiteral("painted height %1, requested %2")
                              .arg(imageRect.height())
                              .arg(height)));
      const qreal x = listDecorationMarkerX(fixture, 0, 0, 1);
      QVERIFY(imageRect.left() <= x && x <= imageRect.right());
      QCOMPARE(listDecorationColorCount(raster, c_listGuideColor, imageRect), 0);
      verifyListGuideBand(raster, x, listDecorationLineBand(fixture, 5), true);
      verifyListActiveRow(fixture, raster, 5, true);
      const qreal after = listDecorationLineBand(fixture, 5).top();
      if (previousAfter > 0) {
        QVERIFY(qAbs(after - previousAfter - 70) <= 1);
      }
      previousAfter = after;
      QCOMPARE(fixture.text(), source);
    }
  }
  {
    // The terminal preview bottom, not the last block's extra padding, ends both decorations.
    Fixture ending(QStringLiteral("- parent\n  body"), 1, -1, makeListDecorationConfig());
    showListDecorationFixture(ending);
    auto doc = ending.editor()->document();
    ending.editor()->getPreviewMgr()->setPreviewEnabled(PreviewData::CodeBlock, true);
    ending.editor()->getPreviewMgr()->updateCodeBlocks({makeListDecorationPreview(doc, 1, 60)});
    QCoreApplication::processEvents();
    const auto raster = renderListDecorations(ending, 2);
    const auto imageRect = listDecorationColorBounds(raster, Qt::red);
    QVERIFY(!imageRect.isEmpty());
    const QRectF below(0, imageRect.bottom() + 1, raster.m_clip.width(),
                       raster.m_clip.bottom() - imageRect.bottom() - 1);
    QCOMPARE(listDecorationColorCount(raster, c_listGuideColor, below), 0);
    QCOMPARE(listDecorationColorCount(raster, c_listActiveColor, below), 0);
  }
  {
    auto config = makeListDecorationConfig();
    config->m_inplacePreviewSources = MarkdownEditorConfig::Table;
    const QString source = QStringLiteral("- parent\n\n  | h1 | h2 |\n  | --- | --- |\n"
                                          "  | a | b |\n\n  tail\n\noutside");
    Fixture table(source, 6, -1, config);
    showListDecorationFixture(table, QSize(680, 560));
    auto widgets = [&]() {
      return table.edit()->viewport()->findChildren<PreviewWidget *>(QString(),
                                                                     Qt::FindDirectChildrenOnly);
    };
    QTRY_COMPARE_WITH_TIMEOUT(widgets().size(), 1, 5000);
    auto widget = widgets().first();
    QTRY_VERIFY_WITH_TIMEOUT(widget->isVisible(), 5000);
    auto sheet = widget->findChild<QTextEdit *>();
    QVERIFY(sheet);
    table.moveTo(6);
    const auto raster = renderListDecorations(table, 2);
    const QRectF widgetRect = QRectF(widget->geometry())
                                  .translated(table.edit()->horizontalScrollBar()->value(),
                                              TextEditUtils::contentOffsetAtTop(table.edit()));
    const qreal x = listDecorationMarkerX(table, 0, 0, 1);
    QVERIFY(widgetRect.left() <= x && x <= widgetRect.right());
    QCOMPARE(listDecorationColorCount(raster, c_listGuideColor, widgetRect), 0);
    verifyListGuideBand(raster, x, listDecorationLineBand(table, 6), true);
    verifyListActiveRow(table, raster, 0, true);
    auto verifyChildSurface = [&]() {
      // The source underlay must not recolor the embedded sheet itself.
      ListDecorationRaster child;
      child.m_image = widget->grab().toImage();
      QVERIFY(!child.m_image.isNull());
      QCOMPARE(listDecorationColorCount(child, c_listActiveColor), 0);
      QCOMPARE(listDecorationColorCount(child, c_listGuideColor), 0);
    };
    verifyChildSurface();
    sheet->setFocus();
    QTRY_VERIFY_WITH_TIMEOUT(table.edit()->isViewportWidgetFocused(), 5000);
    const auto focused = renderListDecorations(table, 2);
    QCOMPARE(listDecorationColorCount(focused, c_listActiveColor), 0);
    verifyListGuideBand(focused, x, listDecorationLineBand(table, 6), true);
    verifyChildSurface();
    table.edit()->setFocus();
    QTRY_VERIFY_WITH_TIMEOUT(table.edit()->hasFocus(), 5000);
    verifyListActiveRow(table, renderListDecorations(table, 2), 0, true);
    QCOMPARE(table.text(), source);
  }
  {
    const QString source =
        QStringLiteral("- parent\n  continuation\n  - child\n    child text\n\noutside");
    Fixture ime(source, 1, -1, makeListDecorationConfig());
    showListDecorationFixture(ime);
    auto doc = ime.editor()->document();
    const QString composition = QStringLiteral("\u3042");
    for (int block : {1, 0}) {
      ime.moveTo(block);
      const int cursor = ime.edit()->textCursor().position();
      QInputMethodEvent preedit(composition, QList<QInputMethodEvent::Attribute>());
      QCoreApplication::sendEvent(ime.edit(), &preedit);
      QCOMPARE(doc->findBlockByNumber(block).layout()->preeditAreaText(), composition);
      // Composition keeps cached ownership; paint omits only its preedit block.
      const auto raster = renderListDecorations(ime, 2);
      const auto band = listDecorationLineBand(ime, block);
      QCOMPARE(listDecorationColorCount(raster, c_listGuideColor, band), 0);
      QCOMPARE(listDecorationColorCount(raster, c_listActiveColor, band), 0);
      const qreal parentX = listDecorationMarkerX(ime, 0, 0, 1);
      if (block == 0) {
        verifyListGuideBand(raster, parentX, listDecorationLineBand(ime, 1), false);
      }
      verifyListGuideBand(raster, listDecorationMarkerX(ime, 2, 2, 3),
                          listDecorationLineBand(ime, 3), true);
      verifyListActiveRow(ime, raster, 3, true);
      QCOMPARE(ime.text(), source);
      QCOMPARE(ime.edit()->textCursor().position(), cursor);
      QCOMPARE(doc->findBlockByNumber(block).layout()->preeditAreaText(), composition);
      QInputMethodEvent cancel;
      QCoreApplication::sendEvent(ime.edit(), &cancel);
      QCOMPARE(doc->findBlockByNumber(block).layout()->preeditAreaText(), QString());
      const auto restored = renderListDecorations(ime, 2);
      verifyListGuideBand(restored, listDecorationMarkerX(ime, 0, 0, 1),
                          listDecorationLineBand(ime, 1), true);
      verifyListActiveRow(ime, restored, block, true);
    }
    ime.moveTo(1);
    QInputMethodEvent preedit(composition, QList<QInputMethodEvent::Attribute>());
    QCoreApplication::sendEvent(ime.edit(), &preedit);
    QInputMethodEvent commit;
    commit.setCommitString(composition);
    QCoreApplication::sendEvent(ime.edit(), &commit);
    verifyListActiveRow(ime, renderListDecorations(ime), 1, true);
    ime.waitForFreshListAst();
    QCOMPARE(ime.blockText(1), QStringLiteral("  continuation\u3042"));
    QCOMPARE(doc->findBlockByNumber(1).layout()->preeditAreaText(), QString());
    verifyListActiveRow(ime, renderListDecorations(ime), 1, true);
  }
}

namespace {
QSharedPointer<MarkdownEditorConfig>
concealEditConfig(bool p_enabled = true,
                  const QColor &p_background = QColor(QStringLiteral("#d7e6ff"))) {
  auto config = makeConcealConfig();
  config->m_textEditorConfig->m_lineNumberType = VTextEditor::LineNumberType::None;
  config->m_textEditorConfig->m_textFoldingEnabled = false;
  const QJsonObject json{
      {QStringLiteral("metadata"),
       QJsonObject{{QStringLiteral("type"), QStringLiteral("vtextedit")}}},
      {QStringLiteral("editor-styles"),
       QJsonObject{{QStringLiteral("Text"),
                    QJsonObject{{QStringLiteral("font-family"), QStringLiteral("Courier New")},
                                {QStringLiteral("font-size"), 14},
                                {QStringLiteral("text-color"), QStringLiteral("#252525")},
                                {QStringLiteral("background-color"), QStringLiteral("#ffffff")}}},
                   {QStringLiteral("ConcealedText"),
                    QJsonObject{{QStringLiteral("text-color"), QStringLiteral("#124aab")},
                                {QStringLiteral("background-color"), p_background.name()}}}}},
      {QStringLiteral("markdown-syntax-styles"),
       QJsonObject{
           {QStringLiteral("LINK"),
            QJsonObject{{QStringLiteral("text-color"), QStringLiteral("#94134a")},
                        {QStringLiteral("background-color"), QStringLiteral("#f5d8c5")}}},
           {QStringLiteral("CODE"),
            QJsonObject{{QStringLiteral("text-color"), QStringLiteral("#175522")},
                        {QStringLiteral("background-color"), QStringLiteral("#ccf0d0")}}}}}};
  config->m_textEditorConfig->m_theme = Theme::createThemeFromContent(
      QString::fromUtf8(QJsonDocument(json).toJson(QJsonDocument::Compact)));
  Q_ASSERT(config->m_textEditorConfig->m_theme);
  if (p_enabled) {
    config->m_concealRules.set(MarkdownConcealElement::LinkUrl);
  }
  return config;
}

QRect concealEditCursorRect(Fixture &p_fixture, int p_position) {
  QTextCursor cursor(p_fixture.editor()->document());
  cursor.setPosition(p_position);
  return p_fixture.edit()->cursorRect(cursor);
}

void concealEditCompareRect(const QRect &p_actual, const QRect &p_expected) {
  QVERIFY(qAbs(p_actual.left() - p_expected.left()) <= 1);
  QVERIFY(qAbs(p_actual.top() - p_expected.top()) <= 1);
  QVERIFY(qAbs(p_actual.right() - p_expected.right()) <= 1);
  QVERIFY(qAbs(p_actual.bottom() - p_expected.bottom()) <= 1);
}

// Interior to the leading quarter of a glyph, never an exact/fuzzy boundary.
QPoint concealEditGlyphPoint(Fixture &p_fixture, int p_position) {
  const auto left = concealEditCursorRect(p_fixture, p_position);
  const auto right = concealEditCursorRect(p_fixture, p_position + 1);
  return QPoint(left.left() + qMax(1, (right.left() - left.left()) / 4), left.center().y());
}

QImage concealEditCrop(const QImage &p_image, const QRect &p_rect) {
  const qreal dpr = p_image.devicePixelRatio();
  // Exclude fractional boundary pixels: rounding outward can sample the next line's caret.
  const QPoint topLeft(qCeil(p_rect.x() * dpr), qCeil(p_rect.y() * dpr));
  const QPoint bottomRight(qFloor((p_rect.x() + p_rect.width()) * dpr) - 1,
                           qFloor((p_rect.y() + p_rect.height()) * dpr) - 1);
  return p_image.copy(QRect(topLeft, bottomRight));
}

QRect concealEditColorBounds(const QImage &p_image, const QColor &p_color) {
  QRect bounds;
  for (int y = 0; y < p_image.height(); ++y) {
    for (int x = 0; x < p_image.width(); ++x) {
      if (p_image.pixelColor(x, y).rgb() == p_color.rgb()) {
        bounds = bounds.united(QRect(x, y, 1, 1));
      }
    }
  }
  return bounds;
}

QRect concealEditInkBounds(const QImage &p_image) {
  QRect bounds;
  for (int y = 0; y < p_image.height(); ++y) {
    for (int x = 0; x < p_image.width(); ++x) {
      // The fixture canvas is white; antialiased text need not contain solid ink pixels.
      if (p_image.pixelColor(x, y).rgb() != qRgb(255, 255, 255)) {
        bounds = bounds.united(QRect(x, y, 1, 1));
      }
    }
  }
  return bounds;
}

void concealEditSaveImage(const QImage &p_image, const QString &p_name) {
  const QString directory = qEnvironmentVariable("VTE_CONCEAL_TEST_IMAGE_DIR");
  if (!directory.isEmpty()) {
    QVERIFY(QDir().mkpath(directory));
    QVERIFY(p_image.save(QDir(directory).filePath(p_name)));
  }
}
} // namespace

void TestMarkdownEditor::testConcealEditingAndGeometry() {
  const QString url = QStringLiteral("abcdefghijklmnopqrstuvwxyz");
  const QString compactUrl = QStringLiteral("abcde\u00b7\u00b7\u00b7opqrstuvwxyz");
  const QString source = QStringLiteral("[x](") + url + QStringLiteral(") tail\noutside");
  const QString compact = QStringLiteral("[x](") + compactUrl + QStringLiteral(") tail\noutside");
  const int start = source.indexOf(url);
  const int hidden = start + 5;

  {
    Fixture reference(compact, -1, -1, concealEditConfig(false));
    waitForConcealPublication(reference);
    renderConcealEditor(reference);
    const auto markerPoint = concealEditGlyphPoint(reference, hidden + 1);
    const auto compactTail =
        concealEditCursorRect(reference, compact.indexOf(QStringLiteral("tail")));
    Fixture revealed(source, -1, -1, concealEditConfig(false));
    waitForConcealPublication(revealed);
    renderConcealEditor(revealed);
    const auto fullTail = concealEditCursorRect(revealed, source.indexOf(QStringLiteral("tail")));
    Fixture fixture(source, -1, -1, concealEditConfig());
    waitForConcealPublication(fixture);
    const auto compactImage = renderConcealEditor(fixture);
    concealEditSaveImage(compactImage, QStringLiteral("conceal-edit-compact.png"));
    auto doc = fixture.editor()->document();
    doc->clearUndoRedoStacks();
    concealEditCompareRect(concealEditCursorRect(fixture, source.indexOf(QStringLiteral("tail"))),
                           compactTail);
    QTest::mouseClick(fixture.edit()->viewport(), Qt::LeftButton, Qt::NoModifier, markerPoint);
    QCOMPARE(fixture.edit()->textCursor().position(), hidden);
    QCOMPARE(fixture.text(), source);
    concealEditCompareRect(concealEditCursorRect(fixture, source.indexOf(QStringLiteral("tail"))),
                           fullTail);
    concealEditSaveImage(renderConcealEditor(fixture), QStringLiteral("conceal-edit-revealed.png"));

    QTest::keyClicks(fixture.edit(), QStringLiteral("UV"), Qt::NoModifier, 0);
    QString inserted = source;
    inserted.insert(hidden, QStringLiteral("UV"));
    QCOMPARE(fixture.text(), inserted);
    QCOMPARE(fixture.edit()->textCursor().position(), hidden + 2);
    QTest::keyClick(fixture.edit(), Qt::Key_Backspace, Qt::NoModifier, 0);
    QString erased = source;
    erased.insert(hidden, QStringLiteral("U"));
    QCOMPARE(fixture.text(), erased);
    QCOMPARE(fixture.edit()->textCursor().position(), hidden + 1);

    // Deletion and the preceding contiguous typing are separate source edits;
    // revealing, parsing and reconcealing must not create intervening commands.
    waitForConcealPublication(fixture);
    QTest::keyClick(fixture.edit(), Qt::Key_Z, Qt::ControlModifier);
    QCOMPARE(fixture.text(), inserted);
    QTest::keyClick(fixture.edit(), Qt::Key_Z, Qt::ControlModifier);
    QCOMPARE(fixture.text(), source);
    QVERIFY(!doc->isUndoAvailable());
    const int redoSteps = doc->availableRedoSteps();
    setConcealCursor(fixture, source.size());
    waitForConcealPublication(fixture);
    QCOMPARE(doc->availableRedoSteps(), redoSteps);
    concealEditCompareRect(concealEditCursorRect(fixture, source.indexOf(QStringLiteral("tail"))),
                           compactTail);
    fixture.edit()->redo();
    QCOMPARE(fixture.text(), inserted);
    fixture.edit()->redo();
    QCOMPARE(fixture.text(), erased);
    QVERIFY(!doc->isRedoAvailable());
    const int undoSteps = doc->availableUndoSteps();
    setConcealCursor(fixture, erased.size());
    waitForConcealPublication(fixture);
    QCOMPARE(doc->availableUndoSteps(), undoSteps);
    concealEditCompareRect(concealEditCursorRect(fixture, erased.indexOf(QStringLiteral("tail"))),
                           compactTail);
  }

  // Prepare both references before the edit. The first geometry assertion is
  // synchronous: no event processing or fresh full parse can repair stale spans.
  {
    const int editPosition = start + 7;
    QString edited = source;
    edited.insert(editPosition, QStringLiteral("Z"));
    QString editedUrl = url;
    editedUrl.insert(editPosition - start, QStringLiteral("Z"));
    QString editedCompact = edited;
    editedCompact.replace(edited.indexOf(editedUrl), editedUrl.size(), compactUrl);
    Fixture fullReference(edited, -1, -1, concealEditConfig(false));
    waitForConcealPublication(fullReference);
    renderConcealEditor(fullReference);
    const auto fullTail =
        concealEditCursorRect(fullReference, edited.indexOf(QStringLiteral("tail")));
    Fixture compactReference(editedCompact, -1, -1, concealEditConfig(false));
    waitForConcealPublication(compactReference);
    renderConcealEditor(compactReference);
    const auto compactTail =
        concealEditCursorRect(compactReference, editedCompact.indexOf(QStringLiteral("tail")));
    Fixture fixture(source, -1, -1, concealEditConfig());
    waitForConcealPublication(fixture);
    renderConcealEditor(fixture);
    auto doc = fixture.editor()->document();
    const int beforeRevision = doc->firstBlock().revision();
    const int outsideRevision = doc->lastBlock().revision();
    setConcealCursor(fixture, editPosition);
    QTest::keyClicks(fixture.edit(), QStringLiteral("Z"), Qt::NoModifier, 0);
    setConcealCursor(fixture, edited.size());
    QCOMPARE(fixture.text(), edited);
    QVERIFY(doc->firstBlock().revision() != beforeRevision);
    QCOMPARE(doc->lastBlock().revision(), outsideRevision);
    concealEditCompareRect(concealEditCursorRect(fixture, edited.indexOf(QStringLiteral("tail"))),
                           fullTail);
    const int editedRevision = doc->firstBlock().revision();
    const int undoSteps = doc->availableUndoSteps();
    waitForConcealPublication(fixture);
    concealEditCompareRect(concealEditCursorRect(fixture, edited.indexOf(QStringLiteral("tail"))),
                           compactTail);
    QCOMPARE(fixture.text(), edited);
    QCOMPARE(doc->firstBlock().revision(), editedRevision);
    QCOMPARE(doc->availableUndoSteps(), undoSteps);
  }

  {
    const QString styledSource =
        QStringLiteral("[x](") + url + QStringLiteral(") `syntax` tail\noutside");
    Fixture fixture(styledSource, -1, -1, concealEditConfig());
    waitForConcealPublication(fixture);
    const auto image = renderConcealEditor(fixture);
    const auto line = concealEditCursorRect(fixture, 0);
    const QRect band(0, line.top(), fixture.edit()->viewport()->width(), line.height());
    const auto baseline = concealEditCrop(image, band);
    const QColor original(QStringLiteral("#d7e6ff"));
    const QColor replacement(QStringLiteral("#f1d1f7"));
    const QColor syntax(QStringLiteral("#f5d8c5"));
    const QColor code(QStringLiteral("#ccf0d0"));
    QVERIFY(!concealEditColorBounds(baseline, original).isEmpty());
    QVERIFY(!concealEditColorBounds(baseline, syntax).isEmpty());
    QVERIFY(!concealEditColorBounds(baseline, code).isEmpty());
    auto doc = fixture.editor()->document();
    const int sourceRevision = doc->firstBlock().revision();
    const int outsideRevision = doc->lastBlock().revision();
    const int undoSteps = doc->availableUndoSteps();
    const int redoSteps = doc->availableRedoSteps();
    const auto tail = concealEditCursorRect(fixture, styledSource.indexOf(QStringLiteral("tail")));
    for (const QColor &background : {replacement, original, replacement, original}) {
      fixture.editor()->getHighlighter()->rehighlight();
      waitForConcealPublication(fixture);
      fixture.editor()->setConfig(concealEditConfig(true, background));
      waitForConcealPublication(fixture);
      const auto rendered = concealEditCrop(renderConcealEditor(fixture), band);
      concealEditCompareRect(
          concealEditCursorRect(fixture, styledSource.indexOf(QStringLiteral("tail"))), tail);
      QVERIFY(!concealEditColorBounds(rendered, background).isEmpty());
      QVERIFY(concealEditColorBounds(rendered, background == original ? replacement : original)
                  .isEmpty());
      QCOMPARE(concealEditColorBounds(rendered, syntax), concealEditColorBounds(baseline, syntax));
      QCOMPARE(concealEditColorBounds(rendered, code), concealEditColorBounds(baseline, code));
      if (background == original) {
        QCOMPARE(rendered, baseline);
      }
      QCOMPARE(fixture.text(), styledSource);
      QCOMPARE(doc->firstBlock().revision(), sourceRevision);
      QCOMPARE(doc->lastBlock().revision(), outsideRevision);
      QCOMPARE(doc->availableUndoSteps(), undoSteps);
      QCOMPARE(doc->availableRedoSteps(), redoSteps);
    }
    // The URL's original syntax format, not the last conceal overlay, returns.
    Fixture reference(styledSource, -1, -1, concealEditConfig(false));
    waitForConcealPublication(reference);
    renderConcealEditor(reference);
    setConcealCursor(fixture, start);
    const auto revealed = concealEditCrop(renderConcealEditor(fixture), band);
    const auto sourceSyntax = concealEditCrop(renderConcealEditor(reference), band);
    QVERIFY(concealEditColorBounds(revealed, original).isEmpty());
    QCOMPARE(concealEditColorBounds(revealed, syntax),
             concealEditColorBounds(sourceSyntax, syntax));
    QCOMPARE(concealEditColorBounds(revealed, code), concealEditColorBounds(sourceSyntax, code));
  }

  {
    const QString secondUrl = url.toUpper();
    QString geometrySource = QStringLiteral("[x](") + url + QStringLiteral(") [y](") + secondUrl +
                             QStringLiteral(") tailWWWW wrapping words and more trailing words "
                                            "to cross several visual lines\n");
    for (int row = 0; row < 24; ++row) {
      geometrySource +=
          QStringLiteral("row%1 WWWW wrapping text\n").arg(row, 2, 10, QLatin1Char('0'));
    }
    geometrySource += QStringLiteral("last WWWW");
    QString geometryCompact = geometrySource;
    geometryCompact.replace(url, compactUrl);
    geometryCompact.replace(secondUrl, compactUrl.toUpper());
    const int removed = geometrySource.size() - geometryCompact.size();
    const int tail = geometrySource.indexOf(QStringLiteral("tailWWWW"));
    const int referenceTail = geometryCompact.indexOf(QStringLiteral("tailWWWW"));
    Fixture reference(geometryCompact, 0, referenceTail, concealEditConfig(false));
    waitForConcealPublication(reference);
    renderConcealEditor(reference);
    Fixture fixture(geometrySource, 0, tail, concealEditConfig());
    waitForConcealPublication(fixture);
    renderConcealEditor(fixture);
    auto verifyTrailingGlyphs = [&](int p_sourcePosition, int p_referencePosition) {
      concealEditCompareRect(concealEditCursorRect(fixture, p_sourcePosition),
                             concealEditCursorRect(reference, p_referencePosition));
      const auto point = concealEditGlyphPoint(reference, p_referencePosition);
      QVERIFY(fixture.edit()->viewport()->rect().contains(point));
      QCOMPARE(reference.edit()->cursorForPosition(point).position(), p_referencePosition);
      QCOMPARE(fixture.edit()->cursorForPosition(point).position(), p_sourcePosition);
      // Start after the caret's column so blinking cannot masquerade as glyph ink.
      const auto left = concealEditCursorRect(reference, p_referencePosition + 1);
      const auto right = concealEditCursorRect(reference, p_referencePosition + 3);
      const QRect glyphBand(left.left(), left.top(), right.left() - left.left(), left.height());
      const auto referenceImage = concealEditCrop(renderConcealEditor(reference), glyphBand);
      const auto actualImage = concealEditCrop(renderConcealEditor(fixture), glyphBand);
      const auto expectedInk = concealEditInkBounds(referenceImage);
      const auto actualInk = concealEditInkBounds(actualImage);
      QVERIFY(!expectedInk.isEmpty());
      QVERIFY(!actualInk.isEmpty());
      concealEditCompareRect(actualInk, expectedInk);
    };
    verifyTrailingGlyphs(tail + 4, referenceTail + 4);
    concealEditCompareRect(fixture.edit()->cursorRect(), reference.edit()->cursorRect());

    // Twenty-five monospace cells keep both three-dot markers clear of wrap
    // boundaries across different font engines (DirectWrite, GDI, FreeType).
    const int cellWidth = concealEditCursorRect(reference, referenceTail + 5).left() -
                          concealEditCursorRect(reference, referenceTail + 4).left();
    for (auto item : {&fixture, &reference}) {
      item->editor()->resize(320, 220);
      item->edit()->setWordWrapMode(QTextOption::WrapAnywhere);
      item->edit()->setLineWrapMode(QTextEdit::FixedPixelWidth);
      item->edit()->setLineWrapColumnOrWidth(25 * cellWidth);
    }
    QCoreApplication::processEvents();
    setConcealCursor(fixture, tail + 4);
    setConcealCursor(reference, referenceTail + 4);
    fixture.edit()->ensureCursorVisible();
    reference.edit()->ensureCursorVisible();
    QVERIFY(fixture.editor()->document()->firstBlock().layout()->lineCount() >= 3);
    QCOMPARE(fixture.editor()->document()->firstBlock().layout()->lineCount(),
             reference.editor()->document()->firstBlock().layout()->lineCount());
    concealEditCompareRect(fixture.edit()->cursorRect(), reference.edit()->cursorRect());
    for (auto key : {Qt::Key_Down, Qt::Key_Up}) {
      QTest::keyClick(fixture.edit(), key);
      QTest::keyClick(reference.edit(), key);
      QCOMPARE(fixture.edit()->textCursor().position(),
               reference.edit()->textCursor().position() + removed);
      concealEditCompareRect(fixture.edit()->cursorRect(), reference.edit()->cursorRect());
    }
    QCOMPARE(fixture.edit()->textCursor().position(), tail + 4);
    QTest::keyClick(fixture.edit(), Qt::Key_End, Qt::ControlModifier);
    QTest::keyClick(reference.edit(), Qt::Key_End, Qt::ControlModifier);
    QCoreApplication::processEvents();
    QCOMPARE(fixture.edit()->textCursor().position(), geometrySource.size());
    QVERIFY(fixture.edit()->verticalScrollBar()->value() > 0);
    concealEditCompareRect(fixture.edit()->cursorRect(), reference.edit()->cursorRect());
    verifyTrailingGlyphs(geometrySource.lastIndexOf(QStringLiteral("WWWW")),
                         geometryCompact.lastIndexOf(QStringLiteral("WWWW")));
    concealEditSaveImage(renderConcealEditor(fixture), QStringLiteral("conceal-edit-scrolled.png"));
    QCOMPARE(fixture.text(), geometrySource);
  }

  {
    const QString composition = QStringLiteral("e\u0301");
    const int insertion = source.indexOf(QStringLiteral("tail")) + 2;
    QString committed = source;
    committed.insert(insertion, composition);
    QString committedCompact = committed;
    committedCompact.replace(url, compactUrl);
    Fixture compactReference(committedCompact, -1, -1, concealEditConfig(false));
    waitForConcealPublication(compactReference);
    renderConcealEditor(compactReference);
    const auto committedEnd = concealEditCursorRect(compactReference, compactReference.blockEnd(0));
    QString compactSource = source;
    compactSource.replace(url, compactUrl);
    Fixture reference(compactSource, 0, insertion - (url.size() - compactUrl.size()),
                      concealEditConfig(false));
    waitForConcealPublication(reference);
    renderConcealEditor(reference);
    Fixture fixture(source, 0, insertion, concealEditConfig());
    waitForConcealPublication(fixture);
    renderConcealEditor(fixture);
    auto doc = fixture.editor()->document();
    doc->clearUndoRedoStacks();
    const int sourceRevision = doc->firstBlock().revision();
    const int count = doc->characterCount();
    const auto compactEnd = concealEditCursorRect(fixture, fixture.blockEnd(0));
    for (auto item : {&fixture, &reference}) {
      QInputMethodEvent preedit(composition, QList<QInputMethodEvent::Attribute>());
      QCoreApplication::sendEvent(item->edit(), &preedit);
    }
    // Composition after the URL keeps its compact geometry, including the IME caret.
    concealEditCompareRect(concealEditCursorRect(fixture, fixture.blockEnd(0)),
                           concealEditCursorRect(reference, reference.blockEnd(0)));
    concealEditCompareRect(fixture.edit()->cursorRect(), reference.edit()->cursorRect());
    QCOMPARE(fixture.text(), source);
    QCOMPARE(doc->characterCount(), count);
    QCOMPARE(doc->firstBlock().revision(), sourceRevision);
    QCOMPARE(fixture.edit()->textCursor().position(), insertion);
    QVERIFY(!doc->isUndoAvailable());
    concealEditSaveImage(renderConcealEditor(fixture), QStringLiteral("conceal-edit-preedit.png"));
    for (auto item : {&fixture, &reference}) {
      QInputMethodEvent cancel;
      QCoreApplication::sendEvent(item->edit(), &cancel);
    }
    concealEditCompareRect(concealEditCursorRect(fixture, fixture.blockEnd(0)), compactEnd);
    QCOMPARE(fixture.text(), source);
    QCOMPARE(doc->firstBlock().revision(), sourceRevision);
    QVERIFY(!doc->isUndoAvailable());
    for (auto item : {&fixture, &reference}) {
      QInputMethodEvent preedit(composition, QList<QInputMethodEvent::Attribute>());
      QCoreApplication::sendEvent(item->edit(), &preedit);
      QInputMethodEvent commit;
      commit.setCommitString(composition);
      QCoreApplication::sendEvent(item->edit(), &commit);
    }
    QCOMPARE(fixture.text(), committed);
    QCOMPARE(fixture.edit()->textCursor().position(), insertion + composition.size());
    QCOMPARE(doc->characterCount(), count + composition.size());
    concealEditCompareRect(concealEditCursorRect(fixture, fixture.blockEnd(0)),
                           concealEditCursorRect(reference, reference.blockEnd(0)));
    waitForConcealPublication(fixture);
    concealEditCompareRect(concealEditCursorRect(fixture, fixture.blockEnd(0)), committedEnd);
    QCOMPARE(fixture.text(), committed);
    fixture.edit()->undo();
    QCOMPARE(fixture.text(), source);
    QVERIFY(!doc->isUndoAvailable());
    fixture.edit()->redo();
    QCOMPARE(fixture.text(), committed);
    QVERIFY(!doc->isRedoAvailable());
  }
}

void TestMarkdownEditor::testConcealIme_data() {
  QTest::addColumn<QString>("location");
  QTest::addColumn<bool>("wrapped");
  QTest::newRow("before") << QStringLiteral("before") << false;
  QTest::newRow("between") << QStringLiteral("between") << false;
  QTest::newRow("after") << QStringLiteral("after") << false;
  QTest::newRow("inside") << QStringLiteral("inside") << false;
  QTest::newRow("wrapped-before") << QStringLiteral("before") << true;
  QTest::newRow("wrapped-after") << QStringLiteral("after") << true;
}

void TestMarkdownEditor::testConcealIme() {
  QFETCH(QString, location);
  QFETCH(bool, wrapped);
  auto config = makeConcealConfig();
  for (auto kind :
       {MarkdownConcealElement::StrongMarkers, MarkdownConcealElement::EmphasisMarkers,
        MarkdownConcealElement::StrikethroughMarkers, MarkdownConcealElement::InlineCodeMarkers,
        MarkdownConcealElement::InlineFormulaMarkers, MarkdownConcealElement::MarkMarkers}) {
    config->m_concealRules.set(kind, MarkdownConcealHideSyntax{});
  }
  const QString source =
      QStringLiteral("prefix ") + c_concealTypingSource + QStringLiteral("==mark== tail");
  Fixture fixture(source, -1, -1, config);
  QVERIFY(!renderConcealEditor(fixture).isNull());
  if (wrapped) {
    fixture.editor()->resize(320, 480);
    QCoreApplication::processEvents();
  }
  waitForConcealPublication(fixture);
  const int position =
      location == QLatin1String("before")    ? 1
      : location == QLatin1String("between") ? source.indexOf(QStringLiteral(" *Italic"))
      : location == QLatin1String("inside")  ? source.indexOf(QStringLiteral("Bold")) + 2
                                             : source.size();
  setConcealCursor(fixture, position);
  auto *doc = fixture.editor()->document();
  doc->clearUndoRedoStacks();
  doc->setModified(false);
  const int blockRevision = doc->firstBlock().revision();
  const QVector<QPair<QString, int>> elements{{QStringLiteral("**Bold text**"), 2},
                                              {QStringLiteral("*Italic text*"), 1},
                                              {QStringLiteral("***Bold and italic text***"), 3},
                                              {QStringLiteral("~~Strikethrough text~~"), 2},
                                              {QStringLiteral("`Inline code`"), 1},
                                              {QStringLiteral("$f(x)=y$"), 1},
                                              {QStringLiteral("==mark=="), 2}};
  const auto verifyMarkers = [&]() {
    auto *layout = doc->firstBlock().layout();
    const int preedit = layout->preeditAreaPosition();
    const int length = layout->preeditAreaText().size();
    const int caret = fixture.edit()->textCursor().position();
    const auto text = fixture.text();
    for (const auto &element : elements) {
      QString spelling = element.first;
      if (location == QLatin1String("inside") && spelling == QLatin1String("**Bold text**") &&
          text != source) {
        spelling.insert(position - source.indexOf(element.first), QStringLiteral("\u5982\u679c"));
      }
      const int start = text.indexOf(spelling);
      QVERIFY(start >= 0);
      const int end = start + spelling.size();
      const bool revealed = caret >= start && caret <= end;
      for (int marker : {start, end - element.second}) {
        const int from = marker + (length && marker >= preedit ? length : 0);
        const int to =
            marker + element.second + (length && marker + element.second > preedit ? length : 0);
        const auto line = layout->lineForTextPosition(from);
        QVERIFY(line.isValid());
        const qreal width = line.cursorToX(to) - line.cursorToX(from);
        QVERIFY2(revealed ? width > 1 : qAbs(width) < 0.1,
                 qPrintable(QStringLiteral("%1 at %2: width %3, caret %4, preedit %5/%6")
                                .arg(element.first)
                                .arg(marker)
                                .arg(width)
                                .arg(caret)
                                .arg(preedit)
                                .arg(length)));
      }
    }
  };
  verifyMarkers();
  QSignalSpy publications(fixture.editor()->getHighlighter(),
                          &MarkdownHighlighter::concealRangesUpdated);
  const auto compose = [&](const QString &p_text, const QString &p_commit = QString()) {
    QTextCharFormat format;
    format.setUnderlineStyle(QTextCharFormat::DashUnderline);
    QInputMethodEvent event(p_text, {{QInputMethodEvent::TextFormat, 0, int(p_text.size()), format},
                                     {QInputMethodEvent::Cursor, int(p_text.size()), 1, {}}});
    event.setCommitString(p_commit);
    QCoreApplication::sendEvent(fixture.edit(), &event);
    QCOMPARE(doc->firstBlock().layout()->preeditAreaText(), p_text);
    verifyMarkers();
  };
  compose(QStringLiteral("ru"));
  compose(QStringLiteral("\u5982\u679c\U0001f642e\u0301"));
  QCOMPARE(publications.count(), 0);
  fixture.editor()->getHighlighter()->rehighlight();
  verifyMarkers();
  QCOMPARE(fixture.text(), source);
  QCOMPARE(doc->firstBlock().revision(), blockRevision);
  QVERIFY(!doc->isModified());
  QVERIFY(!doc->isUndoAvailable());
  compose(QString());
  QCOMPARE(fixture.text(), source);
  QVERIFY(!doc->isUndoAvailable());
  const QString committed = QStringLiteral("\u5982\u679c");
  compose(QStringLiteral("ru"));
  compose(QStringLiteral("zhong"), committed);
  QString expected = source;
  expected.insert(position, committed);
  QCOMPARE(fixture.text(), expected);
  QCOMPARE(fixture.edit()->textCursor().position(), position + committed.size());
  QCOMPARE(publications.count(), 0);
  QTest::qWait(100);
  verifyMarkers();
  compose(QString());
  waitForConcealPublication(fixture);
  verifyMarkers();
  fixture.edit()->undo();
  QCOMPARE(fixture.text(), source);
  verifyMarkers();
  QVERIFY(!doc->isUndoAvailable());
  fixture.edit()->redo();
  QCOMPARE(fixture.text(), expected);
  verifyMarkers();
}

void TestMarkdownEditor::testConcealImeCommit_data() {
  QTest::addColumn<int>("position");
  QTest::addColumn<int>("removed");
  QTest::addColumn<QString>("inserted");
  QTest::addColumn<bool>("selection");
  QTest::newRow("direct-commit") << 1 << 0 << QStringLiteral("\u4e2d\u6587") << false;
  QTest::newRow("replacement-offset") << 1 << 2 << QStringLiteral("\u4e2d\u6587") << false;
  QTest::newRow("identical-replacement") << 1 << 2 << QStringLiteral("re") << false;
  QTest::newRow("selected-replacement") << 1 << 2 << QStringLiteral("\u4e2d\u6587") << true;
  QTest::newRow("selected-preedit") << 1 << 2 << QString() << true;
  QTest::newRow("repeated-marker-boundary") << 7 << 0 << QStringLiteral("*") << false;
  QTest::newRow("identical-inside-group") << 9 << 1 << QStringLiteral("b") << false;
}

void TestMarkdownEditor::testConcealImeCommit() {
  QFETCH(int, position);
  QFETCH(int, removed);
  QFETCH(QString, inserted);
  QFETCH(bool, selection);
  auto config = makeConcealConfig();
  config->m_concealRules.set(MarkdownConcealElement::StrongMarkers, MarkdownConcealHideSyntax{});
  config->m_concealRules.set(MarkdownConcealElement::EmphasisMarkers, MarkdownConcealHideSyntax{});
  const QString source = QStringLiteral("prefix **bold** and *italic* tail");
  Fixture fixture(source, -1, -1, config);
  QVERIFY(!renderConcealEditor(fixture).isNull());
  waitForConcealPublication(fixture);
  auto *doc = fixture.editor()->document();
  doc->clearUndoRedoStacks();
  QTextCursor cursor(doc);
  cursor.setPosition(position);
  cursor.setPosition(position + removed,
                     selection ? QTextCursor::KeepAnchor : QTextCursor::MoveAnchor);
  fixture.edit()->setTextCursor(cursor);
  QSignalSpy publications(fixture.editor()->getHighlighter(),
                          &MarkdownHighlighter::concealRangesUpdated);
  QInputMethodEvent event(QStringLiteral("ru"), {});
  event.setCommitString(inserted, selection ? 0 : -removed, selection ? 0 : removed);
  QCoreApplication::sendEvent(fixture.edit(), &event);
  QString expected = source;
  expected.replace(position, removed, inserted);
  QCOMPARE(fixture.text(), expected);
  QInputMethodEvent cancel;
  QCoreApplication::sendEvent(fixture.edit(), &cancel);
  setConcealCursor(fixture, expected.size());
  QCOMPARE(publications.count(), 0);
  const int delta = inserted.size() - removed;
  const int bold = 7 + (position <= 7 ? delta : 0);
  const bool touched = position > 7 && position < 15;
  const qreal width = concealConfigRangeWidth(fixture, bold, bold + 2);
  QVERIFY(touched ? width > 1 : qAbs(width) < 0.1);
  const int italic = expected.indexOf(QStringLiteral("*italic*"));
  QVERIFY(qAbs(concealConfigRangeWidth(fixture, italic, italic + 1)) < 0.1);
  if (position == 7) {
    // The newly authored '*' is not part of the old hidden opening pair.
    QVERIFY(concealConfigRangeWidth(fixture, 7, 8) > 1);
  }
  fixture.edit()->undo();
  QCOMPARE(fixture.text(), source);
  QVERIFY(!doc->isUndoAvailable());
}

void TestMarkdownEditor::testConcealPendingParseEdits_data() {
  QTest::addColumn<QString>("prefix");
  QTest::addColumn<int>("position");
  QTest::addColumn<int>("removed");
  QTest::addColumn<QString>("inserted");
  QTest::newRow("type-at-line-end")
      << QString() << int(c_concealTypingSource.size()) << 0 << QStringLiteral("xyz");
  QTest::newRow("delete-at-line-end")
      << QString() << int(c_concealTypingSource.size() - 1) << 1 << QString();
  QTest::newRow("insert-before-markers") << QString() << 0 << 0 << QStringLiteral("prefix ");
  QTest::newRow("split-before-markers") << QString() << 0 << 0 << QStringLiteral("prefix\n");
  QTest::newRow("edit-preceding-block")
      << QStringLiteral("prefix\n") << 0 << 0 << QStringLiteral("more ");
  QTest::newRow("merge-before-markers") << QStringLiteral("prefix\n") << 6 << 1 << QString();
  QTest::newRow("remove-prefix") << QStringLiteral("prefix ") << 0 << 7 << QString();
  QTest::newRow("replace-prefix") << QStringLiteral("prefix ") << 0 << 6 << QStringLiteral("new");
}

void TestMarkdownEditor::testConcealPendingParseEdits() {
  QFETCH(QString, prefix);
  QFETCH(int, position);
  QFETCH(int, removed);
  QFETCH(QString, inserted);
  auto config = makeConcealConfig();
  for (auto kind :
       {MarkdownConcealElement::StrongMarkers, MarkdownConcealElement::EmphasisMarkers,
        MarkdownConcealElement::StrikethroughMarkers, MarkdownConcealElement::InlineCodeMarkers,
        MarkdownConcealElement::InlineFormulaMarkers}) {
    config->m_concealRules.set(kind, MarkdownConcealHideSyntax{});
  }
  const QString source = prefix + c_concealTypingSource;
  Fixture fixture(source, -1, -1, config);
  QVERIFY(!renderConcealEditor(fixture).isNull());
  waitForConcealPublication(fixture);
  const QVector<QPair<QString, int>> elements{{QStringLiteral("**Bold text**"), 2},
                                              {QStringLiteral("*Italic text*"), 1},
                                              {QStringLiteral("***Bold and italic text***"), 3},
                                              {QStringLiteral("~~Strikethrough text~~"), 2},
                                              {QStringLiteral("`Inline code`"), 1},
                                              {QStringLiteral("$f(x)=y$"), 1}};
  const auto verifyMarkers = [&]() {
    const auto text = fixture.text();
    const int caret = fixture.edit()->textCursor().position();
    for (const auto &element : elements) {
      const int start = text.indexOf(element.first);
      QVERIFY(start >= 0);
      const int end = start + element.first.size();
      const bool revealed = caret >= start && caret <= end;
      for (int marker : {start, end - element.second}) {
        const qreal width = concealConfigRangeWidth(fixture, marker, marker + element.second);
        QVERIFY2(revealed ? width > 1 : qAbs(width) < 0.1,
                 qPrintable(QStringLiteral("%1 at %2: width %3, caret %4, revealed %5")
                                .arg(element.first)
                                .arg(marker)
                                .arg(width)
                                .arg(caret)
                                .arg(revealed)));
      }
    }
  };
  verifyMarkers();
  auto *doc = fixture.editor()->document();
  doc->clearUndoRedoStacks();
  QSignalSpy publications(fixture.editor()->getHighlighter(),
                          &MarkdownHighlighter::concealRangesUpdated);
  setConcealCursor(fixture, position);
  if (position == source.size() && removed == 0) {
    QTest::keyClicks(fixture.edit(), inserted, Qt::NoModifier, 0);
  } else {
    auto cursor = fixture.edit()->textCursor();
    cursor.setPosition(position + removed, QTextCursor::KeepAnchor);
    cursor.insertText(inserted);
  }
  QString expected = source;
  expected.replace(position, removed, inserted);
  QCOMPARE(fixture.text(), expected);
  setConcealCursor(fixture, expected.size());
  // No event pumping: the accepted parse cannot rescue a transient reveal.
  QCOMPARE(publications.count(), 0);
  verifyMarkers();
  fixture.editor()->getHighlighter()->rehighlight();
  verifyMarkers();
  fixture.edit()->undo();
  QCOMPARE(fixture.text(), source);
  setConcealCursor(fixture, source.size());
  verifyMarkers();
  fixture.edit()->redo();
  QCOMPARE(fixture.text(), expected);
  setConcealCursor(fixture, expected.size());
  verifyMarkers();
  QCOMPARE(publications.count(), 0);
  waitForConcealPublication(fixture);
  verifyMarkers();
  const int bold = expected.indexOf(QStringLiteral("Bold text"));
  setConcealCursor(fixture, bold + 1);
  verifyMarkers();
}

void TestMarkdownEditor::testConcealPendingParseInvalidation_data() {
  QTest::addColumn<QString>("replacement");
  QTest::newRow("delete-delimiters") << QString();
  QTest::newRow("replace-delimiters-same-length") << QStringLiteral("  ");
}

void TestMarkdownEditor::testConcealPendingParseInvalidation() {
  QFETCH(QString, replacement);
  auto config = makeConcealConfig();
  config->m_concealRules.set(MarkdownConcealElement::StrongMarkers, MarkdownConcealHideSyntax{});
  config->m_concealRules.set(MarkdownConcealElement::EmphasisMarkers, MarkdownConcealHideSyntax{});
  const QString source = QStringLiteral("**bold** and *italic* tail");
  Fixture fixture(source, -1, -1, config);
  QVERIFY(!renderConcealEditor(fixture).isNull());
  waitForConcealPublication(fixture);
  QTextCursor cursor(fixture.editor()->document());
  cursor.setPosition(6);
  cursor.setPosition(8, QTextCursor::KeepAnchor);
  cursor.insertText(replacement);
  // Broken bold syntax must reveal immediately, without revealing the neighboring italic.
  QVERIFY(concealConfigRangeWidth(fixture, 0, 2) > 1);
  const int italic = fixture.text().indexOf(QLatin1Char('*'), 2);
  QVERIFY(qAbs(concealConfigRangeWidth(fixture, italic, italic + 1)) < 0.1);
  waitForConcealPublication(fixture);
  QVERIFY(concealConfigRangeWidth(fixture, 0, 2) > 1);
  QVERIFY(qAbs(concealConfigRangeWidth(fixture, italic, italic + 1)) < 0.1);
  const QString broken = fixture.text();
  fixture.edit()->undo();
  QCOMPARE(fixture.text(), source);
  setConcealCursor(fixture, source.size());
  waitForConcealPublication(fixture);
  QVERIFY(qAbs(concealConfigRangeWidth(fixture, 0, 2)) < 0.1);
  // Redo can retain the old block revision even for a real source replacement.
  fixture.edit()->redo();
  QCOMPARE(fixture.text(), broken);
  setConcealCursor(fixture, broken.size());
  QVERIFY(concealConfigRangeWidth(fixture, 0, 2) > 1);
  QVERIFY(qAbs(concealConfigRangeWidth(fixture, italic, italic + 1)) < 0.1);
  fixture.editor()->setText(QStringLiteral("plain * text"));
  waitForConcealPublication(fixture);
  QVERIFY(concealConfigRangeWidth(fixture, 6, 7) > 1);
}

namespace {
const QString c_headingSource = QStringLiteral("# Title\n## Alpha\n### Detail\n## Beta\n");
const QString c_headingNumbered =
    QStringLiteral("# Title\n## 1. Alpha\n### 1.1. Detail\n## 2. Beta\n");
const QVector<QString> c_headingPrefixes{QString(), QStringLiteral("1."), QStringLiteral("1.1."),
                                         QStringLiteral("2.")};
using HeadingRemoval = VMarkdownEditor::HeadingSectionNumberRemovalResult;

// These are explicit fixture outputs, not a second implementation of the host's
// title exemption, base-level or counter policy.
VMarkdownEditor::HeadingSectionNumberProvider headingPrefixes(const QVector<QString> &p_prefixes) {
  return [p_prefixes](const QVector<md::HeadingInfo> &) { return p_prefixes; };
}

class HeadingSnapshot : public QObject {
public:
  explicit HeadingSnapshot(VMarkdownEditor &p_editor) {
    connect(&p_editor, &VMarkdownEditor::headingsUpdated, this,
            [this, &p_editor](const QVector<md::HeadingInfo> &p_headings, bool p_numbered) {
              m_headings = p_headings;
              m_numbered = p_numbered;
              m_source = p_editor.document()->toPlainText();
              ++m_updates;
            });
  }

  QStringList titles() const {
    QStringList result;
    for (const auto &heading : m_headings) {
      result.append(heading.m_title);
    }
    return result;
  }

  QVector<int> levels() const {
    QVector<int> result;
    for (const auto &heading : m_headings) {
      result.append(heading.m_level);
    }
    return result;
  }

  QVector<md::HeadingInfo> m_headings;
  QString m_source;
  bool m_numbered = false;
  int m_updates = 0;
};

void selectHeadingSource(VMarkdownEditor &p_editor, int p_anchor, int p_position) {
  QTextCursor cursor(p_editor.document());
  cursor.setPosition(p_anchor);
  cursor.setPosition(p_position, QTextCursor::KeepAnchor);
  p_editor.getTextEdit()->setTextCursor(cursor);
}

void editHeadingSource(VMarkdownEditor &p_editor, int p_start, int p_length, const QString &p_text,
                       bool p_grouped = true) {
  QTextCursor cursor(p_editor.document());
  cursor.setPosition(p_start);
  cursor.setPosition(p_start + p_length, QTextCursor::KeepAnchor);
  if (p_grouped) {
    cursor.beginEditBlock();
  }
  cursor.insertText(p_text);
  if (p_grouped) {
    cursor.endEditBlock();
  }
}
} // namespace

void TestMarkdownEditor::testSourceEditSettlement() {
  using State = VMarkdownEditor::SourceEditState;
  {
    Fixture fixture(QStringLiteral("# Heading\n\nbody\n"));
    auto editor = fixture.editor();
    auto doc = editor->document();
    HeadingSnapshot snapshot(*editor);
    QSignalSpy stateChanges(editor, &VMarkdownEditor::sourceEditStateChanged);
    QTRY_VERIFY_WITH_TIMEOUT(snapshot.m_updates > 0 && editor->sourceEditState() == State::Settled,
                             5000);

    // Inactive numbering retains dormant work, but must not block publication
    // or settlement. An unchanged heading roster still needs a fresh delivery.
    editor->setHeadingSectionNumberProvider(headingPrefixes({QStringLiteral("1.")}));
    QTRY_COMPARE_WITH_TIMEOUT(editor->sourceEditState(), State::Settled, 5000);
    const int before = snapshot.m_updates;
    bool reentered = false;
    bool settledBeforePublication = false;
    const auto wake = connect(editor, &VMarkdownEditor::sourceEditStateChanged, editor, [&]() {
      if (editor->sourceEditState() == State::Settled && snapshot.m_source != fixture.text()) {
        settledBeforePublication = true;
      }
    });
    const auto publication = connect(editor, &VMarkdownEditor::headingsUpdated, editor,
                                     [&](const QVector<md::HeadingInfo> &, bool) {
                                       QCOMPARE(editor->sourceEditState(), State::Pending);
                                       if (!reentered) {
                                         reentered = true;
                                         editHeadingSource(*editor, doc->characterCount() - 1, 0,
                                                           QStringLiteral("second body\n"));
                                         QCOMPARE(editor->sourceEditState(), State::Pending);
                                       }
                                     });
    editHeadingSource(*editor, fixture.text().indexOf(QStringLiteral("body")), 4,
                      QStringLiteral("first body"));
    QCOMPARE(editor->sourceEditState(), State::Pending);
    QTRY_VERIFY_WITH_TIMEOUT(reentered && snapshot.m_updates >= before + 2 &&
                                 editor->sourceEditState() == State::Settled,
                             5000);
    QCOMPARE(snapshot.m_source, fixture.text());
    QCOMPARE(snapshot.titles(), QStringList{QStringLiteral("Heading")});
    QVERIFY(!settledBeforePublication);
    QVERIFY(!stateChanges.isEmpty());
    disconnect(publication);
    disconnect(wake);

    // A provider with no requested prefixes is valid and consumes its no-op
    // request. Disabling it must also settle without rewriting old source.
    editor->setHeadingSectionNumberProvider(headingPrefixes({QString()}));
    editor->setHeadingSectionNumberingActive(true);
    QTRY_COMPARE_WITH_TIMEOUT(editor->sourceEditState(), State::Settled, 5000);
    editor->setHeadingSectionNumberProvider({});
    QTRY_COMPARE_WITH_TIMEOUT(editor->sourceEditState(), State::Settled, 5000);
    const QString text = fixture.text();
    editor->getHighlighter()->rehighlight();
    QCOMPARE(fixture.text(), text);
    QCOMPARE(editor->sourceEditState(), State::Settled);

    // Reset and heading-free/body-only publications cannot leave the generation
    // barrier stranded even with every source normalizer disabled.
    editor->setText(QStringLiteral("plain body\n"));
    QCOMPARE(editor->sourceEditState(), State::Pending);
    QTRY_VERIFY_WITH_TIMEOUT(snapshot.m_headings.isEmpty() && snapshot.m_source == fixture.text() &&
                                 editor->sourceEditState() == State::Settled,
                             5000);
    const int emptyBefore = snapshot.m_updates;
    editHeadingSource(*editor, 0, 0, QStringLiteral("more "));
    QCOMPARE(editor->sourceEditState(), State::Pending);
    QTRY_VERIFY_WITH_TIMEOUT(
        snapshot.m_updates > emptyBefore && editor->sourceEditState() == State::Settled, 5000);
    QCOMPARE(snapshot.m_source, fixture.text());
    QVERIFY(snapshot.m_headings.isEmpty());
    editor->setText(QString());
    QTRY_VERIFY_WITH_TIMEOUT(
        snapshot.m_source.isEmpty() && editor->sourceEditState() == State::Settled, 5000);
  }
  {
    auto config = makeListSourceConfig(true, true);
    const QString source =
        QStringLiteral("## Heading\n\n1. a\n8. b\n\nseparate\n\n") + c_tableSource;
    Fixture fixture(source, 0, -1, config);
    auto editor = fixture.editor();
    HeadingSnapshot snapshot(*editor);
    fixture.waitForFreshListAst();
    QTRY_COMPARE_WITH_TIMEOUT(editor->sourceEditState(), State::Settled, 5000);
    editor->setHeadingSectionNumberProvider(headingPrefixes({QStringLiteral("1.")}));
    editor->setHeadingSectionNumberingActive(true);
    // Schedule heading, table and list changes together, then cancel every
    // writer before the idle deadline. The current parse is still mandatory.
    QTextCursor cursor(editor->document());
    cursor.beginEditBlock();
    cursor.setPosition(source.indexOf(QStringLiteral("| a |")) + 2);
    cursor.setPosition(cursor.position() + 1, QTextCursor::KeepAnchor);
    cursor.insertText(QStringLiteral("z"));
    cursor.setPosition(source.indexOf(QStringLiteral("8. b")));
    cursor.setPosition(cursor.position() + 1, QTextCursor::KeepAnchor);
    cursor.insertText(QStringLiteral("7"));
    cursor.endEditBlock();
    const QString authored = fixture.text();
    QCOMPARE(editor->sourceEditState(), State::Pending);
    editor->setHeadingSectionNumberingActive(false);
    config->m_autoFormatTableSourceEnabled = false;
    config->m_autoNumberOrderedListsEnabled = false;
    editor->setConfig(config);
    QTRY_COMPARE_WITH_TIMEOUT(editor->sourceEditState(), State::Settled, 5000);
    QCOMPARE(fixture.text(), authored);
    QCOMPARE(snapshot.m_source, authored);
    QCOMPARE(snapshot.titles(), QStringList{QStringLiteral("Heading")});
    editor->setHeadingSectionNumberProvider({});
    editor->setHeadingSectionNumberingActive(true);
    QTRY_COMPARE_WITH_TIMEOUT(editor->sourceEditState(), State::Settled, 5000);
    QCOMPARE(fixture.text(), authored);
  }
}

void TestMarkdownEditor::testSourceEditConcealment_data() {
  QTest::addColumn<QString>("operation");
  QTest::newRow("cleanup-undo-provenance") << QStringLiteral("cleanup");
  QTest::newRow("separate-cleanup") << QStringLiteral("separate");
  QTest::newRow("preedit-delayed-cleanup") << QStringLiteral("preedit");
  QTest::newRow("owned-replacement") << QStringLiteral("owned");
}

void TestMarkdownEditor::testSourceEditConcealment() {
  QFETCH(QString, operation);
  using State = VMarkdownEditor::SourceEditState;
  auto config = makeConcealConfig();
  config->m_concealRules.set(MarkdownConcealElement::StrongMarkers);
  const QString source = QStringLiteral("# Heading\n\n**bold**a\n");
  Fixture fixture(source, -1, -1, config);
  auto *editor = fixture.editor();
  auto *doc = editor->document();
  HeadingSnapshot snapshot(*editor);
  QVERIFY(!renderConcealEditor(fixture).isNull());
  waitForConcealPublication(fixture);
  QTRY_COMPARE_WITH_TIMEOUT(editor->sourceEditState(), State::Settled, 5000);
  doc->clearUndoRedoStacks();
  QVector<State> writes;
  QString observed = source;
  const auto changes = connect(doc, &QTextDocument::contentsChange, editor, [&](int, int, int) {
    if (observed != fixture.text()) {
      observed = fixture.text();
      writes.append(editor->sourceEditState());
    }
  });
  bool prematureSettlement = false;
  const auto wake = connect(editor, &VMarkdownEditor::sourceEditStateChanged, editor, [&] {
    if (editor->sourceEditState() == State::Settled && snapshot.m_source != fixture.text())
      prematureSettlement = true;
  });
  const auto disconnectObservers = qScopeGuard([&] {
    disconnect(changes);
    disconnect(wake);
  });
  const int begin = source.indexOf(QStringLiteral("bold"));
  QTextCursor cursor(doc);
  cursor.setPosition(begin);
  cursor.setPosition(begin + 4, QTextCursor::KeepAnchor);
  if (operation == QLatin1String("owned")) {
    fixture.edit()->setTextCursor(cursor);
    QTest::keyClick(fixture.edit(), Qt::Key_Delete, Qt::NoModifier, 0);
  } else {
    cursor.beginEditBlock();
    cursor.removeSelectedText();
    cursor.endEditBlock();
    QCOMPARE(fixture.text(), QStringLiteral("# Heading\n\n****a\n"));
    QCOMPARE(editor->sourceEditState(), State::Pending);
    if (operation == QLatin1String("separate")) {
      cursor.movePosition(QTextCursor::End);
      cursor.beginEditBlock();
      cursor.insertText(QStringLiteral("extra"));
      cursor.endEditBlock();
    } else if (operation == QLatin1String("preedit")) {
      setConcealCursor(fixture, begin);
      QInputMethodEvent composing(QStringLiteral("x"), {});
      QCoreApplication::sendEvent(fixture.edit(), &composing);
      QVERIFY(!doc->findBlock(begin).layout()->preeditAreaText().isEmpty());
      QTRY_COMPARE_WITH_TIMEOUT(snapshot.m_source, fixture.text(), 5000);
      QCOMPARE(fixture.text(), QStringLiteral("# Heading\n\n****a\n"));
      QCOMPARE(editor->sourceEditState(), State::Pending);
      QInputMethodEvent finished;
      QCoreApplication::sendEvent(fixture.edit(), &finished);
    }
  }
  const QString suffix =
      operation == QLatin1String("separate") ? QStringLiteral("extra") : QString();
  const QString cleaned = QStringLiteral("# Heading\n\na\n") + suffix;
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), cleaned, 5000);
  QTRY_COMPARE_WITH_TIMEOUT(editor->sourceEditState(), State::Settled, 5000);
  QCOMPARE(snapshot.m_source, cleaned);
  QVERIFY(!prematureSettlement);
  QVERIFY(!writes.isEmpty());
  const auto cleanupState = writes.last();
  QVERIFY(cleanupState == State::ApplyingJoined || cleanupState == State::ApplyingSeparate);
  if (operation == QLatin1String("owned") || operation == QLatin1String("separate"))
    QCOMPARE(cleanupState, State::ApplyingSeparate);
  doc->undo();
  if (operation == QLatin1String("cleanup") || operation == QLatin1String("preedit")) {
    // Highlight formatting can advance revision without changing undo depth.
    // Report the actual join decision, rather than assuming idle cleanup joins.
    if (fixture.text() == source) {
      QCOMPARE(cleanupState, State::ApplyingJoined);
    } else {
      QCOMPARE(cleanupState, State::ApplyingSeparate);
      QCOMPARE(fixture.text(), QStringLiteral("# Heading\n\n****a\n"));
      doc->undo();
    }
  }
  if (operation == QLatin1String("separate")) {
    QCOMPARE(fixture.text(), QStringLiteral("# Heading\n\n****a\nextra"));
    doc->undo();
    QCOMPARE(fixture.text(), QStringLiteral("# Heading\n\n****a\n"));
    doc->undo();
  }
  QCOMPARE(fixture.text(), source);
}

void TestMarkdownEditor::testSourceEditJoinedProvenance() {
  using State = VMarkdownEditor::SourceEditState;
  {
    const QString source = QStringLiteral("# Title\n## 1. Alpha\n");
    const QString normalized = QStringLiteral("# Title\n## 1. Renamed\n");
    Fixture fixture(source);
    auto editor = fixture.editor();
    auto doc = editor->document();
    HeadingSnapshot snapshot(*editor);
    editor->setHeadingSectionNumberProvider(headingPrefixes({QString(), QStringLiteral("1.")}));
    editor->setHeadingSectionNumberingActive(true);
    QTRY_COMPARE_WITH_TIMEOUT(editor->sourceEditState(), State::Settled, 5000);
    QVector<State> writes;
    QString observed = source;
    const auto changes = connect(doc, &QTextDocument::contentsChange, editor, [&](int, int, int) {
      if (observed != fixture.text()) {
        observed = fixture.text();
        writes.append(editor->sourceEditState());
      }
    });
    bool gap = false;
    bool currentDeliveryPending = false;
    bool prematureSettlement = false;
    const auto wake = connect(editor, &VMarkdownEditor::sourceEditStateChanged, editor, [&]() {
      // This queued wake runs after the complete prefix edit and its applying
      // scope, while the post-write highlighter publication is still owed.
      if (fixture.text() == normalized && snapshot.m_source != normalized) {
        gap = true;
        QCOMPARE(editor->sourceEditState(), State::Pending);
      }
      if (editor->sourceEditState() == State::Settled && snapshot.m_source != fixture.text()) {
        prematureSettlement = true;
      }
    });
    const auto publication = connect(editor, &VMarkdownEditor::headingsUpdated, editor,
                                     [&](const QVector<md::HeadingInfo> &, bool) {
                                       if (snapshot.m_source == normalized) {
                                         currentDeliveryPending =
                                             editor->sourceEditState() == State::Pending;
                                       }
                                     });
    editHeadingSource(*editor, source.indexOf(QStringLiteral("1. Alpha")), 8,
                      QStringLiteral("Renamed"));
    QCOMPARE(editor->sourceEditState(), State::Pending);
    QCOMPARE(writes, QVector<State>{State::Pending});
    QTRY_VERIFY_WITH_TIMEOUT(
        fixture.text() == normalized && editor->sourceEditState() == State::Settled, 5000);
    QVERIFY(writes.contains(State::ApplyingJoined));
    QVERIFY(!writes.contains(State::ApplyingSeparate));
    QVERIFY(gap);
    QVERIFY(currentDeliveryPending);
    QVERIFY(!prematureSettlement);
    QCOMPARE(snapshot.titles(),
             QStringList({QStringLiteral("Title"), QStringLiteral("1. Renamed")}));
    doc->undo();
    QCOMPARE(fixture.text(), source);
    QTRY_COMPARE_WITH_TIMEOUT(editor->sourceEditState(), State::Settled, 5000);
    doc->redo();
    QCOMPARE(fixture.text(), normalized);
    QTRY_COMPARE_WITH_TIMEOUT(editor->sourceEditState(), State::Settled, 5000);

    // A second independent command during Pending is not an automatic join.
    // Normalization can join that newest group, but undo must not consume the
    // earlier rename too. Hosts distinguish it synchronously via this state.
    writes.clear();
    const int title = fixture.text().indexOf(QStringLiteral("1. Renamed"));
    editHeadingSource(*editor, title, 10, QStringLiteral("Second"));
    const QString firstCommand = fixture.text();
    QCOMPARE(editor->sourceEditState(), State::Pending);
    editHeadingSource(*editor, doc->characterCount() - 1, 0, QStringLiteral("body\n"));
    QCOMPARE(writes, QVector<State>({State::Pending, State::Pending}));
    QTRY_COMPARE_WITH_TIMEOUT(editor->sourceEditState(), State::Settled, 5000);
    QCOMPARE(fixture.text(), QStringLiteral("# Title\n## 1. Second\nbody\n"));
    doc->undo();
    QCOMPARE(fixture.text(), firstCommand);
    QTRY_COMPARE_WITH_TIMEOUT(editor->sourceEditState(), State::Settled, 5000);
    doc->undo();
    QCOMPARE(fixture.text(), normalized);
    QTRY_COMPARE_WITH_TIMEOUT(editor->sourceEditState(), State::Settled, 5000);
    disconnect(changes);
    disconnect(wake);
    disconnect(publication);
  }
  {
    Fixture fixture(QStringLiteral("## Heading\n"));
    auto editor = fixture.editor();
    QTRY_COMPARE_WITH_TIMEOUT(editor->sourceEditState(), State::Settled, 5000);
    bool separate = false;
    const auto changes =
        connect(editor->document(), &QTextDocument::contentsChange, editor, [&](int, int, int) {
          separate = separate || editor->sourceEditState() == State::ApplyingSeparate;
        });
    editor->setHeadingSectionNumberProvider(headingPrefixes({QStringLiteral("1.")}));
    editor->setHeadingSectionNumberingActive(true);
    QTRY_VERIFY_WITH_TIMEOUT(separate && editor->sourceEditState() == State::Settled, 5000);
    QCOMPARE(fixture.text(), QStringLiteral("## 1. Heading\n"));
    editor->setHeadingSectionNumberProvider({});
    QTRY_COMPARE_WITH_TIMEOUT(editor->sourceEditState(), State::Settled, 5000);
    separate = false;
    QCOMPARE(editor->removeHeadingSectionNumbers(), HeadingRemoval::Removed);
    QVERIFY(separate);
    QCOMPARE(editor->sourceEditState(), State::Pending);
    QTRY_COMPARE_WITH_TIMEOUT(editor->sourceEditState(), State::Settled, 5000);
    QCOMPARE(fixture.text(), QStringLiteral("## Heading\n"));
    disconnect(changes);
  }
  // Table-only, list-only and combined real formatter/worker paths. Numbering
  // is inactive: their post-write gap cannot rely on its own pending work.
  for (int mode : {0, 1, 2}) {
    const bool lists = mode != 0;
    const bool tables = mode != 1;
    const QString prefix = QStringLiteral("# Heading\n\n1. a\n8. b\n\nseparate\n\n");
    const QString source = prefix + c_tableSource;
    const QString expected = QStringLiteral("# Heading\n\n1. a\n") +
                             (lists ? QStringLiteral("2. b") : QStringLiteral("8. b")) +
                             QStringLiteral("\n\nseparate\n\n") +
                             (tables ? c_tableSourceAligned : c_tableSource);
    Fixture fixture(source, 0, -1, makeListSourceConfig(lists, tables));
    auto editor = fixture.editor();
    auto doc = editor->document();
    HeadingSnapshot snapshot(*editor);
    fixture.waitForFreshListAst();
    QTRY_COMPARE_WITH_TIMEOUT(editor->sourceEditState(), State::Settled, 5000);
    const int before = snapshot.m_updates;
    QVector<State> writes;
    QString observed = source;
    const auto changes = connect(doc, &QTextDocument::contentsChange, editor, [&](int, int, int) {
      if (observed != fixture.text()) {
        observed = fixture.text();
        writes.append(editor->sourceEditState());
      }
    });
    bool gap = false;
    bool pendingDelivery = false;
    const auto wake = connect(editor, &VMarkdownEditor::sourceEditStateChanged, editor, [&]() {
      if (fixture.text() == expected && snapshot.m_source != expected) {
        gap = true;
        QCOMPARE(editor->sourceEditState(), State::Pending);
      }
    });
    const auto publication = connect(editor, &VMarkdownEditor::headingsUpdated, editor,
                                     [&](const QVector<md::HeadingInfo> &, bool) {
                                       if (fixture.text() == expected) {
                                         pendingDelivery =
                                             editor->sourceEditState() == State::Pending;
                                       }
                                     });
    QTextCursor cursor(doc);
    cursor.beginEditBlock();
    if (tables) {
      cursor.setPosition(source.indexOf(QStringLiteral("| a |")) + 2);
      cursor.setPosition(cursor.position() + 1, QTextCursor::KeepAnchor);
      cursor.insertText(QStringLiteral("z"));
    }
    if (lists) {
      cursor.setPosition(source.indexOf(QStringLiteral("8. b")));
      cursor.setPosition(cursor.position() + 1, QTextCursor::KeepAnchor);
      cursor.insertText(QStringLiteral("7"));
    }
    cursor.endEditBlock();
    QCOMPARE(editor->sourceEditState(), State::Pending);
    QTRY_VERIFY_WITH_TIMEOUT(
        fixture.text() == expected && editor->sourceEditState() == State::Settled, 5000);
    QVERIFY(writes.contains(State::ApplyingJoined));
    QVERIFY(!writes.contains(State::ApplyingSeparate));
    QVERIFY(gap);
    QVERIFY(pendingDelivery);
    QVERIFY(snapshot.m_updates > before);
    QCOMPARE(snapshot.m_source, expected);
    QCOMPARE(snapshot.titles(), QStringList{QStringLiteral("Heading")});
    doc->undo();
    QCOMPARE(fixture.text(), source);
    QTRY_COMPARE_WITH_TIMEOUT(editor->sourceEditState(), State::Settled, 5000);
    doc->redo();
    QCOMPARE(fixture.text(), expected);
    QTRY_COMPARE_WITH_TIMEOUT(editor->sourceEditState(), State::Settled, 5000);
    disconnect(changes);
    disconnect(wake);
    disconnect(publication);
  }
  {
    Fixture fixture(c_tableSource, 0, -1, makeTableSourceConfig());
    auto editor = fixture.editor();
    QTRY_COMPARE_WITH_TIMEOUT(editor->sourceEditState(), State::Settled, 5000);
    editor->document()->setUndoRedoEnabled(false);
    bool separate = false;
    const auto changes =
        connect(editor->document(), &QTextDocument::contentsChange, editor, [&](int, int, int) {
          separate = separate || editor->sourceEditState() == State::ApplyingSeparate;
        });
    replaceTableSource(*editor, 2, 2, 1, QStringLiteral("z"));
    QTRY_VERIFY_WITH_TIMEOUT(fixture.text() == c_tableSourceAligned &&
                                 editor->sourceEditState() == State::Settled,
                             5000);
    QVERIFY(separate);
    disconnect(changes);
  }
}

void TestMarkdownEditor::testHeadingSourceDefaultAndActivation() {
  Fixture fixture(c_headingSource);
  auto editor = fixture.editor();
  auto doc = editor->document();
  HeadingSnapshot snapshot(*editor);
  QTRY_COMPARE_WITH_TIMEOUT(snapshot.m_headings.size(), 4, 5000);
  QTest::qWait(800);
  QCOMPARE(fixture.text(), c_headingSource);
  QVERIFY(!snapshot.m_numbered);
  fixture.moveTo(1);
  QTest::keyClicks(fixture.edit(), QStringLiteral("x"));
  const QString typed = QStringLiteral("# Title\n## Alphax\n### Detail\n## Beta\n");
  QTest::qWait(800);
  QCOMPARE(fixture.text(), typed);

  // A callback by itself is not permission to change a loading/read-mode editor.
  editor->setText(c_headingSource);
  editor->setHeadingSectionNumberProvider(headingPrefixes(c_headingPrefixes));
  QTest::qWait(800);
  QCOMPARE(fixture.text(), c_headingSource);
  QVERIFY(!snapshot.m_numbered);
  doc->setModified(false);
  QSignalSpy changed(fixture.edit(), &VTextEdit::contentsChanged);
  editor->setHeadingSectionNumberingActive(true);
  QCOMPARE(fixture.text(), c_headingSource);
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), c_headingNumbered, 5000);
  QVERIFY(doc->isModified());
  QVERIFY(changed.count() > 0);
  QTRY_VERIFY_WITH_TIMEOUT(snapshot.m_numbered, 5000);
  QCOMPARE(snapshot.m_source, c_headingNumbered);
  QCOMPARE(snapshot.titles(),
           QStringList({QStringLiteral("Title"), QStringLiteral("1. Alpha"),
                        QStringLiteral("1.1. Detail"), QStringLiteral("2. Beta")}));

  // Removing the provider is an OFF switch, never a source-number eraser.
  editor->setHeadingSectionNumberProvider({});
  QTRY_VERIFY_WITH_TIMEOUT(!snapshot.m_numbered, 5000);
  const int undoSteps = doc->availableUndoSteps();
  QTest::qWait(800);
  QCOMPARE(fixture.text(), c_headingNumbered);
  QCOMPARE(doc->availableUndoSteps(), undoSteps);
  editor->setText(c_headingSource);
  QTest::qWait(800);
  QCOMPARE(fixture.text(), c_headingSource);
  fixture.moveTo(1);
  QTest::keyClicks(fixture.edit(), QStringLiteral("x"));
  QTest::qWait(800);
  QCOMPARE(fixture.text(), typed);
}

void TestMarkdownEditor::testHeadingSourceReadOnly() {
  Fixture fixture(c_headingSource);
  auto editor = fixture.editor();
  auto doc = editor->document();
  HeadingSnapshot snapshot(*editor);
  editor->setReadOnly(true);
  editor->setHeadingSectionNumberProvider(headingPrefixes(c_headingPrefixes));
  editor->setHeadingSectionNumberingActive(true);
  QTRY_COMPARE_WITH_TIMEOUT(snapshot.m_headings.size(), 4, 5000);
  const int undoSteps = doc->availableUndoSteps();
  doc->setModified(false);
  QTest::qWait(800);
  QCOMPARE(fixture.text(), c_headingSource);
  QCOMPARE(doc->availableUndoSteps(), undoSteps);
  QVERIFY(!doc->isModified());
  QVERIFY(!snapshot.m_numbered);
  editor->setReadOnly(false);
  fixture.moveTo(1);
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), c_headingNumbered, 5000);

  editor->setHeadingSectionNumberProvider(headingPrefixes(
      {QString(), QStringLiteral("1)"), QStringLiteral("1.1)"), QStringLiteral("2)")}));
  editor->setReadOnly(true);
  QTest::qWait(800);
  QCOMPARE(fixture.text(), c_headingNumbered);
  editor->setReadOnly(false);
  fixture.moveTo(2);
  QTRY_COMPARE_WITH_TIMEOUT(
      fixture.text(), QStringLiteral("# Title\n## 1) Alpha\n### 1.1) Detail\n## 2) Beta\n"), 5000);
}

void TestMarkdownEditor::testHeadingSourceMaintenance() {
  Fixture fixture(QStringLiteral("## 9. Alpha\n### 42) Detail\n## 8 Beta\n"));
  auto editor = fixture.editor();
  QVector<QString> desired{QStringLiteral("1."), QStringLiteral("1.1."), QStringLiteral("2.")};
  editor->setHeadingSectionNumberProvider(
      [&desired](const QVector<md::HeadingInfo> &) { return desired; });
  editor->setHeadingSectionNumberingActive(true);
  const QString numbered = QStringLiteral("## 1. Alpha\n### 1.1. Detail\n## 2. Beta\n");
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), numbered, 5000);

  // Reopening does not turn generated prefixes into exempt authored content.
  editor->setText(numbered);
  desired = {QStringLiteral("1."), QStringLiteral("2."), QStringLiteral("2.1."),
             QStringLiteral("3.")};
  editHeadingSource(*editor, 0, 0, QStringLiteral("## Inserted\n"));
  QTRY_COMPARE_WITH_TIMEOUT(
      fixture.text(), QStringLiteral("## 1. Inserted\n## 2. Alpha\n### 2.1. Detail\n## 3. Beta\n"),
      5000);

  desired = {QStringLiteral("1."), QStringLiteral("1.1."), QStringLiteral("2.")};
  editHeadingSource(*editor, 0, fixture.blockEnd(0) + 1, QString());
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), numbered, 5000);

  // Move an actual source range; the callback still supplies numbers by order.
  QTextCursor reorder(editor->document());
  reorder.beginEditBlock();
  reorder.setPosition(editor->document()->findBlockByNumber(2).position());
  reorder.movePosition(QTextCursor::End, QTextCursor::KeepAnchor);
  reorder.removeSelectedText();
  reorder.setPosition(0);
  reorder.insertText(QStringLiteral("## 2. Beta\n"));
  desired = {QStringLiteral("1."), QStringLiteral("2."), QStringLiteral("2.1.")};
  reorder.endEditBlock();
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(),
                            QStringLiteral("## 1. Beta\n## 2. Alpha\n### 2.1. Detail\n"), 5000);

  desired = {QStringLiteral("1."), QStringLiteral("2."), QStringLiteral("3.")};
  editHeadingSource(*editor, editor->document()->findBlockByNumber(2).position(), 1, QString());
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(),
                            QStringLiteral("## 1. Beta\n## 2. Alpha\n## 3. Detail\n"), 5000);
  editor->setHeadingSectionNumberProvider(
      headingPrefixes({QStringLiteral("1)"), QStringLiteral("2)"), QStringLiteral("3)")}));
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(),
                            QStringLiteral("## 1) Beta\n## 2) Alpha\n## 3) Detail\n"), 5000);
  editor->setHeadingSectionNumberProvider(
      headingPrefixes({QStringLiteral("1"), QStringLiteral("2"), QStringLiteral("3")}));
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("## 1 Beta\n## 2 Alpha\n## 3 Detail\n"),
                            5000);
}

void TestMarkdownEditor::testHeadingSourceInvalidProvider_data() {
  QTest::addColumn<QVector<QString>>("prefixes");
  QTest::newRow("too-short") << QVector<QString>{QStringLiteral("1.")};
  QTest::newRow("too-long") << QVector<QString>{QStringLiteral("1."), QStringLiteral("2."),
                                                QStringLiteral("3.")};
  QTest::newRow("space") << QVector<QString>{QStringLiteral("1."), QStringLiteral("2. ")};
  QTest::newRow("newline") << QVector<QString>{QStringLiteral("1."), QStringLiteral("2.\n")};
  QTest::newRow("escaped-output") << QVector<QString>{QStringLiteral("1."), QStringLiteral("2\\.")};
  QTest::newRow("double-dot") << QVector<QString>{QStringLiteral("1."), QStringLiteral("2..3")};
  QTest::newRow("non-ascii-digit")
      << QVector<QString>{QStringLiteral("1."), QStringLiteral("\u0662.")};
}

void TestMarkdownEditor::testHeadingSourceInvalidProvider() {
  QFETCH(QVector<QString>, prefixes);
  const QString source = QStringLiteral("## Alpha\n## Beta\n");
  Fixture fixture(source);
  auto editor = fixture.editor();
  auto doc = editor->document();
  HeadingSnapshot snapshot(*editor);
  QTRY_COMPARE_WITH_TIMEOUT(snapshot.m_headings.size(), 2, 5000);
  QTest::qWait(250);
  const int revision = doc->revision();
  const int undoSteps = doc->availableUndoSteps();
  doc->setModified(false);
  editor->setHeadingSectionNumberProvider(headingPrefixes(prefixes));
  editor->setHeadingSectionNumberingActive(true);
  QTest::qWait(800);
  // Even the valid first entry must not be applied in a rejected pass.
  QCOMPARE(fixture.text(), source);
  QCOMPARE(doc->revision(), revision);
  QCOMPARE(doc->availableUndoSteps(), undoSteps);
  QVERIFY(!doc->isModified());
  QVERIFY(!snapshot.m_numbered);
  editor->setHeadingSectionNumberProvider(
      headingPrefixes({QStringLiteral("1."), QStringLiteral("2.")}));
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("## 1. Alpha\n## 2. Beta\n"), 5000);
  QTRY_VERIFY_WITH_TIMEOUT(snapshot.m_numbered, 5000);
}

void TestMarkdownEditor::testHeadingSourceTitleAndEmpty_data() {
  QTest::addColumn<QString>("source");
  QTest::addColumn<QVector<QString>>("prefixes");
  QTest::addColumn<QString>("expected");
  QTest::addColumn<QStringList>("titles");
  QTest::addColumn<bool>("numbered");
  QTest::newRow("empty") << QString() << QVector<QString>() << QString() << QStringList() << false;
  QTest::newRow("authored-title-only")
      << QStringLiteral("prose\n\n# 99. Title\n") << QVector<QString>{QString()}
      << QStringLiteral("prose\n\n# 99. Title\n") << QStringList{QStringLiteral("99. Title")}
      << false;
  QTest::newRow("title-and-skipped-level")
      << QStringLiteral("# 99. Title\n#### [EMPTY]\n")
      << QVector<QString>{QString(), QStringLiteral("1.")}
      << QStringLiteral("# 99. Title\n#### 1. [EMPTY]\n")
      << QStringList{QStringLiteral("99. Title"), QStringLiteral("1. [EMPTY]")} << true;
  QTest::newRow("nonfirst-sole-h1")
      << QStringLiteral("## A\n# B\n")
      << QVector<QString>{QStringLiteral("1.1."), QStringLiteral("2.")}
      << QStringLiteral("## 1.1. A\n# 2. B\n")
      << QStringList{QStringLiteral("1.1. A"), QStringLiteral("2. B")} << true;
  QTest::newRow("multiple-h1") << QStringLiteral("# A\n# B\n")
                               << QVector<QString>{QStringLiteral("1."), QStringLiteral("2.")}
                               << QStringLiteral("# 1. A\n# 2. B\n")
                               << QStringList{QStringLiteral("1. A"), QStringLiteral("2. B")}
                               << true;
  QTest::newRow("bare-and-whitespace-atx")
      << QStringLiteral("##\n###   \n")
      << QVector<QString>{QStringLiteral("1."), QStringLiteral("1.1.")}
      << QStringLiteral("## 1. \n###   1.1. \n")
      << QStringList{QStringLiteral("1."), QStringLiteral("1.1.")} << true;
  QTest::newRow("skipped-unresolved-setext")
      << QStringLiteral("## Before\n\n[ref]: /url\nAlpha\n-----\n\n## After\n")
      << QVector<QString>{QStringLiteral("1."), QString(), QStringLiteral("2.")}
      << QStringLiteral("## 1. Before\n\n[ref]: /url\nAlpha\n-----\n\n## 2. After\n")
      << QStringList{QStringLiteral("1. Before"), QStringLiteral("Alpha"),
                     QStringLiteral("2. After")}
      << true;
}

void TestMarkdownEditor::testHeadingSourceTitleAndEmpty() {
  QFETCH(QString, source);
  QFETCH(QVector<QString>, prefixes);
  QFETCH(QString, expected);
  QFETCH(QStringList, titles);
  QFETCH(bool, numbered);
  Fixture fixture(source);
  auto editor = fixture.editor();
  HeadingSnapshot snapshot(*editor);
  editor->setHeadingSectionNumberProvider(headingPrefixes(prefixes));
  editor->setHeadingSectionNumberingActive(true);
  QTRY_VERIFY_WITH_TIMEOUT(snapshot.m_updates > 0, 5000);
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), expected, 5000);
  QTRY_COMPARE_WITH_TIMEOUT(snapshot.titles(), titles, 5000);
  QTRY_COMPARE_WITH_TIMEOUT(snapshot.m_numbered, numbered, 5000);
  QTest::qWait(800);
  QCOMPARE(fixture.text(), expected);
  QCOMPARE(snapshot.m_headings.size(), prefixes.size());
  QCOMPARE(snapshot.m_numbered, numbered);
}

void TestMarkdownEditor::testHeadingSourceExemptTitleTransition() {
  Fixture fixture(QStringLiteral("# A\n# B\n"));
  auto editor = fixture.editor();
  QVector<QString> desired{QStringLiteral("1."), QStringLiteral("2.")};
  editor->setHeadingSectionNumberProvider(
      [&desired](const QVector<md::HeadingInfo> &) { return desired; });
  editor->setHeadingSectionNumberingActive(true);
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("# 1. A\n# 2. B\n"), 5000);
  desired = {QString()};
  editHeadingSource(*editor, 0, fixture.blockEnd(0) + 1, QString());
  HeadingSnapshot snapshot(*editor);
  QTRY_COMPARE_WITH_TIMEOUT(snapshot.titles(), QStringList{QStringLiteral("2. B")}, 5000);
  QTest::qWait(800);
  QCOMPARE(fixture.text(), QStringLiteral("# 2. B\n"));
  QVERIFY(!snapshot.m_numbered);
}

void TestMarkdownEditor::testHeadingSourceSyntax_data() {
  QTest::addColumn<QString>("source");
  QTest::addColumn<QVector<QString>>("prefixes");
  QTest::addColumn<QString>("expected");
  QTest::addColumn<QVector<int>>("levels");
  QTest::addColumn<QStringList>("titles");
  QTest::newRow("atx-containers-unicode-and-inline-content")
      << QStringLiteral(
             "prose \U0001F642\n\n   ##\t9\\.2\\) \t**bold** [link](url) `code` &amp; "
             "\u4E2D\U0001F642 ###\n"
             "\n> ### 12) Quoted\n\n- #### 99 List\n\n```\n# not a heading\n```\n\n<h2>HTML</h2>\n")
      << QVector<QString>{QStringLiteral("1.2."), QStringLiteral("2)"), QStringLiteral("3")}
      << QStringLiteral(
             "prose \U0001F642\n\n   ##\t1.2. **bold** [link](url) `code` &amp; \u4E2D\U0001F642 "
             "###\n"
             "\n> ### 2) Quoted\n\n- #### 3 List\n\n```\n# not a heading\n```\n\n<h2>HTML</h2>\n")
      << QVector<int>{2, 3, 4}
      << QStringList{QStringLiteral("1.2. bold link code & \u4E2D\U0001F642"),
                     QStringLiteral("2) Quoted"), QStringLiteral("3 List")};
  QTest::newRow("markup-is-not-a-structural-prefix")
      << QStringLiteral("## **1. Topic**\n### `2)` code\n")
      << QVector<QString>{QStringLiteral("1000."), QStringLiteral("1000.1)")}
      << QStringLiteral("## 1000. **1. Topic**\n### 1000.1) `2)` code\n") << QVector<int>{2, 3}
      << QStringList{QStringLiteral("1000. 1. Topic"), QStringLiteral("1000.1) 2) code")};
  QTest::newRow("prefix-needs-a-separator")
      << QStringLiteral("## 123abc\n## 1.2topic\n")
      << QVector<QString>{QStringLiteral("1."), QStringLiteral("2.")}
      << QStringLiteral("## 1. 123abc\n## 2. 1.2topic\n") << QVector<int>{2, 2}
      << QStringList{QStringLiteral("1. 123abc"), QStringLiteral("2. 1.2topic")};
  QTest::newRow("unicode-prefix-separator")
      << QStringLiteral("## 12345.\u00A0Alpha\n") << QVector<QString>{QStringLiteral("1.")}
      << QStringLiteral("## 1. Alpha\n") << QVector<int>{2}
      << QStringList{QStringLiteral("1. Alpha")};
  QTest::newRow("setext-indented-hard-and-soft-breaks")
      << QStringLiteral("# Title\n\n  **Alpha**  \n  continuation `code`\n  last\n  -----\n")
      << QVector<QString>{QString(), QStringLiteral("1.")}
      << QStringLiteral("# Title\n\n  1\\. **Alpha**  \n  continuation `code`\n  last\n  -----\n")
      << QVector<int>{1, 2}
      << QStringList{QStringLiteral("Title"), QStringLiteral("1. Alpha continuation code last")};
  QTest::newRow("setext-quote-and-list")
      << QStringLiteral("> Alpha  \n> continuation\n> -----\n\n- Beta\n  continuation\n  -----\n")
      << QVector<QString>{QStringLiteral("1)"), QStringLiteral("2.")}
      << QStringLiteral(
             "> 1\\) Alpha  \n> continuation\n> -----\n\n- 2\\. Beta\n  continuation\n  -----\n")
      << QVector<int>{2, 2}
      << QStringList{QStringLiteral("1) Alpha continuation"),
                     QStringLiteral("2. Beta continuation")};
  QTest::newRow("setext-prefix-only-first-line")
      << QStringLiteral("9\\.\ncontinuation\n-----\n") << QVector<QString>{QStringLiteral("1.")}
      << QStringLiteral("1\\. \ncontinuation\n-----\n") << QVector<int>{2}
      << QStringList{QStringLiteral("1. continuation")};
  QTest::newRow("setext-leading-link-is-title-content")
      << QStringLiteral("[link](url)\n-----\n") << QVector<QString>{QStringLiteral("1.")}
      << QStringLiteral("1\\. [link](url)\n-----\n") << QVector<int>{2}
      << QStringList{QStringLiteral("1. link")};
  QTest::newRow("setext-multicomponent-is-not-escaped")
      << QStringLiteral("99\\.2\\) Alpha\n-----\n") << QVector<QString>{QStringLiteral("1.2)")}
      << QStringLiteral("1.2) Alpha\n-----\n") << QVector<int>{2}
      << QStringList{QStringLiteral("1.2) Alpha")};
}

void TestMarkdownEditor::testHeadingSourceSyntax() {
  QFETCH(QString, source);
  QFETCH(QVector<QString>, prefixes);
  QFETCH(QString, expected);
  QFETCH(QVector<int>, levels);
  QFETCH(QStringList, titles);
  Fixture fixture(source);
  auto editor = fixture.editor();
  auto doc = editor->document();
  HeadingSnapshot snapshot(*editor);
  editor->setHeadingSectionNumberProvider(headingPrefixes(prefixes));
  editor->setHeadingSectionNumberingActive(true);
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), expected, 5000);
  QTRY_VERIFY_WITH_TIMEOUT(snapshot.m_numbered, 5000);
  QCOMPARE(snapshot.levels(), levels);
  QCOMPARE(snapshot.titles(), titles);
  QCOMPARE(snapshot.m_source, expected);
  int previousEnd = 0;
  for (const auto &heading : snapshot.m_headings) {
    QVERIFY(heading.m_startPos >= previousEnd);
    QVERIFY(heading.m_endPos > heading.m_startPos);
    QVERIFY(heading.m_endPos <= expected.size());
    previousEnd = heading.m_endPos;
  }

  // A second explicit pass must recognize its own escaped prefixes. It must
  // not dirty the note, create an undo action, or even open an empty edit block.
  QTest::qWait(250);
  const int revision = doc->revision();
  const int undoSteps = doc->availableUndoSteps();
  doc->setModified(false);
  editor->setHeadingSectionNumberProvider(headingPrefixes(prefixes));
  QTest::qWait(800);
  QCOMPARE(fixture.text(), expected);
  QCOMPARE(doc->revision(), revision);
  QCOMPARE(doc->availableUndoSteps(), undoSteps);
  QVERIFY(!doc->isModified());
  QVERIFY(snapshot.m_numbered);
}

void TestMarkdownEditor::testHeadingSourceSetextPatterns() {
  Fixture fixture(QStringLiteral("# Title\n\nAlpha\n-----\n"));
  auto editor = fixture.editor();
  HeadingSnapshot snapshot(*editor);
  editor->setHeadingSectionNumberingActive(true);
  const QStringList desired{QStringLiteral("1."), QStringLiteral("1)"), QStringLiteral("1")};
  const QStringList written{QStringLiteral("1\\."), QStringLiteral("1\\)"), QStringLiteral("1")};
  for (int i = 0; i < desired.size(); ++i) {
    editor->setHeadingSectionNumberProvider(headingPrefixes({QString(), desired[i]}));
    const QString expected =
        QStringLiteral("# Title\n\n") + written[i] + QStringLiteral(" Alpha\n-----\n");
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), expected, 5000);
    QTRY_COMPARE_WITH_TIMEOUT(snapshot.m_source, expected, 5000);
    QVERIFY(snapshot.m_numbered);
    QCOMPARE(snapshot.levels(), QVector<int>({1, 2}));
    QCOMPARE(snapshot.titles(),
             QStringList({QStringLiteral("Title"), desired[i] + QStringLiteral(" Alpha")}));
  }
}

void TestMarkdownEditor::testHeadingSourceUnresolvedSetextBoundary() {
  const QString source = QStringLiteral("[ref]: /url\nAlpha\n-----\n");
  Fixture fixture(source);
  auto editor = fixture.editor();
  auto doc = editor->document();
  HeadingSnapshot snapshot(*editor);
  QTRY_COMPARE_WITH_TIMEOUT(snapshot.titles(), QStringList{QStringLiteral("Alpha")}, 5000);
  QCOMPARE(snapshot.levels(), QVector<int>{2});
  QTest::qWait(250);
  const int revision = doc->revision();
  const int undoSteps = doc->availableUndoSteps();
  doc->setModified(false);
  editor->setHeadingSectionNumberProvider(headingPrefixes({QStringLiteral("1.")}));
  editor->setHeadingSectionNumberingActive(true);
  QTest::qWait(800);
  // cmark's heading origin may include a discarded reference definition.
  // An unresolved title boundary must never be rewritten.
  QCOMPARE(fixture.text(), source);
  QCOMPARE(snapshot.titles(), QStringList{QStringLiteral("Alpha")});
  QVERIFY(!snapshot.m_numbered);
  QCOMPARE(doc->revision(), revision);
  QCOMPARE(doc->availableUndoSteps(), undoSteps);
  QVERIFY(!doc->isModified());
}

void TestMarkdownEditor::testHeadingSourceMarkerActions() {
  struct Marker {
    void (*m_apply)(VTextEdit *);
    QString m_marker;
  };
  const Marker markers[] = {{&MarkdownUtils::typeBold, QStringLiteral("**")},
                            {&MarkdownUtils::typeItalic, QStringLiteral("*")},
                            {&MarkdownUtils::typeCode, QStringLiteral("`")}};
  const QString source = QStringLiteral("# 1000) Alpha\n## 1.2 Beta\n### 3.4. Gamma");
  for (const auto &marker : markers) {
    Fixture fixture(source);
    auto editor = fixture.editor();
    HeadingSnapshot snapshot(*editor);
    editor->setHeadingSectionNumberProvider(
        headingPrefixes({QStringLiteral("1000)"), QStringLiteral("1.2"), QStringLiteral("3.4.")}));
    editor->setHeadingSectionNumberingActive(true);
    QTRY_VERIFY_WITH_TIMEOUT(snapshot.m_numbered, 5000);
    fixture.selectAll();
    marker.m_apply(fixture.edit());
    const QString expected =
        QStringLiteral("# 1000) ") + marker.m_marker + QStringLiteral("Alpha") + marker.m_marker +
        QStringLiteral("\n## 1.2 ") + marker.m_marker + QStringLiteral("Beta") + marker.m_marker +
        QStringLiteral("\n### 3.4. ") + marker.m_marker + QStringLiteral("Gamma") + marker.m_marker;
    QCOMPARE(fixture.text(), expected);
    QTest::qWait(800);
    QCOMPARE(fixture.text(), expected);
    marker.m_apply(fixture.edit());
    QCOMPARE(fixture.text(), source);
  }
}

void TestMarkdownEditor::testHeadingSourceDebounce() {
  for (bool keyboard : {false, true}) {
    Fixture fixture(QStringLiteral("## 1. Alpha\n"), 0);
    auto editor = fixture.editor();
    HeadingSnapshot snapshot(*editor);
    editor->setHeadingSectionNumberProvider(headingPrefixes({QStringLiteral("1.")}));
    editor->setHeadingSectionNumberingActive(true);
    QTRY_VERIFY_WITH_TIMEOUT(snapshot.m_numbered, 5000);
    if (keyboard) {
      fixture.select(0, 3, 0, 4);
      QTest::keyClicks(fixture.edit(), QStringLiteral("9"));
    } else {
      editHeadingSource(*editor, 3, 1, QStringLiteral("9"));
    }
    const QString first = QStringLiteral("## 9. Alpha\n");
    QCOMPARE(fixture.text(), first);
    QTest::qWait(200);
    QCOMPARE(fixture.text(), first);
    QElapsedTimer sinceLastEdit;
    qint64 normalizedAt = -1;
    const QString expected = QStringLiteral("## 1. Alphax\n");
    const auto transition =
        connect(editor->document(), &QTextDocument::contentsChanged, editor, [&]() {
          if (normalizedAt < 0 && fixture.text() == expected) {
            normalizedAt = sinceLastEdit.elapsed();
          }
        });
    sinceLastEdit.start();
    if (keyboard) {
      fixture.moveTo(0);
      QTest::keyClicks(fixture.edit(), QStringLiteral("x"));
    } else {
      editHeadingSource(*editor, fixture.blockEnd(0), 0, QStringLiteral("x"));
    }
    const QString twiceEdited = QStringLiteral("## 9. Alphax\n");
    QTest::qWait(200);
    QCOMPARE(fixture.text(), twiceEdited);
    // Highlight-only revision changes cannot make a current full parse stale
    // forever, or restart the source-inactivity interval.
    editor->getHighlighter()->rehighlight();
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), expected, 5000);
    QVERIFY2(normalizedAt >= 500, qPrintable(QString::number(normalizedAt)));
    disconnect(transition);
  }
}

void TestMarkdownEditor::testHeadingSourceCancellationAndLoad() {
  Fixture fixture(QStringLiteral("## Original\n"));
  auto editor = fixture.editor();
  auto doc = editor->document();
  editor->setHeadingSectionNumberingActive(true);
  editor->setHeadingSectionNumberProvider(headingPrefixes({QStringLiteral("1.")}));
  QTest::qWait(200);
  editor->setHeadingSectionNumberingActive(false);
  QTest::qWait(800);
  QCOMPARE(fixture.text(), QStringLiteral("## Original\n"));
  editor->setHeadingSectionNumberingActive(true);
  QCOMPARE(fixture.text(), QStringLiteral("## Original\n"));
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("## 1. Original\n"), 5000);

  editHeadingSource(*editor, 3, 1, QStringLiteral("9"));
  QTest::qWait(200);
  editor->setHeadingSectionNumberProvider({});
  QTest::qWait(800);
  QCOMPARE(fixture.text(), QStringLiteral("## 9. Original\n"));

  editor->setHeadingSectionNumberProvider(headingPrefixes({QStringLiteral("1.")}));
  // Replace the whole document while old prefix positions and a timer are owed.
  for (int load = 0; load < 3; ++load) {
    editor->setText(QStringLiteral("paragraph before\n\n## Previous\n"));
    QTest::qWait(200);
    if (load == 0) {
      editor->setText(QStringLiteral("## New\n"));
    } else if (load == 1) {
      doc->setPlainText(QStringLiteral("## New\n"));
    } else {
      doc->clear();
      QTextCursor cursor(doc);
      cursor.insertText(QStringLiteral("## New\n"));
    }
    // No event-loop turn between loading and the first genuine source edit.
    editHeadingSource(*editor, 6, 0, QStringLiteral("x"));
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("## 1. Newx\n"), 5000);
  }

  // Bare clear must not swallow the next edit even when there is no undo stack.
  doc->setUndoRedoEnabled(false);
  doc->clear();
  QTextCursor cursor(doc);
  cursor.insertText(QStringLiteral("## No undo\n"));
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("## 1. No undo\n"), 5000);
  QVERIFY(!doc->isUndoAvailable());
  QVERIFY(!doc->isRedoAvailable());
}

void TestMarkdownEditor::testHeadingSourceFreshParseAndPublication() {
  Fixture fixture(QStringLiteral("## Before\n"));
  auto editor = fixture.editor();
  auto highlighter = editor->getHighlighter();
  HeadingSnapshot snapshot(*editor);
  QVector<md::HeadingInfo> parsed;
  const auto rawConnection =
      connect(highlighter, &MarkdownHighlighter::headingsUpdated, editor,
              [&parsed](const QVector<md::HeadingInfo> &p_headings) { parsed = p_headings; });
  QTRY_COMPARE_WITH_TIMEOUT(snapshot.titles(), QStringList{QStringLiteral("Before")}, 5000);
  editor->setHeadingSectionNumberProvider(headingPrefixes({QStringLiteral("1.")}));
  editor->setHeadingSectionNumberingActive(true);
  QVERIFY(!snapshot.m_numbered);
  QCOMPARE(snapshot.titles(), QStringList{QStringLiteral("Before")});

  // Invalidate the accepted full result without pumping events. The old heading
  // offset is now in prose; fast block context must not authorize that rewrite.
  editHeadingSource(*editor, 0, 0, QStringLiteral("\U0001F642 shifted prose\n\n"));
  const QString pending = QStringLiteral("\U0001F642 shifted prose\n\n## Before\n");
  QCOMPARE(fixture.text(), pending);
  QTest::qWait(200);
  QCOMPARE(fixture.text(), pending);
  QVERIFY(!snapshot.m_numbered);
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(),
                            QStringLiteral("\U0001F642 shifted prose\n\n## 1. Before\n"), 5000);
  QTRY_VERIFY_WITH_TIMEOUT(snapshot.m_numbered, 5000);
  QCOMPARE(snapshot.m_headings.size(), parsed.size());
  for (int i = 0; i < parsed.size(); ++i) {
    QCOMPARE(snapshot.m_headings[i].m_title, parsed[i].m_title);
    QCOMPARE(snapshot.m_headings[i].m_anchorText, parsed[i].m_anchorText);
    QCOMPARE(snapshot.m_headings[i].m_level, parsed[i].m_level);
    QCOMPARE(snapshot.m_headings[i].m_startPos, parsed[i].m_startPos);
    QCOMPARE(snapshot.m_headings[i].m_endPos, parsed[i].m_endPos);
  }
  QCOMPARE(snapshot.m_headings[0].m_startPos, fixture.text().indexOf(QStringLiteral("##")));
  disconnect(rawConnection);

  // A provider/activation request made on full-parse delivery cannot mutate the
  // source inside that stack, even if a previous request has already aged out.
  editor->setHeadingSectionNumberingActive(false);
  editor->setText(QStringLiteral("## New\n"));
  QTest::qWait(800);
  bool delivered = false;
  bool changedOnStack = false;
  const auto publication = connect(highlighter, &MarkdownHighlighter::headingsUpdated, editor,
                                   [&](const QVector<md::HeadingInfo> &) {
                                     if (delivered) {
                                       return;
                                     }
                                     delivered = true;
                                     editor->setHeadingSectionNumberingActive(true);
                                     changedOnStack = fixture.text() != QStringLiteral("## New\n");
                                   });
  highlighter->updateHighlight();
  QTRY_VERIFY_WITH_TIMEOUT(delivered, 5000);
  QVERIFY(!changedOnStack);
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("## 1. New\n"), 5000);
  disconnect(publication);
}

void TestMarkdownEditor::testHeadingSourceProviderInvalidation() {
  Fixture fixture(QStringLiteral("## Alpha\n"));
  auto editor = fixture.editor();
  HeadingSnapshot snapshot(*editor);
  QTRY_COMPARE_WITH_TIMEOUT(snapshot.m_headings.size(), 1, 5000);
  bool replaced = false;
  editor->setHeadingSectionNumberingActive(true);
  editor->setHeadingSectionNumberProvider([editor, &replaced](const QVector<md::HeadingInfo> &) {
    if (!replaced) {
      replaced = true;
      editor->setHeadingSectionNumberProvider(headingPrefixes({QStringLiteral("2)")}));
    }
    return QVector<QString>{QStringLiteral("1.")};
  });
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("## 2) Alpha\n"), 5000);
  QTRY_VERIFY_WITH_TIMEOUT(snapshot.m_numbered, 5000);
  QTest::qWait(800);
  QCOMPARE(fixture.text(), QStringLiteral("## 2) Alpha\n"));
}

void TestMarkdownEditor::testHeadingSourceUndoRedo_data() {
  QTest::addColumn<bool>("grouped");
  QTest::addColumn<bool>("documentReplay");
  QTest::newRow("grouped-editor") << true << false;
  QTest::newRow("grouped-document") << true << true;
  QTest::newRow("bare-editor") << false << false;
  QTest::newRow("bare-document") << false << true;
}

void TestMarkdownEditor::testHeadingSourceUndoRedo() {
  QFETCH(bool, grouped);
  QFETCH(bool, documentReplay);
  const QString original = QStringLiteral("# Title\n## 1. Alpha\n");
  const QString inserted = QStringLiteral("# Title\n## New\n## 1. Alpha\n");
  const QString numbered = QStringLiteral("# Title\n## 1. New\n## 2. Alpha\n");
  QVector<QString> desired{QString(), QStringLiteral("1.")};
  Fixture fixture(original);
  auto editor = fixture.editor();
  auto doc = editor->document();
  HeadingSnapshot snapshot(*editor);
  editor->setHeadingSectionNumberProvider(
      [&desired](const QVector<md::HeadingInfo> &) { return desired; });
  editor->setHeadingSectionNumberingActive(true);
  QTRY_VERIFY_WITH_TIMEOUT(snapshot.m_numbered, 5000);
  desired = {QString(), QStringLiteral("1."), QStringLiteral("2.")};
  editHeadingSource(*editor, 8, 0, QStringLiteral("## New\n"), grouped);
  QCOMPARE(fixture.text(), inserted);
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), numbered, 5000);
  const auto undo = [&]() {
    if (documentReplay) {
      doc->undo();
    } else {
      fixture.edit()->undo();
    }
  };
  const auto redo = [&]() {
    if (documentReplay) {
      doc->redo();
    } else {
      fixture.edit()->redo();
    }
  };
  undo();
  const bool separateNormalization = fixture.text() == inserted;
  if (grouped) {
    QCOMPARE(fixture.text(), original);
  } else {
    // Qt may not promote a bare insertion into a joined edit block. Both
    // permitted forms must leave a useful, stable undo and redo history.
    QVERIFY(fixture.text() == original || separateNormalization);
  }
  const QString undone = fixture.text();
  const int undoSteps = doc->availableUndoSteps();
  const int redoSteps = doc->availableRedoSteps();
  QVERIFY(doc->isRedoAvailable());
  editor->setHeadingSectionNumberingActive(false);
  editor->setHeadingSectionNumberingActive(true);
  editor->getHighlighter()->updateHighlight();
  fixture.moveTo(0);
  QTest::qWait(800);
  QCOMPARE(fixture.text(), undone);
  QCOMPARE(doc->availableUndoSteps(), undoSteps);
  QCOMPARE(doc->availableRedoSteps(), redoSteps);

  if (separateNormalization) {
    undo();
    QCOMPARE(fixture.text(), original);
    QTest::qWait(800);
    QCOMPARE(fixture.text(), original);
    redo();
    QCOMPARE(fixture.text(), inserted);
    const int intermediateRedo = doc->availableRedoSteps();
    const int intermediateUndo = doc->availableUndoSteps();
    QTest::qWait(800);
    QCOMPARE(fixture.text(), inserted);
    QCOMPARE(doc->availableRedoSteps(), intermediateRedo);
    QCOMPARE(doc->availableUndoSteps(), intermediateUndo);
  }
  redo();
  QCOMPARE(fixture.text(), numbered);
  const int restoredUndo = doc->availableUndoSteps();
  QTest::qWait(800);
  QCOMPARE(fixture.text(), numbered);
  QCOMPARE(doc->availableUndoSteps(), restoredUndo);
  QVERIFY(!doc->isRedoAvailable());
}

void TestMarkdownEditor::testHeadingSourceUndoBeforeDebounceAndBranch() {
  const QString original = QStringLiteral("## 1. Alpha\n");
  Fixture fixture(original);
  auto editor = fixture.editor();
  auto doc = editor->document();
  HeadingSnapshot snapshot(*editor);
  editor->setHeadingSectionNumberProvider(headingPrefixes({QStringLiteral("1.")}));
  editor->setHeadingSectionNumberingActive(true);
  QTRY_VERIFY_WITH_TIMEOUT(snapshot.m_numbered, 5000);
  editHeadingSource(*editor, 3, 1, QStringLiteral("9"));
  QTest::qWait(200);
  doc->undo();
  QCOMPARE(fixture.text(), original);
  const int undoSteps = doc->availableUndoSteps();
  const int redoSteps = doc->availableRedoSteps();
  QTest::qWait(800);
  QCOMPARE(fixture.text(), original);
  QCOMPARE(doc->availableUndoSteps(), undoSteps);
  QCOMPARE(doc->availableRedoSteps(), redoSteps);
  QVERIFY(doc->isRedoAvailable());

  editHeadingSource(*editor, 3, 1, QStringLiteral("8"));
  QVERIFY(!doc->isRedoAvailable());
  editHeadingSource(*editor, fixture.blockEnd(0), 0, QStringLiteral(" branch"));
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("## 1. Alpha branch\n"), 5000);
  fixture.edit()->undo();
  QCOMPARE(fixture.text(), QStringLiteral("## 8. Alpha\n"));
  QTest::qWait(800);
  QCOMPARE(fixture.text(), QStringLiteral("## 8. Alpha\n"));
  QVERIFY(doc->isRedoAvailable());
}

void TestMarkdownEditor::testHeadingSourceExplicitHistory() {
  const QString original = QStringLiteral("## Alpha\n");
  const QString edited = QStringLiteral("## Alpha\nprose\n");
  Fixture fixture(original);
  auto editor = fixture.editor();
  auto doc = editor->document();
  editHeadingSource(*editor, original.size(), 0, QStringLiteral("prose\n"));
  QCOMPARE(fixture.text(), edited);
  editor->setHeadingSectionNumberProvider(headingPrefixes({QStringLiteral("1.")}));
  editor->setHeadingSectionNumberingActive(true);
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("## 1. Alpha\nprose\n"), 5000);
  doc->undo();
  QCOMPARE(fixture.text(), edited);
  const int undoSteps = doc->availableUndoSteps();
  const int redoSteps = doc->availableRedoSteps();
  editor->getHighlighter()->rehighlight();
  editor->setHeadingSectionNumberingActive(false);
  editor->setHeadingSectionNumberingActive(true);
  QTest::qWait(800);
  QCOMPARE(fixture.text(), edited);
  QCOMPARE(doc->availableUndoSteps(), undoSteps);
  QCOMPARE(doc->availableRedoSteps(), redoSteps);
  doc->undo();
  QCOMPARE(fixture.text(), original);

  // An explicit provider/pattern change is the only non-source event here
  // that intentionally clears replay suppression and discards the redo branch.
  editor->setHeadingSectionNumberProvider(headingPrefixes({QStringLiteral("1)")}));
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("## 1) Alpha\n"), 5000);
  QVERIFY(!doc->isRedoAvailable());
  editor->setHeadingSectionNumberProvider(headingPrefixes({QStringLiteral("1")}));
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("## 1 Alpha\n"), 5000);
  doc->undo();
  QCOMPARE(fixture.text(), QStringLiteral("## 1) Alpha\n"));
  QTest::qWait(800);
  QCOMPARE(fixture.text(), QStringLiteral("## 1) Alpha\n"));
  doc->undo();
  QCOMPARE(fixture.text(), original);
}

void TestMarkdownEditor::testHeadingSourceCursorAndSelection_data() {
  QTest::addColumn<QString>("source");
  QTest::addColumn<int>("anchor");
  QTest::addColumn<int>("position");
  QTest::addColumn<int>("mappedAnchor");
  QTest::addColumn<int>("mappedPosition");
  QTest::addColumn<QString>("selected");
  const QString insertion = QStringLiteral("## Alpha\n## Beta\n");
  QTest::newRow("caret-at-insertion") << insertion << 3 << 3 << 6 << 6 << QString();
  QTest::newRow("forward-title") << insertion << 3 << 8 << 6 << 11 << QStringLiteral("Alpha");
  QTest::newRow("backward-title") << insertion << 8 << 3 << 11 << 6 << QStringLiteral("Alpha");
  QTest::newRow("upper-endpoint-at-insertion")
      << insertion << 0 << 12 << 0 << 15 << QStringLiteral("## 1. Alpha\u2029## ");
  QTest::newRow("backward-upper-endpoint-at-insertion")
      << insertion << 12 << 0 << 15 << 0 << QStringLiteral("## 1. Alpha\u2029## ");
  QTest::newRow("both-insertion-boundaries")
      << insertion << 3 << 12 << 6 << 15 << QStringLiteral("Alpha\u2029## ");
  QTest::newRow("caret-at-later-insertion") << insertion << 12 << 12 << 18 << 18 << QString();
  const QString replacement = QStringLiteral("## 123456. Alpha\n## 42) Beta\n");
  QTest::newRow("inside-prefix-retains-offset") << replacement << 5 << 5 << 5 << 5 << QString();
  QTest::newRow("inside-prefix-clamps-to-end") << replacement << 10 << 10 << 6 << 6 << QString();
  QTest::newRow("selection-inside-prefix-clamps")
      << replacement << 10 << 4 << 6 << 4 << QStringLiteral(". ");
  QTest::newRow("caret-after-replaced-prefix") << replacement << 16 << 16 << 11 << 11 << QString();
}

void TestMarkdownEditor::testHeadingSourceCursorAndSelection() {
  QFETCH(QString, source);
  QFETCH(int, anchor);
  QFETCH(int, position);
  QFETCH(int, mappedAnchor);
  QFETCH(int, mappedPosition);
  QFETCH(QString, selected);
  Fixture fixture(source);
  auto editor = fixture.editor();
  selectHeadingSource(*editor, anchor, position);
  editor->setHeadingSectionNumberProvider(
      headingPrefixes({QStringLiteral("1."), QStringLiteral("2.")}));
  editor->setHeadingSectionNumberingActive(true);
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("## 1. Alpha\n## 2. Beta\n"), 5000);
  const auto cursor = fixture.edit()->textCursor();
  QCOMPARE(cursor.anchor(), mappedAnchor);
  QCOMPARE(cursor.position(), mappedPosition);
  QCOMPARE(cursor.selectedText(), selected);
  QCOMPARE(fixture.edit()->selectedText(), selected);
}

void TestMarkdownEditor::testHeadingSourceOverriddenSelectionAndScroll() {
  {
    Fixture fixture(QStringLiteral("## Alpha\n## Beta\n"), 0, 2);
    auto editor = fixture.editor();
    fixture.edit()->setOverriddenSelection(3, 12);
    QVERIFY(!fixture.edit()->textCursor().hasSelection());
    editor->setHeadingSectionNumberProvider(
        headingPrefixes({QStringLiteral("1."), QStringLiteral("2.")}));
    editor->setHeadingSectionNumberingActive(true);
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("## 1. Alpha\n## 2. Beta\n"), 5000);
    QCOMPARE(fixture.edit()->textCursor().position(), 2);
    QVERIFY(!fixture.edit()->textCursor().hasSelection());
    QCOMPARE(fixture.edit()->getSelection().start(), 6);
    QCOMPARE(fixture.edit()->getSelection().end(), 15);
    QCOMPARE(fixture.edit()->selectedText(), QStringLiteral("Alpha\u2029## "));
  }
  {
    Fixture fixture(QStringLiteral("## Alpha\n## Beta\n"));
    auto editor = fixture.editor();
    selectHeadingSource(*editor, 8, 3);
    fixture.edit()->setOverriddenSelection(12, 16);
    editor->setHeadingSectionNumberProvider(
        headingPrefixes({QStringLiteral("1."), QStringLiteral("2.")}));
    editor->setHeadingSectionNumberingActive(true);
    QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("## 1. Alpha\n## 2. Beta\n"), 5000);
    QCOMPARE(fixture.edit()->textCursor().anchor(), 11);
    QCOMPARE(fixture.edit()->textCursor().position(), 6);
    QCOMPARE(fixture.edit()->textCursor().selectedText(), QStringLiteral("Alpha"));
    QCOMPARE(fixture.edit()->getSelection().start(), 18);
    QCOMPARE(fixture.edit()->getSelection().end(), 22);
    QCOMPARE(fixture.edit()->selectedText(), QStringLiteral("Beta"));
  }
  const QString filler =
      QStringLiteral("long unchanged paragraph ").repeated(30) + QLatin1Char('\n');
  const QString source = QStringLiteral("## Alpha\n") + filler.repeated(80);
  Fixture fixture(source, 0, 3);
  auto editor = fixture.editor();
  auto edit = fixture.edit();
  editor->resize(480, 240);
  edit->setLineWrapMode(QTextEdit::NoWrap);
  editor->show();
  QVERIFY(QTest::qWaitForWindowExposed(editor));
  HeadingSnapshot snapshot(*editor);
  QSignalSpy completed(editor->getHighlighter(), &MarkdownHighlighter::highlightCompleted);
  editor->getHighlighter()->updateHighlight();
  QTRY_COMPARE_WITH_TIMEOUT(snapshot.m_headings.size(), 1, 5000);
  QTRY_VERIFY_WITH_TIMEOUT(!completed.isEmpty(), 5000);
  completed.clear();
  QTRY_VERIFY_WITH_TIMEOUT(edit->verticalScrollBar()->maximum() > 100, 5000);
  QTRY_VERIFY_WITH_TIMEOUT(edit->horizontalScrollBar()->maximum() > 100, 5000);
  edit->verticalScrollBar()->setValue(100);
  edit->horizontalScrollBar()->setValue(100);
  editor->setHeadingSectionNumberProvider(headingPrefixes({QStringLiteral("1.")}));
  editor->setHeadingSectionNumberingActive(true);
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("## 1. Alpha\n") + filler.repeated(80),
                            5000);
  QCOMPARE(edit->verticalScrollBar()->value(), 100);
  QCOMPARE(edit->horizontalScrollBar()->value(), 100);
  QCOMPARE(edit->textCursor().position(), 6);
  QTRY_VERIFY_WITH_TIMEOUT(!completed.isEmpty(), 5000);
  QCOMPARE(edit->verticalScrollBar()->value(), 100);
  QCOMPARE(edit->horizontalScrollBar()->value(), 100);
  for (int pass = 0; pass < 2; ++pass) {
    completed.clear();
    editor->getHighlighter()->updateHighlight();
    QTRY_VERIFY_WITH_TIMEOUT(!completed.isEmpty(), 5000);
    QCOMPARE(edit->verticalScrollBar()->value(), 100);
    QCOMPARE(edit->horizontalScrollBar()->value(), 100);
    QCOMPARE(edit->textCursor().position(), 6);
  }

  // User navigation owns the viewport again; later highlighting must not
  // restore the numbering pass's old scroll position.
  QTest::keyClick(edit, Qt::Key_End, Qt::ControlModifier);
  QCOMPARE(edit->textCursor().position(), editor->document()->characterCount() - 1);
  QVERIFY(edit->viewport()->rect().contains(edit->cursorRect().center()));
  const int navigationScroll = edit->verticalScrollBar()->value();
  QVERIFY(navigationScroll > 100);
  completed.clear();
  editor->getHighlighter()->updateHighlight();
  QTRY_VERIFY_WITH_TIMEOUT(!completed.isEmpty(), 5000);
  QCOMPARE(edit->verticalScrollBar()->value(), navigationScroll);
}

void TestMarkdownEditor::testHeadingSourceInputMethodDeferral() {
  const QString source = QStringLiteral("## Alpha\n\nprose\n");
  Fixture fixture(source, 2);
  auto editor = fixture.editor();
  auto edit = fixture.edit();
  editor->resize(640, 480);
  editor->show();
  editor->activateWindow();
  edit->setFocus();
  QTRY_VERIFY_WITH_TIMEOUT(edit->hasFocus(), 5000);
  HeadingSnapshot snapshot(*editor);
  editor->setHeadingSectionNumberProvider(headingPrefixes({QStringLiteral("1.")}));
  editor->setHeadingSectionNumberingActive(true);
  QInputMethodEvent preedit(QStringLiteral("\u3042"), QList<QInputMethodEvent::Attribute>());
  QCoreApplication::sendEvent(edit, &preedit);
  auto block = editor->document()->findBlockByNumber(2);
  QVERIFY(block.layout());
  QCOMPARE(block.layout()->preeditAreaText(), QStringLiteral("\u3042"));
  const int position = edit->textCursor().position();
  QTest::qWait(800);
  QCOMPARE(fixture.text(), source);
  QCOMPARE(block.layout()->preeditAreaText(), QStringLiteral("\u3042"));
  QCOMPARE(edit->textCursor().position(), position);
  QVERIFY(!snapshot.m_numbered);
  // End composition without a source edit: the input-method event itself must
  // release the owed pass, including when preedit was not in a heading block.
  QInputMethodEvent cancel;
  QCoreApplication::sendEvent(edit, &cancel);
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("## 1. Alpha\n\nprose\n"), 5000);
  QCOMPARE(editor->document()->findBlockByNumber(2).layout()->preeditAreaText(), QString());
  QCOMPARE(edit->textCursor().position(), position + 3);
}

void TestMarkdownEditor::testHeadingSourcePreviewFocusDeferral() {
  auto config = makeConfig();
  config->m_inplacePreviewSources |= MarkdownEditorConfig::Table;
  VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());
  editor.resize(640, 480);
  editor.show();
  editor.activateWindow();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  const QString source = QStringLiteral("## Alpha\n\n") + c_tableSource;
  editor.setText(source);
  auto edit = editor.getTextEdit();
  PreviewWidget *preview = nullptr;
  QTRY_VERIFY_WITH_TIMEOUT((preview = edit->viewport()->findChild<PreviewWidget *>()) != nullptr,
                           5000);
  auto sheet = preview->findChild<QTextEdit *>();
  QVERIFY(sheet);
  sheet->setFocus();
  QTRY_VERIFY_WITH_TIMEOUT(sheet->hasFocus(), 5000);
  QVERIFY(edit->isViewportWidgetFocused());
  editor.setHeadingSectionNumberProvider(headingPrefixes({QStringLiteral("1.")}));
  editor.setHeadingSectionNumberingActive(true);
  QTest::qWait(800);
  QCOMPARE(editor.document()->toPlainText(), source);
  QVERIFY(sheet->hasFocus());
  edit->setFocus();
  QTRY_VERIFY_WITH_TIMEOUT(edit->hasFocus(), 5000);
  QTRY_COMPARE_WITH_TIMEOUT(editor.document()->toPlainText(),
                            QStringLiteral("## 1. Alpha\n\n") + c_tableSource, 5000);
}

void TestMarkdownEditor::testHeadingSourceLayoutDeferral() {
  Fixture fixture(QStringLiteral("## Alpha\n"));
  auto editor = fixture.editor();
  auto doc = editor->document();
  HeadingSnapshot snapshot(*editor);
  QTRY_COMPARE_WITH_TIMEOUT(snapshot.m_headings.size(), 1, 5000);
  editor->setHeadingSectionNumberProvider(headingPrefixes({QStringLiteral("1.")}));
  QTest::qWait(800);
  bool entered = false;
  bool changedDuringLayout = false;
  // Use a real Qt layout notification and a bounded nested event loop. The
  // inline isBusy() observer needs no private implementation linked/exported.
  const auto layoutNotification = connect(
      doc->documentLayout(), &QAbstractTextDocumentLayout::update, editor, [&](const QRectF &) {
        if (entered || !editor->documentLayout()->isBusy()) {
          return;
        }
        entered = true;
        editor->setHeadingSectionNumberingActive(true);
        QTest::qWait(650);
        changedDuringLayout = fixture.text() != QStringLiteral("## Alpha\n");
      });
  doc->markContentsDirty(0, doc->characterCount());
  QTRY_VERIFY_WITH_TIMEOUT(entered, 5000);
  QVERIFY(!changedDuringLayout);
  disconnect(layoutNotification);
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("## 1. Alpha\n"), 5000);
  QTRY_VERIFY_WITH_TIMEOUT(snapshot.m_numbered, 5000);
}

void TestMarkdownEditor::testHeadingSourceGuaranteeReset() {
  Fixture fixture(QStringLiteral("## Alpha\n"));
  auto editor = fixture.editor();
  HeadingSnapshot snapshot(*editor);
  editor->setHeadingSectionNumberProvider(headingPrefixes({QStringLiteral("1.")}));
  editor->setHeadingSectionNumberingActive(true);
  QTRY_VERIFY_WITH_TIMEOUT(snapshot.m_numbered, 5000);
  QCOMPARE(snapshot.titles(), QStringList{QStringLiteral("1. Alpha")});
  editor->setHeadingSectionNumberingActive(false);
  editor->setText(QString());
  QTRY_VERIFY_WITH_TIMEOUT(snapshot.m_headings.isEmpty(), 5000);
  QVERIFY(!snapshot.m_numbered);
  editor->setText(QStringLiteral("# Title\n"));
  editor->setHeadingSectionNumberProvider(headingPrefixes({QString()}));
  QTRY_COMPARE_WITH_TIMEOUT(snapshot.titles(), QStringList{QStringLiteral("Title")}, 5000);
  QVERIFY(!snapshot.m_numbered);
  editor->setText(QStringLiteral("## 1. Alpha\n"));
  editor->setHeadingSectionNumberProvider(headingPrefixes({QStringLiteral("1.")}));
  QTRY_VERIFY_WITH_TIMEOUT(snapshot.m_numbered, 5000);
  // The guarantee describes actual current source, not whether edits are active.
  QCOMPARE(snapshot.m_source, QStringLiteral("## 1. Alpha\n"));
  editor->setHeadingSectionNumberProvider({});
  QTRY_VERIFY_WITH_TIMEOUT(!snapshot.m_numbered, 5000);
  QCOMPARE(snapshot.titles(), QStringList{QStringLiteral("1. Alpha")});
  editor->setHeadingSectionNumberProvider(headingPrefixes({QString()}));
  QTest::qWait(800);
  QVERIFY(!snapshot.m_numbered);
  QCOMPARE(fixture.text(), QStringLiteral("## 1. Alpha\n"));
}

void TestMarkdownEditor::testHeadingSourceTableCoexistence() {
  VMarkdownEditor editor(makeTableSourceConfig(), QSharedPointer<TextEditorParameters>::create());
  const QString source = QStringLiteral("## Alpha\n\n") + c_tableSource;
  editor.setText(source);
  HeadingSnapshot snapshot(editor);
  QTRY_COMPARE_WITH_TIMEOUT(snapshot.m_headings.size(), 1, 5000);
  editor.setHeadingSectionNumberProvider(headingPrefixes({QStringLiteral("1.")}));
  editor.setHeadingSectionNumberingActive(true);
  replaceTableSource(editor, 4, 2, 1, QStringLiteral("z"));
  selectTableSource(editor, 4, 3, 4, 3);
  const QString expected = QStringLiteral("## 1. Alpha\n\n") + c_tableSourceAligned;
  QTRY_COMPARE_WITH_TIMEOUT(editor.document()->toPlainText(), expected, 5000);
  QTRY_VERIFY_WITH_TIMEOUT(snapshot.m_numbered, 5000);
  QTest::qWait(250);
  const int revision = editor.document()->revision();
  const int undoSteps = editor.document()->availableUndoSteps();
  const auto cursor = editor.getTextEdit()->textCursor();
  QTest::qWait(1000);
  QCOMPARE(editor.document()->toPlainText(), expected);
  QCOMPARE(editor.document()->revision(), revision);
  QCOMPARE(editor.document()->availableUndoSteps(), undoSteps);
  QCOMPARE(editor.getTextEdit()->textCursor().position(), cursor.position());
  QCOMPARE(editor.getTextEdit()->textCursor().anchor(), cursor.anchor());
}

void TestMarkdownEditor::testHeadingSourceRemovalRestoresAuthored() {
  const QString source = QStringLiteral(
      "# Title\n## Fresh\n## 42)  Authored\n## 3. Matching\n\n7\\.  Setext\n-----\n");
  const QString numbered = QStringLiteral(
      "# Title\n## 1. Fresh\n## 2. Authored\n## 3. Matching\n\n4\\. Setext\n-----\n");
  Fixture fixture(source);
  auto editor = fixture.editor();
  auto doc = editor->document();
  editor->setHeadingSectionNumberProvider(
      headingPrefixes({QString(), QStringLiteral("1."), QStringLiteral("2."), QStringLiteral("3."),
                       QStringLiteral("4.")}));
  editor->setHeadingSectionNumberingActive(true);
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), numbered, 5000);
  editor->setHeadingSectionNumberProvider({});
  editor->setHeadingSectionNumberingActive(false);
  QCOMPARE(editor->removeHeadingSectionNumbers(), HeadingRemoval::Removed);
  QCOMPARE(fixture.text(), source);
  doc->undo();
  QCOMPARE(fixture.text(), numbered);
  doc->redo();
  QCOMPARE(fixture.text(), source);
  // Hosts can roll back a failed hidden-editor buffer commit synchronously,
  // and the exact rollback frontier must be removable again without a provider.
  doc->undo();
  QCOMPARE(editor->removeHeadingSectionNumbers(), HeadingRemoval::Removed);
  QCOMPARE(fixture.text(), source);
  doc->setModified(false);
  const int undo = doc->availableUndoSteps();
  const int revision = doc->revision();
  QSignalSpy changed(fixture.edit(), &VTextEdit::contentsChanged);
  QCOMPARE(editor->removeHeadingSectionNumbers(), HeadingRemoval::Unchanged);
  QCOMPARE(doc->availableUndoSteps(), undo);
  QCOMPARE(doc->revision(), revision);
  QVERIFY(!doc->isModified());
  QVERIFY(changed.isEmpty());
}

void TestMarkdownEditor::testHeadingSourceRemovalMatchingIsUnchanged() {
  const QString source = QStringLiteral("## 1. Authored\n");
  Fixture fixture(source);
  auto editor = fixture.editor();
  auto doc = editor->document();
  HeadingSnapshot snapshot(*editor);
  editor->setHeadingSectionNumberProvider(headingPrefixes({QStringLiteral("1.")}));
  editor->setHeadingSectionNumberingActive(true);
  QTRY_VERIFY_WITH_TIMEOUT(snapshot.m_numbered, 5000);
  editor->setHeadingSectionNumberProvider({});
  doc->setModified(false);
  const int undo = doc->availableUndoSteps();
  QCOMPARE(editor->removeHeadingSectionNumbers(), HeadingRemoval::Unchanged);
  QCOMPARE(fixture.text(), source);
  QCOMPARE(doc->availableUndoSteps(), undo);
  QVERIFY(!doc->isModified());
}

void TestMarkdownEditor::testHeadingSourceRemovalRenumberAndPattern() {
  Fixture fixture(QStringLiteral("## 42)  Original\n"));
  auto editor = fixture.editor();
  QVector<QString> desired{QStringLiteral("1.")};
  editor->setHeadingSectionNumberProvider(
      [&desired](const QVector<md::HeadingInfo> &) { return desired; });
  editor->setHeadingSectionNumberingActive(true);
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("## 1. Original\n"), 5000);
  desired = {QStringLiteral("1."), QStringLiteral("2.")};
  editHeadingSource(*editor, 0, 0, QStringLiteral("## New\n"));
  const QString numbered = QStringLiteral("## 1. New\n## 2. Original\n");
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), numbered, 5000);
  editor->setHeadingSectionNumberProvider(
      headingPrefixes({QStringLiteral("1)"), QStringLiteral("2)")}));
  const QString patterned = QStringLiteral("## 1) New\n## 2) Original\n");
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), patterned, 5000);
  editor->setHeadingSectionNumberProvider({});
  editor->document()->undo();
  QCOMPARE(fixture.text(), numbered);
  editor->document()->redo();
  QCOMPARE(fixture.text(), patterned);
  QCOMPARE(editor->removeHeadingSectionNumbers(), HeadingRemoval::Removed);
  QCOMPARE(fixture.text(), QStringLiteral("## New\n## 42)  Original\n"));
  editor->document()->undo();
  QCOMPARE(fixture.text(), patterned);
  editor->document()->undo();
  QCOMPARE(fixture.text(), numbered);
  editor->document()->undo();
  QCOMPARE(fixture.text(), QStringLiteral("## 1. Original\n"));
  QCOMPARE(editor->removeHeadingSectionNumbers(), HeadingRemoval::Removed);
  QCOMPARE(fixture.text(), QStringLiteral("## 42)  Original\n"));
}

void TestMarkdownEditor::testHeadingSourceRemovalTracksOrdinaryEdits() {
  Fixture fixture(QStringLiteral("intro\n\n## Alpha\n\nend\n"));
  auto editor = fixture.editor();
  auto doc = editor->document();
  editor->setHeadingSectionNumberProvider(headingPrefixes({QStringLiteral("1.")}));
  editor->setHeadingSectionNumberingActive(true);
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("intro\n\n## 1. Alpha\n\nend\n"), 5000);
  editor->setHeadingSectionNumberProvider({});
  editor->setHeadingSectionNumberingActive(false);
  editHeadingSource(*editor, fixture.blockEnd(2), 0, QStringLiteral(" title"));
  editHeadingSource(*editor, 0, 0, QStringLiteral("before\n"));
  QTextCursor cursor(doc);
  cursor.beginEditBlock();
  cursor.setPosition(doc->characterCount() - 1);
  cursor.insertText(QStringLiteral("]"));
  cursor.setPosition(0);
  cursor.insertText(QStringLiteral("["));
  cursor.endEditBlock();
  const QString numbered = QStringLiteral("[before\nintro\n\n## 1. Alpha title\n\nend\n]");
  QCOMPARE(fixture.text(), numbered);
  QCOMPARE(editor->removeHeadingSectionNumbers(), HeadingRemoval::Removed);
  QCOMPARE(fixture.text(), QStringLiteral("[before\nintro\n\n## Alpha title\n\nend\n]"));
  doc->undo();
  QCOMPARE(fixture.text(), numbered);
  doc->undo();
  QCOMPARE(fixture.text(), QStringLiteral("before\nintro\n\n## 1. Alpha title\n\nend\n"));
  doc->undo();
  QCOMPARE(fixture.text(), QStringLiteral("intro\n\n## 1. Alpha title\n\nend\n"));
  QCOMPARE(editor->removeHeadingSectionNumbers(), HeadingRemoval::Removed);
  QCOMPARE(fixture.text(), QStringLiteral("intro\n\n## Alpha title\n\nend\n"));
  doc->undo();
  doc->undo();
  QCOMPARE(fixture.text(), QStringLiteral("intro\n\n## 1. Alpha\n\nend\n"));
  QCOMPARE(editor->removeHeadingSectionNumbers(), HeadingRemoval::Removed);
  QCOMPARE(fixture.text(), QStringLiteral("intro\n\n## Alpha\n\nend\n"));
}

void TestMarkdownEditor::testHeadingSourceRemovalManualOverride() {
  Fixture fixture(QStringLiteral("## Alpha\n## Beta\n"));
  auto editor = fixture.editor();
  auto doc = editor->document();
  editor->setHeadingSectionNumberProvider(
      headingPrefixes({QStringLiteral("1."), QStringLiteral("2.")}));
  editor->setHeadingSectionNumberingActive(true);
  const QString numbered = QStringLiteral("## 1. Alpha\n## 2. Beta\n");
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), numbered, 5000);
  editor->setHeadingSectionNumberProvider({});
  editHeadingSource(*editor, 3, 3, QStringLiteral("77)  "));
  QCOMPARE(editor->removeHeadingSectionNumbers(), HeadingRemoval::Removed);
  QCOMPARE(fixture.text(), QStringLiteral("## 77)  Alpha\n## Beta\n"));
  doc->undo();
  doc->undo();
  QCOMPARE(fixture.text(), numbered);
  QCOMPARE(editor->removeHeadingSectionNumbers(), HeadingRemoval::Removed);
  QCOMPARE(fixture.text(), QStringLiteral("## Alpha\n## Beta\n"));

  // A later automatic replacement owns the newly authored prefix, not the
  // first generation's original empty prefix.
  editor->setHeadingSectionNumberProvider(
      headingPrefixes({QStringLiteral("1."), QStringLiteral("2.")}));
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), numbered, 5000);
  editHeadingSource(*editor, 3, 3, QStringLiteral("77)  "));
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), numbered, 5000);
  editor->setHeadingSectionNumberProvider({});
  QCOMPARE(editor->removeHeadingSectionNumbers(), HeadingRemoval::Removed);
  QCOMPARE(fixture.text(), QStringLiteral("## 77)  Alpha\n## Beta\n"));
}

void TestMarkdownEditor::testHeadingSourceRemovalReplacementAndHistory() {
  const QString source = QStringLiteral("## Alpha\n## Beta\n");
  const QString numbered = QStringLiteral("## 1. Alpha\n## 2. Beta\n");
  Fixture fixture(source);
  auto editor = fixture.editor();
  auto doc = editor->document();
  editor->setHeadingSectionNumberProvider(
      headingPrefixes({QStringLiteral("1."), QStringLiteral("2.")}));
  editor->setHeadingSectionNumberingActive(true);
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), numbered, 5000);
  editor->setHeadingSectionNumberProvider({});
  doc->undo();
  QCOMPARE(fixture.text(), source);
  QCOMPARE(editor->removeHeadingSectionNumbers(), HeadingRemoval::Unchanged);
  doc->redo();
  QCOMPARE(fixture.text(), numbered);
  // Identical copied source is not proof of identity. Replacing a heading
  // relinquishes its lineage without sacrificing untouched adjacent headings.
  editHeadingSource(*editor, 0, 12, QStringLiteral("## 1. Alpha\n"));
  QCOMPARE(fixture.text(), numbered);
  QCOMPARE(editor->removeHeadingSectionNumbers(), HeadingRemoval::Removed);
  QCOMPARE(fixture.text(), QStringLiteral("## 1. Alpha\n## Beta\n"));
  doc->undo();
  doc->undo();
  QCOMPARE(fixture.text(), numbered);
  QCOMPARE(editor->removeHeadingSectionNumbers(), HeadingRemoval::Removed);
  QCOMPARE(fixture.text(), source);
}

void TestMarkdownEditor::testHeadingSourceRemovalDeletionAndBranch() {
  const QString numbered = QStringLiteral("## 1. Alpha\n## 2. Beta\n");
  Fixture fixture(QStringLiteral("## Alpha\n## Beta\n"));
  auto editor = fixture.editor();
  auto doc = editor->document();
  editor->setHeadingSectionNumberProvider(
      headingPrefixes({QStringLiteral("1."), QStringLiteral("2.")}));
  editor->setHeadingSectionNumberingActive(true);
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), numbered, 5000);
  editor->setHeadingSectionNumberProvider({});
  editHeadingSource(*editor, 0, 12, QString());
  QCOMPARE(fixture.text(), QStringLiteral("## 2. Beta\n"));
  QCOMPARE(editor->removeHeadingSectionNumbers(), HeadingRemoval::Removed);
  QCOMPARE(fixture.text(), QStringLiteral("## Beta\n"));
  doc->undo();
  doc->undo();
  QCOMPARE(fixture.text(), numbered);
  doc->redo();
  QCOMPARE(fixture.text(), QStringLiteral("## 2. Beta\n"));
  doc->undo();
  QCOMPARE(fixture.text(), numbered);
  editHeadingSource(*editor, fixture.blockEnd(1), 0, QStringLiteral(" branch"));
  QVERIFY(!doc->isRedoAvailable());
  QCOMPARE(editor->removeHeadingSectionNumbers(), HeadingRemoval::Removed);
  QCOMPARE(fixture.text(), QStringLiteral("## Alpha\n## Beta branch\n"));
  doc->undo();
  QCOMPARE(fixture.text(), QStringLiteral("## 1. Alpha\n## 2. Beta branch\n"));
  doc->redo();
  QCOMPARE(fixture.text(), QStringLiteral("## Alpha\n## Beta branch\n"));
}

void TestMarkdownEditor::testHeadingSourceRemovalReloadAndHistoryClear() {
  const QString source = QStringLiteral("## Alpha\n");
  const QString numbered = QStringLiteral("## 1. Alpha\n");
  Fixture fixture(source);
  auto editor = fixture.editor();
  auto doc = editor->document();
  editor->setHeadingSectionNumberProvider(headingPrefixes({QStringLiteral("1.")}));
  editor->setHeadingSectionNumberingActive(true);
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), numbered, 5000);
  editor->setHeadingSectionNumberProvider({});
  doc->clearUndoRedoStacks();
  QCOMPARE(editor->removeHeadingSectionNumbers(), HeadingRemoval::Removed);
  QCOMPARE(fixture.text(), source);
  doc->undo();
  QCOMPARE(fixture.text(), numbered);
  QVERIFY(!doc->isUndoAvailable());
  editHeadingSource(*editor, fixture.blockEnd(0), 0, QStringLiteral(" edited"));
  QCOMPARE(editor->removeHeadingSectionNumbers(), HeadingRemoval::Removed);
  QCOMPARE(fixture.text(), QStringLiteral("## Alpha edited\n"));
  doc->undo();
  const QString reloaded = fixture.text();
  editor->setText(reloaded);
  doc->setModified(false);
  QCOMPARE(editor->removeHeadingSectionNumbers(), HeadingRemoval::Unchanged);
  QCOMPARE(fixture.text(), reloaded);
  QVERIFY(!doc->isModified());
  QVERIFY(!doc->isUndoAvailable());
}

void TestMarkdownEditor::testHeadingSourceRemovalBareAtx_data() {
  QTest::addColumn<bool>("withTitle");
  QTest::newRow("restore-bare-marker") << false;
  QTest::newRow("retain-title-separator") << true;
}

void TestMarkdownEditor::testHeadingSourceRemovalBareAtx() {
  QFETCH(bool, withTitle);
  Fixture fixture(QStringLiteral("##\n"));
  auto editor = fixture.editor();
  editor->setHeadingSectionNumberProvider(headingPrefixes({QStringLiteral("1.")}));
  editor->setHeadingSectionNumberingActive(true);
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("## 1. \n"), 5000);
  editor->setHeadingSectionNumberProvider(headingPrefixes({QStringLiteral("1)")}));
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), QStringLiteral("## 1) \n"), 5000);
  editor->setHeadingSectionNumberProvider({});
  if (withTitle) {
    editHeadingSource(*editor, fixture.blockEnd(0), 0, QStringLiteral("Title"));
  }
  QCOMPARE(editor->removeHeadingSectionNumbers(), HeadingRemoval::Removed);
  QCOMPARE(fixture.text(), withTitle ? QStringLiteral("## Title\n") : QStringLiteral("##\n"));
}

void TestMarkdownEditor::testHeadingSourceRemovalSelectionAndScroll() {
  const QString filler =
      QStringLiteral("long unchanged paragraph ").repeated(30) + QLatin1Char('\n');
  const QString source = QStringLiteral("## Alpha\n## Beta\n") + filler.repeated(80);
  Fixture fixture(source);
  auto editor = fixture.editor();
  auto edit = fixture.edit();
  editor->resize(480, 240);
  edit->setLineWrapMode(QTextEdit::NoWrap);
  editor->show();
  QVERIFY(QTest::qWaitForWindowExposed(editor));
  editor->setHeadingSectionNumberProvider(
      headingPrefixes({QStringLiteral("1."), QStringLiteral("2.")}));
  editor->setHeadingSectionNumberingActive(true);
  QTRY_COMPARE_WITH_TIMEOUT(
      fixture.text(), QStringLiteral("## 1. Alpha\n## 2. Beta\n") + filler.repeated(80), 5000);
  editor->setHeadingSectionNumberProvider({});
  selectHeadingSource(*editor, 11, 6);
  edit->setOverriddenSelection(18, 22);
  QTRY_VERIFY(edit->horizontalScrollBar()->maximum() > 100);
  QTRY_VERIFY(edit->verticalScrollBar()->maximum() > 100);
  edit->horizontalScrollBar()->setValue(100);
  edit->verticalScrollBar()->setValue(100);
  QCOMPARE(editor->removeHeadingSectionNumbers(), HeadingRemoval::Removed);
  QCOMPARE(fixture.text(), source);
  QCOMPARE(edit->textCursor().anchor(), 8);
  QCOMPARE(edit->textCursor().position(), 3);
  QCOMPARE(edit->textCursor().selectedText(), QStringLiteral("Alpha"));
  QCOMPARE(edit->getSelection().start(), 12);
  QCOMPARE(edit->getSelection().end(), 16);
  QCOMPARE(edit->selectedText(), QStringLiteral("Beta"));
  QCOMPARE(edit->horizontalScrollBar()->value(), 100);
  QCOMPARE(edit->verticalScrollBar()->value(), 100);
  QSignalSpy completed(editor->getHighlighter(), &MarkdownHighlighter::highlightCompleted);
  editor->getHighlighter()->updateHighlight();
  QTRY_VERIFY_WITH_TIMEOUT(!completed.isEmpty(), 5000);
  QCOMPARE(edit->horizontalScrollBar()->value(), 100);
  QCOMPARE(edit->verticalScrollBar()->value(), 100);
}

void TestMarkdownEditor::testHeadingSourceRemovalUnavailable() {
  const QString source = QStringLiteral("## Alpha\n\nprose\n");
  const QString numbered = QStringLiteral("## 1. Alpha\n\nprose\n");
  Fixture fixture(source, 2);
  auto editor = fixture.editor();
  auto edit = fixture.edit();
  auto doc = editor->document();
  editor->resize(640, 480);
  editor->show();
  editor->activateWindow();
  edit->setFocus();
  QTRY_VERIFY_WITH_TIMEOUT(edit->hasFocus(), 5000);
  editor->setHeadingSectionNumberProvider(headingPrefixes({QStringLiteral("1.")}));
  editor->setHeadingSectionNumberingActive(true);
  QTRY_COMPARE_WITH_TIMEOUT(fixture.text(), numbered, 5000);
  editor->setHeadingSectionNumberProvider({});
  const int undo = doc->availableUndoSteps();
  editor->setReadOnly(true);
  QCOMPARE(editor->removeHeadingSectionNumbers(), HeadingRemoval::Unavailable);
  QCOMPARE(fixture.text(), numbered);
  QCOMPARE(doc->availableUndoSteps(), undo);
  editor->setReadOnly(false);
  QInputMethodEvent preedit(QStringLiteral("\u3042"), QList<QInputMethodEvent::Attribute>());
  QCoreApplication::sendEvent(edit, &preedit);
  QCOMPARE(doc->findBlockByNumber(2).layout()->preeditAreaText(), QStringLiteral("\u3042"));
  QCOMPARE(editor->removeHeadingSectionNumbers(), HeadingRemoval::Unavailable);
  QCOMPARE(fixture.text(), numbered);
  QInputMethodEvent cancel;
  QCoreApplication::sendEvent(edit, &cancel);
  bool entered = false;
  HeadingRemoval busyResult = HeadingRemoval::Unchanged;
  const auto notification = connect(doc->documentLayout(), &QAbstractTextDocumentLayout::update,
                                    editor, [&](const QRectF &) {
                                      if (!entered && editor->documentLayout()->isBusy()) {
                                        entered = true;
                                        busyResult = editor->removeHeadingSectionNumbers();
                                      }
                                    });
  doc->markContentsDirty(0, doc->characterCount());
  QTRY_VERIFY_WITH_TIMEOUT(entered, 5000);
  disconnect(notification);
  QCOMPARE(busyResult, HeadingRemoval::Unavailable);
  QCOMPARE(fixture.text(), numbered);
  QCOMPARE(doc->availableUndoSteps(), undo);
  HeadingRemoval reentrantResult = HeadingRemoval::Unchanged;
  const auto reentrant = connect(doc, &QTextDocument::contentsChanged, editor, [&]() {
    reentrantResult = editor->removeHeadingSectionNumbers();
  });
  QCOMPARE(editor->removeHeadingSectionNumbers(), HeadingRemoval::Removed);
  disconnect(reentrant);
  QCOMPARE(reentrantResult, HeadingRemoval::Unavailable);
  QCOMPARE(fixture.text(), source);
}

void TestMarkdownEditor::testMarkdownDocumentDemandAndReuse() {
  auto config = makeConfig();
  config->m_documentParseOptions = MarkdownDocument::viewerParseOptions(true, true);
  Fixture fixture(QStringLiteral("# Draft\n\nfirst\nsecond"), -1, -1, config);
  auto highlighter = fixture.editor()->getHighlighter();
  fixture.waitForFreshListAst();
  QVERIFY(!highlighter->currentDocument());
  const auto generation = highlighter->documentGeneration();
  const auto text = fixture.text();
  const int undoSteps = fixture.editor()->document()->availableUndoSteps();
  const auto cursor = fixture.edit()->textCursor();
  int ready = 0;
  connect(highlighter, &MarkdownHighlighter::documentReady, highlighter,
          [&](quint64 p_generation, const MarkdownDocumentPtr &p_document) {
            QCOMPARE(p_generation, highlighter->documentGeneration());
            QVERIFY(p_document);
            QCOMPARE(p_document->source(), fixture.text().toUtf8());
            ++ready;
          });
  highlighter->requestDocument();
  highlighter->requestDocument();
  QCOMPARE(ready, 0);
  QTRY_VERIFY(highlighter->currentDocument());
  QCOMPARE(ready, 1);
  const auto document = highlighter->currentDocument();
  QCOMPARE(document->parseOptions(), config->m_documentParseOptions);
  QCOMPARE(highlighter->documentGeneration(), generation);
  QVERIFY(
      document->renderHtml({QStringLiteral("draft")}, true, true).contains(QStringLiteral("<br")));
  highlighter->requestDocument();
  QCOMPARE(ready, 1);
  QTRY_COMPARE(ready, 2);
  QCOMPARE(highlighter->currentDocument().data(), document.data());
  QCOMPARE(fixture.text(), text);
  QCOMPARE(fixture.editor()->document()->availableUndoSteps(), undoSteps);
  QCOMPARE(fixture.edit()->textCursor().position(), cursor.position());
  QCOMPARE(fixture.edit()->textCursor().anchor(), cursor.anchor());
}

void TestMarkdownEditor::testMarkdownDocumentInvalidation() {
  auto config = makeConfig();
  config->m_documentParseOptions = MarkdownDocument::viewerParseOptions(true, true);
  Fixture fixture(QStringLiteral("# <b>draft</b>"), -1, -1, config);
  auto highlighter = fixture.editor()->getHighlighter();
  highlighter->requestDocument();
  QTRY_VERIFY(highlighter->currentDocument());
  const auto old = highlighter->currentDocument();
  const auto oldGeneration = highlighter->documentGeneration();
  QCOMPARE(old->headings().first().m_title, QStringLiteral("draft"));

  auto cursor = fixture.edit()->textCursor();
  cursor.insertText(QStringLiteral(" changed"));
  QVERIFY(!highlighter->currentDocument());
  QVERIFY(highlighter->documentGeneration() > oldGeneration);
  const auto typedGeneration = highlighter->documentGeneration();
  highlighter->requestDocument();
  fixture.edit()->undo();
  QVERIFY(highlighter->documentGeneration() > typedGeneration);
  QVERIFY(!highlighter->currentDocument());
  highlighter->requestDocument();
  QTRY_VERIFY(highlighter->currentDocument());
  QCOMPARE(highlighter->currentDocument()->source(), old->source());
  QVERIFY(highlighter->currentDocument().data() != old.data());

  const int undoSteps = fixture.editor()->document()->availableUndoSteps();
  const int options = MarkdownDocument::viewerParseOptions(false, false);
  const auto beforeProfile = highlighter->documentGeneration();
  highlighter->setDocumentParseOptions(options);
  QVERIFY(!highlighter->currentDocument());
  QVERIFY(highlighter->documentGeneration() > beforeProfile);
  highlighter->requestDocument();
  QTRY_VERIFY(highlighter->currentDocument());
  QCOMPARE(highlighter->currentDocument()->parseOptions(), options);
  QCOMPARE(highlighter->currentDocument()->headings().first().m_title,
           QStringLiteral("<b>draft</b>"));
  QCOMPARE(old->headings().first().m_title, QStringLiteral("draft"));
  QCOMPARE(fixture.editor()->document()->availableUndoSteps(), undoSteps);

  fixture.editor()->setText(QStringLiteral("# replacement"));
  QVERIFY(!highlighter->currentDocument());
  highlighter->requestDocument();
  fixture.editor()->setText(QString());
  QVERIFY(!highlighter->currentDocument());
  highlighter->requestDocument();
  QTRY_VERIFY(highlighter->currentDocument());
  QVERIFY(highlighter->currentDocument()->source().isEmpty());
  QVERIFY(highlighter->currentDocument()->headings().isEmpty());
  QCOMPARE(highlighter->currentDocument()->renderHtml({}, false, false), QStringLiteral(""));
}

void TestMarkdownEditor::testMarkdownDocumentRetentionEviction() {
  Fixture fixture(QStringLiteral("# ephemeral"));
  auto highlighter = fixture.editor()->getHighlighter();
  int ready = 0;
  connect(highlighter, &MarkdownHighlighter::documentReady, highlighter,
          [&](quint64, const MarkdownDocumentPtr &) { ++ready; });
  highlighter->requestDocument();
  QTRY_VERIFY(highlighter->currentDocument());
  QCOMPARE(ready, 1);
  QWeakPointer<const MarkdownDocument> weak(highlighter->currentDocument());
  highlighter->requestDocument(); // Queue a cached completion, then evict it.
  highlighter->setDocumentRetentionEnabled(false);
  QVERIFY(!highlighter->currentDocument());
  QVERIFY(weak.isNull());
  QCoreApplication::processEvents();
  QCOMPARE(ready, 1);

  // Invalidate while a real full parse or its completion is in flight. A later
  // accepted highlighting result must not restore the explicitly released tree.
  fixture.editor()->setText(QStringLiteral("# not retained"));
  highlighter->requestDocument();
  highlighter->setDocumentRetentionEnabled(false);
  fixture.waitForFreshListAst();
  QVERIFY(!highlighter->currentDocument());
  QCOMPARE(ready, 1);
  highlighter->requestDocument();
  QTRY_VERIFY(highlighter->currentDocument());
  QCOMPARE(ready, 2);
  QCOMPARE(highlighter->currentDocument()->source(), fixture.text().toUtf8());
}

void TestMarkdownEditor::testConcealFoldedPreviewHeaderRules() {
  MarkdownConcealRules rules;
  QVERIFY(!rules.collapseFoldedPreviewHeaders());
  QVERIFY(rules.isEmpty());

  rules.setCollapseFoldedPreviewHeaders(true);
  QVERIFY(rules.collapseFoldedPreviewHeaders());
  QVERIFY(!rules.hasSyntaxRules());
  QVERIFY(!rules.hasPersistentSyntaxRules());

  rules.clear();
  QVERIFY(!rules.collapseFoldedPreviewHeaders());
  QVERIFY(rules.isEmpty());

  rules.setPreset(MarkdownConcealPreset::Passive);
  QVERIFY(!rules.collapseFoldedPreviewHeaders());

  for (auto preset : {MarkdownConcealPreset::Moderate, MarkdownConcealPreset::Aggressive}) {
    rules.setPreset(preset);
    QVERIFY(rules.collapseFoldedPreviewHeaders());
  }
}

void TestMarkdownEditor::testConcealFoldedPreviewHeaders() {
  const QString source = QStringLiteral("**keep** top\n\n"
                                        "| **ColA** | ColB |\n"
                                        "| --- | --- |\n"
                                        "| val1 | val2 |\n\n"
                                        "| مرحبا بالعالم | عنوان طويل جدا |\n"
                                        "| --- | --- |\n"
                                        "| قيمة ١ | قيمة ٢ |\n\n"
                                        "````\n"
                                        "graph TD\n"
                                        "A-->B\n"
                                        "````\n\n"
                                        "$$\n"
                                        "x^2 + y^2 = z^2\n"
                                        "$$\n\n"
                                        "```cpp\n"
                                        "int plain = 1;\n"
                                        "```\n\n"
                                        "bottom");

  auto config = makeConcealConfig();
  config->m_textEditorConfig->m_textFoldingEnabled = true;
  config->m_inplacePreviewSources = MarkdownEditorConfig::ImageLink |
                                    MarkdownEditorConfig::CodeBlock | MarkdownEditorConfig::Math |
                                    MarkdownEditorConfig::Table;
  config->m_autoFoldPreviewedBlocksEnabled = true;
  config->m_concealRules.setPreset(MarkdownConcealPreset::Moderate);
  Fixture f(source, -1, -1, config);
  QVERIFY(!renderConcealEditor(f).isNull());
  waitForConcealPublication(f);

  auto *doc = f.editor()->document();
  auto *layout = f.editor()->documentLayout();
  auto findBlockWith = [&](const QString &p_prefix) {
    for (auto block = doc->begin(); block.isValid(); block = block.next()) {
      if (block.text().startsWith(p_prefix)) {
        return block;
      }
    }
    return QTextBlock();
  };

  const auto tableHeader = findBlockWith(QStringLiteral("| **ColA** | ColB |"));
  const auto tableLast = findBlockWith(QStringLiteral("| val1 | val2 |"));
  const auto rtlTableHeader = findBlockWith(QStringLiteral("| مرحبا"));
  const auto rtlTableLast = findBlockWith(QStringLiteral("| قيمة"));
  const auto codeHeader = findBlockWith(QStringLiteral("````"));
  const auto codeLast = codeHeader.next().next().next();
  const auto mathHeader = findBlockWith(QStringLiteral("$$"));
  const auto mathLast = mathHeader.next().next();
  const auto plainHeader = findBlockWith(QStringLiteral("```cpp"));
  const auto plainLast = plainHeader.next().next();
  const auto bottomBlock = findBlockWith(QStringLiteral("bottom"));
  QVERIFY(tableHeader.isValid() && tableLast.isValid());
  QVERIFY(rtlTableHeader.isValid() && rtlTableLast.isValid());
  QVERIFY(codeHeader.isValid() && codeLast.isValid());
  QVERIFY(mathHeader.isValid() && mathLast.isValid());
  QVERIFY(plainHeader.isValid() && plainLast.isValid());
  QVERIFY(bottomBlock.isValid());

  // Park caret at bottom so auto-fold is allowed on all previewed blocks.
  setConcealCursor(f, bottomBlock.position());

  auto makePaintedPreview = [](const QTextBlock &p_block, const QString &p_name) {
    auto item = QSharedPointer<PreviewItem>::create();
    item->m_blockNumber = p_block.blockNumber();
    item->m_blockPos = p_block.position();
    item->m_startPos = p_block.position();
    item->m_endPos = p_block.position() + qMax(1, p_block.length() - 1);
    item->m_padding = 0;
    item->m_isBlockwise = true;
    item->m_name = p_name;
    item->m_image = QPixmap(80, 40);
    item->m_image.fill(Qt::blue);
    return item;
  };
  auto *previewMgr = f.editor()->getPreviewMgr();
  previewMgr->updateCodeBlocks({makePaintedPreview(codeLast, QStringLiteral("code_preview"))});
  previewMgr->updateMathBlocks({makePaintedPreview(mathLast, QStringLiteral("math_preview"))});

  QTRY_VERIFY_WITH_TIMEOUT(!tableLast.isVisible(), 5000);
  QTRY_VERIFY_WITH_TIMEOUT(!rtlTableLast.isVisible(), 5000);
  QTRY_VERIFY_WITH_TIMEOUT(!codeLast.isVisible(), 5000);
  QTRY_VERIFY_WITH_TIMEOUT(!mathLast.isVisible(), 5000);

  // Manually fold the plain cpp code block (no preview attached).
  setConcealCursor(f, plainHeader.position());
  QVERIFY(f.editor()->foldAtCursor());
  QTRY_VERIFY_WITH_TIMEOUT(!plainLast.isVisible(), 5000);
  setConcealCursor(f, bottomBlock.position());
  QCoreApplication::processEvents();

  auto isCollapsed = [](const QTextBlock &p_block) {
    return BlockLayoutData::get(p_block)->m_collapsedFoldedHeader;
  };

  // Moderate preset collapses folded previewed headers, never plain folded blocks.
  QVERIFY(isCollapsed(tableHeader));
  QVERIFY(isCollapsed(rtlTableHeader));
  QVERIFY(isCollapsed(codeHeader));
  QVERIFY(isCollapsed(mathHeader));
  QVERIFY(!isCollapsed(plainHeader));

  // Folded painted previews resolve on the promoted header block (including collapsed header),
  // and not on unrelated plain blocks.
  QVERIFY(f.editor()->previewImageAt(codeHeader, codeHeader.position()) != nullptr);
  QVERIFY(f.editor()->previewImageAt(mathHeader, mathHeader.position()) != nullptr);
  QVERIFY(f.editor()->previewImageAt(plainHeader, plainHeader.position()) == nullptr);
  QVERIFY(f.editor()->previewImageAt(bottomBlock, bottomBlock.position()) == nullptr);

  // Render check: collapsed header paints only a single dot (non-uniform pixels in the dot band,
  // nothing to the right of the dot), whereas Passive paints the full header text across that span.
  auto countNonUniformPixels = [&](const QTextBlock &p_block, qreal p_xStartLogical,
                                   qreal p_xEndLogical) {
    f.edit()->verticalScrollBar()->setValue(0);
    const QImage img = renderConcealEditor(f);
    const qreal dpr = img.devicePixelRatio();
    const QRectF br = layout->blockBoundingRect(p_block);
    const qreal scrollY = f.edit()->verticalScrollBar()->value();
    const qreal lineTop = p_block.layout()->lineCount() > 0 ? p_block.layout()->lineAt(0).y() : 0.0;
    const QFontMetricsF fm(p_block.charFormat().font());
    const int yTop = qMax(0, int(qFloor((br.top() - scrollY + lineTop) * dpr)));
    const int yBot =
        qMin(img.height() - 1, int(qCeil((br.top() - scrollY + lineTop + fm.height()) * dpr)));
    const int xStart = qMax(0, int(qFloor(p_xStartLogical * dpr)));
    const int xEnd = qMin(img.width() - 1, int(qCeil(p_xEndLogical * dpr)));
    const QRgb ref =
        img.pixel(qMin(img.width() - 1, int(qCeil((p_xEndLogical + 20.0) * dpr))), yTop);
    int diff = 0;
    for (int y = yTop; y <= yBot; ++y) {
      for (int x = xStart; x <= xEnd; ++x) {
        if (img.pixel(x, y) != ref) {
          ++diff;
        }
      }
    }
    return diff;
  };
  const QFontMetricsF tableFm(tableHeader.charFormat().font());
  const qreal dotX0 = doc->documentMargin();
  const qreal dotX1 = dotX0 + tableFm.horizontalAdvance(QString(3, QChar(0x00b7))) + 2.0;
  QVERIFY(countNonUniformPixels(tableHeader, dotX0, dotX1) > 0);
  QCOMPARE(countNonUniformPixels(tableHeader, dotX1 + 6.0, dotX1 + 86.0), 0);

  config->m_concealRules.setPreset(MarkdownConcealPreset::Passive);
  f.editor()->setConfig(config);
  QVERIFY(!isCollapsed(tableHeader));
  QVERIFY(!isCollapsed(codeHeader));
  QVERIFY(!isCollapsed(mathHeader));
  QVERIFY(countNonUniformPixels(tableHeader, dotX1 + 6.0, dotX1 + 86.0) > 10);

  config->m_concealRules.setPreset(MarkdownConcealPreset::Moderate);
  f.editor()->setConfig(config);
  QVERIFY(isCollapsed(tableHeader));
  QVERIFY(countNonUniformPixels(tableHeader, dotX0, dotX1) > 0);
  QCOMPARE(countNonUniformPixels(tableHeader, dotX1 + 6.0, dotX1 + 86.0), 0);
  // Hit-testing: FuzzyHit anywhere on the collapsed header/preview returns block start;
  // ExactHit returns block start inside the dot and -1 outside.
  {
    const auto br = layout->blockBoundingRect(tableHeader);
    const auto data = BlockLayoutData::get(tableHeader);
    QVERIFY(data->m_collapsedFoldedHeader);
    const QPointF dotCenter = QPointF(data->m_collapsedHeaderDotRect.center().x(),
                                      br.top() + data->m_collapsedHeaderDotRect.center().y());
    const QPointF rightOfDot(br.left() + 80.0, dotCenter.y());
    const QPointF previewArea(br.left() + 40.0, br.bottom() - 4.0);
    QCOMPARE(layout->hitTest(dotCenter, Qt::ExactHit), tableHeader.position());
    QCOMPARE(layout->hitTest(rightOfDot, Qt::ExactHit), -1);
    QCOMPARE(layout->hitTest(dotCenter, Qt::FuzzyHit), tableHeader.position());
    QCOMPARE(layout->hitTest(rightOfDot, Qt::FuzzyHit), tableHeader.position());
    QCOMPARE(layout->hitTest(previewArea, Qt::FuzzyHit), tableHeader.position());
  }

  // RTL header: cursorRect at column 0 aligns with left margin (dot), not right edge.
  {
    setConcealCursor(f, rtlTableHeader.position() + 5);
    QCOMPARE(f.edit()->textCursor().position(), rtlTableHeader.position());
    QVERIFY(isCollapsed(rtlTableHeader));
    const QRect cursorRect = f.edit()->cursorRect();
    const int expectedX = int(doc->documentMargin());
    QVERIFY2(qAbs(cursorRect.left() - expectedX) <= 3,
             qPrintable(QStringLiteral("RTL cursorRect.left()=%1 expected ~%2")
                            .arg(cursorRect.left())
                            .arg(expectedX)));
  }

  // Moving cursor onto collapsed header does NOT reveal content and snaps to column 0.
  setConcealCursor(f, tableHeader.position() + 5);
  QCOMPARE(f.edit()->textCursor().position(), tableHeader.position());
  QVERIFY(isCollapsed(tableHeader));

  // Zero-length cursor navigation: Right jumps to next visible block, Left returns to col 0,
  // Shift+Right selects through to next visible block.
  {
    const auto afterTable = tableLast.next();
    QVERIFY(afterTable.isValid() && afterTable.isVisible());
    QTest::keyClick(f.edit(), Qt::Key_Right);
    QCOMPARE(f.edit()->textCursor().position(), afterTable.position());
    QVERIFY(isCollapsed(tableHeader));

    QTest::keyClick(f.edit(), Qt::Key_Left);
    QCOMPARE(f.edit()->textCursor().position(), tableHeader.position());
    QVERIFY(isCollapsed(tableHeader));

    QTest::keyClick(f.edit(), Qt::Key_Right, Qt::ShiftModifier);
    QCOMPARE(f.edit()->textCursor().anchor(), tableHeader.position());
    QCOMPARE(f.edit()->textCursor().position(), afterTable.position());
  }

  // Folding while caret is in the middle of the header normalizes caret to column 0.
  {
    setConcealCursor(f, codeHeader.position());
    QVERIFY(f.editor()->unfoldAtCursor());
    QVERIFY(codeLast.isVisible());
    setConcealCursor(f, codeHeader.position() + 4);
    QCOMPARE(f.edit()->textCursor().position(), codeHeader.position() + 4);
    QVERIFY(f.editor()->foldAtCursor());
    QTRY_VERIFY_WITH_TIMEOUT(!codeLast.isVisible(), 5000);
    QTRY_COMPARE_WITH_TIMEOUT(f.edit()->textCursor().position(), codeHeader.position(), 2000);
    QVERIFY(isCollapsed(codeHeader));
  }

  // Unconstrained painted preview width with constrainPreviewWidthEnabled = true must not shrink
  // the painted preview image to 0.
  {
    const QSizeF savedPageSize = doc->pageSize();
    doc->setPageSize(QSizeF(-1, -1));
    config->m_constrainInplacePreviewWidthEnabled = true;
    f.editor()->setConfig(config);
    const auto codeData = BlockLayoutData::get(codeHeader);
    QVERIFY(!codeData->m_images.isEmpty());
    QCOMPARE(int(codeData->m_images.first().m_rect.width()), 80);
    config->m_constrainInplacePreviewWidthEnabled = false;
    doc->setPageSize(savedPageSize);
    f.editor()->setConfig(config);
  }

  // Late preview arrival on an already-folded block whose caret is mid-header must normalize
  // the caret to column 0 when the header becomes collapsed.
  {
    setConcealCursor(f, plainHeader.position() + 3);
    QCOMPARE(f.edit()->textCursor().position(), plainHeader.position() + 3);
    QVERIFY(!isCollapsed(plainHeader));
    previewMgr->updateCodeBlocks({makePaintedPreview(codeLast, QStringLiteral("code_preview")),
                                  makePaintedPreview(plainLast, QStringLiteral("plain_preview"))});
    QTRY_VERIFY_WITH_TIMEOUT(isCollapsed(plainHeader), 5000);
    QTRY_COMPARE_WITH_TIMEOUT(f.edit()->textCursor().position(), plainHeader.position(), 2000);
    // Restore plainHeader to no preview.
    previewMgr->updateCodeBlocks({makePaintedPreview(codeLast, QStringLiteral("code_preview"))});
    QTRY_VERIFY_WITH_TIMEOUT(!isCollapsed(plainHeader), 5000);
  }

  // Direct block split at column 0 followed immediately (before queued unfold drains) by an
  // insertion above keeps the fold alive synchronously, then unfolds/reveals the shifted block via
  // the live cursor.
  {
    const int origCodeBlockNum = codeHeader.blockNumber();
    setConcealCursor(f, codeHeader.position());
    {
      auto splitCursor = f.edit()->textCursor();
      splitCursor.insertBlock();
    }
    QTextCursor topInsert(doc);
    topInsert.setPosition(0);
    topInsert.insertText(QStringLiteral("top\n"));
    const auto shiftedCode = doc->findBlockByNumber(origCodeBlockNum + 2);
    QCOMPARE(shiftedCode.text(), QStringLiteral("````"));
    // Still folded synchronously before the queued unfold runs.
    QVERIFY(!shiftedCode.next().isVisible());
    QTRY_VERIFY_WITH_TIMEOUT(shiftedCode.next().isVisible(), 5000);
    QVERIFY(!isCollapsed(shiftedCode));

    // Backspace removes the inserted blank line; re-fold for the Delete test below.
    setConcealCursor(f, shiftedCode.position());
    QTest::keyClick(f.edit(), Qt::Key_Backspace);
    QCoreApplication::processEvents();
    const auto restoredCode = doc->findBlockByNumber(origCodeBlockNum + 1);
    QCOMPARE(restoredCode.text(), QStringLiteral("````"));
    QVERIFY(restoredCode.next().isVisible());

    previewMgr->updateCodeBlocks(
        {makePaintedPreview(restoredCode.next().next().next(), QStringLiteral("code_preview_2"))});
    QCoreApplication::processEvents();
    setConcealCursor(f, restoredCode.position());
    QVERIFY(f.editor()->foldAtCursor());
    QTRY_VERIFY_WITH_TIMEOUT(!restoredCode.next().isVisible(), 5000);
    QVERIFY(isCollapsed(restoredCode));
  }

  // Syntax-preserving Delete at col 0 on a 4-backtick fence followed immediately (before the
  // queued unfold drains) by an insertion above must still track and unfold the shifted fence.
  {
    const auto currentCode = findBlockWith(QStringLiteral("````"));
    QVERIFY(currentCode.isValid());
    QVERIFY(isCollapsed(currentCode));
    setConcealCursor(f, currentCode.position());
    QTest::keyClick(f.edit(), Qt::Key_Delete);
    QCOMPARE(currentCode.text(), QStringLiteral("```"));
    QTextCursor topInsert(doc);
    topInsert.setPosition(0);
    topInsert.insertText(QStringLiteral("top\n"));
    const auto shiftedFence = findBlockWith(QStringLiteral("```"));
    QVERIFY(shiftedFence.isValid());
    QTRY_VERIFY_WITH_TIMEOUT(shiftedFence.next().isVisible(), 5000);
    QVERIFY(!isCollapsed(shiftedFence));
    waitForConcealPublication(f);
  }

  // Aggressive preset: Delete at col 0 of a folded table containing persistent bold syntax
  // must delete the leading character and unfold/reveal the table.
  {
    config->m_concealRules.setPreset(MarkdownConcealPreset::Aggressive);
    f.editor()->setConfig(config);
    waitForConcealPublication(f);
    const auto boldTable = findBlockWith(QStringLiteral("| **ColA** | ColB |"));
    QVERIFY(boldTable.isValid());
    QVERIFY(isCollapsed(boldTable));
    setConcealCursor(f, boldTable.position());
    QTest::keyClick(f.edit(), Qt::Key_Delete);
    QCOMPARE(boldTable.text(), QStringLiteral(" **ColA** | ColB |"));
    QTRY_VERIFY_WITH_TIMEOUT(boldTable.next().isVisible(), 5000);
    QVERIFY(!isCollapsed(boldTable));
  }

  // Insertion at col 0 inserts at the beginning of the original block and unfolds/reveals.
  {
    const auto currentMath = findBlockWith(QStringLiteral("$$"));
    QVERIFY(currentMath.isValid());
    QVERIFY(isCollapsed(currentMath));
    setConcealCursor(f, currentMath.position());
    QTest::keyClick(f.edit(), Qt::Key_X);
    QCOMPARE(currentMath.text(), QStringLiteral("x$$"));
    QTRY_VERIFY_WITH_TIMEOUT(currentMath.next().isVisible(), 5000);
    QVERIFY(!isCollapsed(currentMath));
  }
}

void TestMarkdownEditor::testConcealFoldedPreviewHeaderReturn() {
  // Enter at column 0 on a collapsed folded preview header (3-dot concealment) must insert a new
  // block after the entire folded region, keep the fold collapsed, and avoid unfolding an adjacent
  // collapsed preview header immediately following it.
  auto makePaintedPreview = [](const QTextBlock &p_block, const QString &p_name) {
    auto item = QSharedPointer<PreviewItem>::create();
    item->m_blockNumber = p_block.blockNumber();
    item->m_blockPos = p_block.position();
    item->m_startPos = p_block.position();
    item->m_endPos = p_block.position() + qMax(1, p_block.length() - 1);
    item->m_padding = 0;
    item->m_isBlockwise = true;
    item->m_name = p_name;
    item->m_image = QPixmap(80, 40);
    item->m_image.fill(Qt::blue);
    return item;
  };

  // 1. Adjacent collapsed preview headers (no blank line between them), Normal / Vi modes,
  //    plus EOF collapsed preview and non-concealed folded header negative control.
  const QString source = QStringLiteral("```text\n"
                                        "first\n"
                                        "```\n"
                                        "```text\n"
                                        "second\n"
                                        "```");
  for (int action = 0; action < 4; ++action) {
    // 0: Normal Return, 1: Normal Keypad Enter, 2: Vi Insert Return, 3: Vi Normal 'o'
    auto config = makeConcealConfig();
    config->m_textEditorConfig->m_textFoldingEnabled = true;
    config->m_textEditorConfig->m_inputMode =
        action >= 2 ? InputMode::ViMode : InputMode::NormalMode;
    config->m_inplacePreviewSources = MarkdownEditorConfig::CodeBlock;
    config->m_autoFoldPreviewedBlocksEnabled = true;
    config->m_concealRules.setPreset(MarkdownConcealPreset::Moderate);
    Fixture f(source, -1, -1, config);
    QVERIFY(!renderConcealEditor(f).isNull());
    waitForConcealPublication(f);
    auto *doc = f.editor()->document();
    auto *previewMgr = f.editor()->getPreviewMgr();
    QVERIFY(previewMgr);
    auto isCollapsed = [&](const QTextBlock &p_block) {
      (void)renderConcealEditor(f);
      return BlockLayoutData::get(p_block)->m_collapsedFoldedHeader;
    };
    const auto firstHeader = doc->findBlockByNumber(0);
    const auto firstLast = doc->findBlockByNumber(2);
    const auto secondHeader = doc->findBlockByNumber(3);
    const auto secondLast = doc->findBlockByNumber(5);
    previewMgr->updateCodeBlocks(
        {makePaintedPreview(firstLast, QStringLiteral("first_preview")),
         makePaintedPreview(secondLast, QStringLiteral("second_preview"))});
    setConcealCursor(f, firstHeader.position());
    if (doc->findBlockByNumber(1).isVisible()) {
      QVERIFY(f.editor()->foldAtCursor());
    }
    setConcealCursor(f, secondHeader.position());
    if (doc->findBlockByNumber(4).isVisible()) {
      QVERIFY(f.editor()->foldAtCursor());
    }
    QTRY_VERIFY_WITH_TIMEOUT(!doc->findBlockByNumber(1).isVisible(), 5000);
    QTRY_VERIFY_WITH_TIMEOUT(!doc->findBlockByNumber(4).isVisible(), 5000);
    QTRY_VERIFY_WITH_TIMEOUT(isCollapsed(firstHeader), 5000);
    QTRY_VERIFY_WITH_TIMEOUT(isCollapsed(secondHeader), 5000);

    // Caret on collapsed first header snaps to column 0.
    setConcealCursor(f, firstHeader.position() + 3);
    QCOMPARE(f.edit()->textCursor().position(), firstHeader.position());
    QCOMPARE(f.edit()->textCursor().positionInBlock(), 0);

    doc->clearUndoRedoStacks();
    if (action == 2) {
      QTest::keyClicks(f.edit(), QStringLiteral("i"));
    }
    if (action == 3) {
      QTest::keyClicks(f.edit(), QStringLiteral("o"));
    } else {
      QTest::keyClick(f.edit(), action == 1 ? Qt::Key_Enter : Qt::Key_Return,
                      action == 1 ? Qt::KeypadModifier : Qt::NoModifier);
    }

    const QString expected = QStringLiteral("```text\n"
                                            "first\n"
                                            "```\n"
                                            "\n"
                                            "```text\n"
                                            "second\n"
                                            "```");
    QCOMPARE(doc->toPlainText(), expected);
    QCOMPARE(f.edit()->textCursor().blockNumber(), 3);
    QCOMPARE(f.edit()->textCursor().positionInBlock(), 0);
    QVERIFY(f.edit()->textCursor().block().isVisible());

    // Let queued timers and folding republication drain: BOTH regions must stay collapsed.
    QCoreApplication::processEvents();
    f.waitForFreshListAst();
    QVERIFY(!doc->findBlockByNumber(1).isVisible());
    QVERIFY(!doc->findBlockByNumber(2).isVisible());
    QVERIFY(doc->findBlockByNumber(3).isVisible());
    QVERIFY(!doc->findBlockByNumber(5).isVisible());
    QVERIFY(!doc->findBlockByNumber(6).isVisible());
    QVERIFY(isCollapsed(doc->findBlockByNumber(0)));
    QVERIFY(isCollapsed(doc->findBlockByNumber(4)));

    // Undo and redo preserve both folds.
    if (action >= 2) {
      QTest::keyClick(f.edit(), Qt::Key_Escape);
      QTest::keyClicks(f.edit(), QStringLiteral("u"));
    } else {
      f.edit()->undo();
    }
    QCOMPARE(doc->toPlainText(), source);
    QCoreApplication::processEvents();
    f.waitForFreshListAst();
    QVERIFY(!doc->findBlockByNumber(1).isVisible());
    QVERIFY(!doc->findBlockByNumber(4).isVisible());
    QVERIFY(isCollapsed(doc->findBlockByNumber(0)));
    QVERIFY(isCollapsed(doc->findBlockByNumber(3)));

    if (action >= 2) {
      QTest::keyClick(f.edit(), Qt::Key_R, Qt::ControlModifier);
    } else {
      f.edit()->redo();
    }
    QCOMPARE(doc->toPlainText(), expected);
    QCoreApplication::processEvents();
    f.waitForFreshListAst();
    QVERIFY(!doc->findBlockByNumber(1).isVisible());
    QVERIFY(!doc->findBlockByNumber(5).isVisible());
    QVERIFY(doc->findBlockByNumber(3).isVisible());

    // EOF collapsed preview: Enter at column 0 inserts a new block at EOF.
    const auto eofHeader = doc->findBlockByNumber(4);
    QVERIFY(isCollapsed(eofHeader));
    setConcealCursor(f, eofHeader.position());
    if (action == 2) {
      QTest::keyClicks(f.edit(), QStringLiteral("i"));
    }
    if (action == 3) {
      QTest::keyClicks(f.edit(), QStringLiteral("o"));
    } else {
      QTest::keyClick(f.edit(), action == 1 ? Qt::Key_Enter : Qt::Key_Return,
                      action == 1 ? Qt::KeypadModifier : Qt::NoModifier);
    }
    QCOMPARE(doc->toPlainText(), expected + QLatin1Char('\n'));
    QCOMPARE(f.edit()->textCursor().blockNumber(), 7);
    QVERIFY(f.edit()->textCursor().block().isVisible());
    QCoreApplication::processEvents();
    f.waitForFreshListAst();
    QVERIFY(!doc->findBlockByNumber(5).isVisible());
    QVERIFY(isCollapsed(doc->findBlockByNumber(4)));
  }

  // 2. Negative control: a folded header that is NOT collapsed to 3 dots still splits at column 0.
  {
    auto config = makeConfig();
    config->m_concealRules.clear();
    Fixture f(QStringLiteral("# Heading\nbody\n# Tail"), 0, 0, config);
    f.waitForFreshListAst();
    QVERIFY(f.editor()->foldAtCursor());
    QVERIFY(!f.editor()->document()->findBlockByNumber(1).isVisible());
    QVERIFY(!BlockLayoutData::get(f.editor()->document()->findBlockByNumber(0))
                 ->m_collapsedFoldedHeader);
    f.pressReturn();
    QCOMPARE(f.text(), QStringLiteral("\n# Heading\nbody\n# Tail"));
  }

  // 3. Empty folded endpoint immediately preceding a collapsed preview header:
  //    inserting a block after the folded heading must not unfold the following preview
  //    on initial insert, undo, redo, Vi merged typing, or with undo disabled, and must
  //    not leak suppression to a subsequent direct split at the preview header's column 0.
  {
    auto buildAdjacentEmptyEndpointFixture = [&](InputMode p_mode,
                                                 std::unique_ptr<Fixture> &p_out) {
      auto config = makeConcealConfig();
      config->m_textEditorConfig->m_textFoldingEnabled = true;
      config->m_textEditorConfig->m_inputMode = p_mode;
      config->m_inplacePreviewSources = MarkdownEditorConfig::CodeBlock;
      config->m_autoFoldPreviewedBlocksEnabled = true;
      config->m_concealRules.setPreset(MarkdownConcealPreset::Moderate);
      p_out = std::make_unique<Fixture>(QStringLiteral("# Heading\nbody\n"), 0, 0, config);
      auto &fixture = p_out;
      QVERIFY(!renderConcealEditor(*fixture).isNull());
      waitForConcealPublication(*fixture);
      auto *doc = fixture->editor()->document();
      QVERIFY(fixture->editor()->foldAtCursor());
      QVERIFY(!doc->findBlockByNumber(1).isVisible());
      QVERIFY(!doc->findBlockByNumber(2).isVisible());
      QCOMPARE(doc->findBlockByNumber(2).length(), 1);

      // Append a fenced code block after the empty folded EOF block.
      {
        QTextCursor appendCursor(doc);
        appendCursor.movePosition(QTextCursor::End);
        appendCursor.insertText(QStringLiteral("\n```text\nsecond\n```"));
      }
      fixture->waitForFreshListAst();
      waitForConcealPublication(*fixture);
      auto *previewMgr = fixture->editor()->getPreviewMgr();
      QVERIFY(previewMgr);
      const auto fenceHeader = doc->findBlockByNumber(3);
      const auto fenceLast = doc->findBlockByNumber(5);
      QCOMPARE(fenceHeader.text(), QStringLiteral("```text"));
      previewMgr->updateCodeBlocks(
          {makePaintedPreview(fenceLast, QStringLiteral("after_empty_preview"))});
      setConcealCursor(*fixture, fenceHeader.position());
      if (doc->findBlockByNumber(4).isVisible()) {
        QVERIFY(fixture->editor()->foldAtCursor());
      }
      QTRY_VERIFY_WITH_TIMEOUT(!doc->findBlockByNumber(4).isVisible(), 5000);
      QTRY_VERIFY_WITH_TIMEOUT(
          ([&]() {
            (void)renderConcealEditor(*fixture);
            return BlockLayoutData::get(doc->findBlockByNumber(3))->m_collapsedFoldedHeader;
          })(),
          5000);
      // Verify preconditions: heading folded through empty block 2, fence collapsed at block 3.
      QVERIFY(!doc->findBlockByNumber(1).isVisible());
      QVERIFY(!doc->findBlockByNumber(2).isVisible());
      QCOMPARE(doc->findBlockByNumber(2).length(), 1);
      QVERIFY(doc->findBlockByNumber(3).isVisible());
      QVERIFY(!doc->findBlockByNumber(4).isVisible());
      doc->clearUndoRedoStacks();
    };

    const QString baseSource = QStringLiteral("# Heading\nbody\n\n```text\nsecond\n```");
    const QString insertedSource = QStringLiteral("# Heading\nbody\n\n\n```text\nsecond\n```");

    // 3a. Normal mode Return + undo + redo + leak check at restored original position.
    {
      std::unique_ptr<Fixture> fixture;
      buildAdjacentEmptyEndpointFixture(InputMode::NormalMode, fixture);
      QVERIFY(fixture != nullptr);
      auto *doc = fixture->editor()->document();
      auto isCollapsed = [&](int p_blockNum) {
        (void)renderConcealEditor(*fixture);
        return BlockLayoutData::get(doc->findBlockByNumber(p_blockNum))->m_collapsedFoldedHeader;
      };
      // Park at end of # Heading and press Return.
      {
        QTextCursor c(doc->findBlockByNumber(0));
        c.movePosition(QTextCursor::EndOfBlock);
        fixture->edit()->setTextCursor(c);
      }
      QTest::keyClick(fixture->edit(), Qt::Key_Return);
      QCOMPARE(doc->toPlainText(), insertedSource);
      QCOMPARE(fixture->edit()->textCursor().blockNumber(), 3);
      QVERIFY(fixture->edit()->textCursor().block().isVisible());
      QCoreApplication::processEvents();
      fixture->waitForFreshListAst();
      QVERIFY(!doc->findBlockByNumber(1).isVisible());
      QVERIFY(!doc->findBlockByNumber(2).isVisible());
      QVERIFY(doc->findBlockByNumber(3).isVisible());
      QVERIFY(doc->findBlockByNumber(4).isVisible());
      QVERIFY(!doc->findBlockByNumber(5).isVisible());
      QVERIFY(isCollapsed(4));

      // Undo restores baseSource and keeps the fence collapsed.
      fixture->edit()->undo();
      QCOMPARE(doc->toPlainText(), baseSource);
      QCoreApplication::processEvents();
      fixture->waitForFreshListAst();
      QVERIFY(!doc->findBlockByNumber(1).isVisible());
      QVERIFY(!doc->findBlockByNumber(2).isVisible());
      QVERIFY(doc->findBlockByNumber(3).isVisible());
      QVERIFY(!doc->findBlockByNumber(4).isVisible());
      QVERIFY(isCollapsed(3));

      // Redo re-inserts the blank line and still keeps the fence collapsed.
      fixture->edit()->redo();
      QCOMPARE(doc->toPlainText(), insertedSource);
      QCoreApplication::processEvents();
      fixture->waitForFreshListAst();
      QVERIFY(!doc->findBlockByNumber(1).isVisible());
      QVERIFY(!doc->findBlockByNumber(2).isVisible());
      QVERIFY(doc->findBlockByNumber(3).isVisible());
      QVERIFY(!doc->findBlockByNumber(5).isVisible());
      QVERIFY(isCollapsed(4));

      // Undo back to original fence position, then perform a direct split at column 0:
      // suppression must NOT leak, so the fence must unfold.
      fixture->edit()->undo();
      QCOMPARE(doc->toPlainText(), baseSource);
      QCoreApplication::processEvents();
      fixture->waitForFreshListAst();
      QVERIFY(isCollapsed(3));
      setConcealCursor(*fixture, doc->findBlockByNumber(3).position());
      {
        auto splitCursor = fixture->edit()->textCursor();
        splitCursor.insertBlock();
      }
      QTRY_VERIFY_WITH_TIMEOUT(doc->findBlockByNumber(5).isVisible(), 5000);
      QVERIFY(!isCollapsed(4));
    }

    // 3b. Vi mode 'o' + merged typing + Escape + undo + redo.
    {
      std::unique_ptr<Fixture> fixture;
      buildAdjacentEmptyEndpointFixture(InputMode::ViMode, fixture);
      QVERIFY(fixture != nullptr);
      auto *doc = fixture->editor()->document();
      auto isCollapsed = [&](int p_blockNum) {
        (void)renderConcealEditor(*fixture);
        return BlockLayoutData::get(doc->findBlockByNumber(p_blockNum))->m_collapsedFoldedHeader;
      };
      setConcealCursor(*fixture, doc->findBlockByNumber(0).position());
      QTest::keyClicks(fixture->edit(), QStringLiteral("otyped"));
      QTest::keyClick(fixture->edit(), Qt::Key_Escape);
      const QString typedSource = QStringLiteral("# Heading\nbody\n\ntyped\n```text\nsecond\n```");
      QCOMPARE(doc->toPlainText(), typedSource);
      QCoreApplication::processEvents();
      fixture->waitForFreshListAst();
      QVERIFY(!doc->findBlockByNumber(1).isVisible());
      QVERIFY(!doc->findBlockByNumber(2).isVisible());
      QVERIFY(doc->findBlockByNumber(3).isVisible());
      QVERIFY(!doc->findBlockByNumber(5).isVisible());
      QVERIFY(isCollapsed(4));

      QTest::keyClicks(fixture->edit(), QStringLiteral("u"));
      QCOMPARE(doc->toPlainText(), baseSource);
      QCoreApplication::processEvents();
      fixture->waitForFreshListAst();
      QVERIFY(!doc->findBlockByNumber(1).isVisible());
      QVERIFY(!doc->findBlockByNumber(2).isVisible());
      QVERIFY(!doc->findBlockByNumber(4).isVisible());
      QVERIFY(isCollapsed(3));

      QTest::keyClick(fixture->edit(), Qt::Key_R, Qt::ControlModifier);
      QCOMPARE(doc->toPlainText(), typedSource);
      QCoreApplication::processEvents();
      fixture->waitForFreshListAst();
      QVERIFY(!doc->findBlockByNumber(1).isVisible());
      QVERIFY(!doc->findBlockByNumber(2).isVisible());
      QVERIFY(!doc->findBlockByNumber(5).isVisible());
      QVERIFY(isCollapsed(4));
    }

    // 3c. Undo disabled during initial Return still keeps the following preview collapsed.
    {
      std::unique_ptr<Fixture> fixture;
      buildAdjacentEmptyEndpointFixture(InputMode::NormalMode, fixture);
      QVERIFY(fixture != nullptr);
      auto *doc = fixture->editor()->document();
      auto isCollapsed = [&](int p_blockNum) {
        (void)renderConcealEditor(*fixture);
        return BlockLayoutData::get(doc->findBlockByNumber(p_blockNum))->m_collapsedFoldedHeader;
      };
      doc->setUndoRedoEnabled(false);
      {
        QTextCursor c(doc->findBlockByNumber(0));
        c.movePosition(QTextCursor::EndOfBlock);
        fixture->edit()->setTextCursor(c);
      }
      QTest::keyClick(fixture->edit(), Qt::Key_Return);
      QCOMPARE(doc->toPlainText(), insertedSource);
      QCoreApplication::processEvents();
      fixture->waitForFreshListAst();
      QVERIFY(!doc->findBlockByNumber(1).isVisible());
      QVERIFY(!doc->findBlockByNumber(2).isVisible());
      QVERIFY(doc->findBlockByNumber(3).isVisible());
      QVERIFY(!doc->findBlockByNumber(5).isVisible());
      QVERIFY(isCollapsed(4));
    }
  }
}

void TestMarkdownEditor::testFencedCodeBlockMismatchedClosingFenceAndHighlight() {
  // 1. 4-backtick block containing shorter/different-char apparent closers, followed by prose,
  //    a longer tilde fence with '~' in its info string, a container-terminated unclosed fence
  //    inside a list item, and an independent trailing cpp code block.
  const QString source = QStringLiteral("````mermaid\n"
                                        "graph TD\n"
                                        "```\n"
                                        "~~~~\n"
                                        "````\n\n"
                                        "prose between blocks\n\n"
                                        "~~~~cpp ~meta\n"
                                        "int tildeVal = 1;\n"
                                        "~~~~~\n\n"
                                        "- item\n\n"
                                        "  ```cpp\n"
                                        "  int unclosed = 1;\n\n"
                                        "```cpp\n"
                                        "int before = 1;\n"
                                        "    ````\n"
                                        "int plain = 42;\n"
                                        "```\n");

  auto config = makeConcealConfig();
  Fixture f(source, -1, -1, config);
  QVERIFY(!renderConcealEditor(f).isNull());
  waitForConcealPublication(f);

  auto *doc = f.editor()->document();
  auto *hl = f.editor()->getHighlighter();

  auto verifyCodeBlocksWellFormed = [](const QVector<md::FencedCodeBlock> &p_blocks) {
    for (const auto &cb : p_blocks) {
      const int expectedLines = cb.m_endBlock - cb.m_startBlock + 1;
      QCOMPARE(cb.m_text.count(QLatin1Char('\n')) + 1, expectedLines);
      if (!cb.m_highlights.isEmpty()) {
        QCOMPARE(cb.m_highlights.size(), expectedLines);
      }
    }
  };

  const auto initialBlocks = hl->getCodeBlocks();
  verifyCodeBlocksWellFormed(initialBlocks);
  QCOMPARE(initialBlocks.size(), 3);
  QCOMPARE(initialBlocks.at(0).m_startBlock, 0);
  QCOMPARE(initialBlocks.at(0).m_endBlock, 4);
  QCOMPARE(initialBlocks.at(0).m_lang, QStringLiteral("mermaid"));
  QCOMPARE(initialBlocks.at(1).m_lang, QStringLiteral("cpp ~meta"));
  QCOMPARE(initialBlocks.at(2).m_lang, QStringLiteral("cpp"));
  // Indented 4-backtick line inside cpp block must stay body content, not terminate the block.
  QCOMPARE(initialBlocks.at(2).m_endBlock - initialBlocks.at(2).m_startBlock + 1, 5);
  QTRY_VERIFY_WITH_TIMEOUT(!hl->getCodeBlocks().at(2).m_highlights.isEmpty(), 5000);
  // Line after the indented apparent closer ("int plain = 42;") must still receive highlights.
  const int plainLineBlock = initialBlocks.at(2).m_startBlock + 3;
  QVERIFY(hl->getCodeBlocks().at(2).hasHighlight(plainLineBlock));
  QVERIFY(!hl->getCodeBlocks().at(2).getHighlight(plainLineBlock).isEmpty());

  // Delete one backtick from the 4-backtick opener; the trailing cpp block must remain isolated.
  QTextCursor cur(doc);
  cur.setPosition(0);
  cur.deleteChar();
  QCOMPARE(doc->begin().text(), QStringLiteral("```mermaid"));
  waitForConcealPublication(f);
  QTest::qWait(50);

  const auto afterBlocks = hl->getCodeBlocks();
  verifyCodeBlocksWellFormed(afterBlocks);
  QCOMPARE(afterBlocks.at(0).m_startBlock, 0);
  QCOMPARE(afterBlocks.at(0).m_endBlock, 2);
  QCOMPARE(afterBlocks.last().m_lang, QStringLiteral("cpp"));
  QCOMPARE(afterBlocks.last().m_endBlock - afterBlocks.last().m_startBlock + 1, 5);

  // Direct regression for the original crash: 3-backtick opener closed by a 4-backtick closer,
  // followed by prose and a cpp code block.
  const QString mismatchedSource = QStringLiteral("```mermaid\n"
                                                  "graph TD\n"
                                                  "A-->B\n"
                                                  "````\n\n"
                                                  "middle prose\n\n"
                                                  "```cpp\n"
                                                  "int x = 1;\n"
                                                  "```\n");
  f.editor()->setText(mismatchedSource);
  waitForConcealPublication(f);
  QTRY_VERIFY_WITH_TIMEOUT(
      hl->getCodeBlocks().size() == 2 && !hl->getCodeBlocks().at(1).m_highlights.isEmpty(), 5000);

  const auto mismatchedBlocks = hl->getCodeBlocks();
  verifyCodeBlocksWellFormed(mismatchedBlocks);
  QCOMPARE(mismatchedBlocks.size(), 2);
  QCOMPARE(mismatchedBlocks.at(0).m_startBlock, 0);
  QCOMPARE(mismatchedBlocks.at(0).m_endBlock, 3);
  QCOMPARE(mismatchedBlocks.at(0).m_lang, QStringLiteral("mermaid"));
  QCOMPARE(mismatchedBlocks.at(1).m_startBlock, 7);
  QCOMPARE(mismatchedBlocks.at(1).m_endBlock, 9);
  QCOMPARE(mismatchedBlocks.at(1).m_lang, QStringLiteral("cpp"));
  QVERIFY(mismatchedBlocks.at(1).hasHighlight(8));

  // Unclosed fence ending at EOF with a 4-space-indented apparent closing fence must NOT be
  // published as a closed block; its final line remains CodeBlock body content.
  const QString eofIndentedSource = QStringLiteral("```cpp\n"
                                                   "int a = 1;\n"
                                                   "    ````");
  f.editor()->setText(eofIndentedSource);
  waitForConcealPublication(f);
  QVERIFY(hl->getCodeBlocks().isEmpty());
  QCOMPARE(doc->lastBlock().userState(), static_cast<int>(md::HighlightBlockState::CodeBlock));

  // List-indented valid closer (2 cols relative to list = 4 absolute cols) MUST close and
  // highlight.
  const QString listClosedSource = QStringLiteral("- item\n\n"
                                                  "  ```cpp\n"
                                                  "  int x = 1;\n"
                                                  "    ```");
  f.editor()->setText(listClosedSource);
  waitForConcealPublication(f);
  QTRY_VERIFY_WITH_TIMEOUT(
      hl->getCodeBlocks().size() == 1 && !hl->getCodeBlocks().at(0).m_highlights.isEmpty(), 5000);
  verifyCodeBlocksWellFormed(hl->getCodeBlocks());
  QCOMPARE(hl->getCodeBlocks().at(0).m_startBlock, 2);
  QCOMPARE(hl->getCodeBlocks().at(0).m_endBlock, 4);
  QVERIFY(hl->getCodeBlocks().at(0).hasHighlight(3));

  // List-indented over-indented apparent closer at EOF (4 cols relative to list) MUST stay
  // unclosed.
  const QString listEofUnclosedSource = QStringLiteral("- item\n\n"
                                                       "    ```cpp\n"
                                                       "    int x = 1;\n"
                                                       "      ````");
  f.editor()->setText(listEofUnclosedSource);
  waitForConcealPublication(f);
  QVERIFY(hl->getCodeBlocks().isEmpty());
  QCOMPARE(doc->lastBlock().userState(), static_cast<int>(md::HighlightBlockState::CodeBlock));

  // Unclosed list-contained fence terminated by leaving the container onto a dedented outer fence:
  // must NOT publish overlapping blocks; only the outer block [4, 6] is published.
  const QString containerExitSource = QStringLiteral("- item\n\n"
                                                     "  ```cpp\n"
                                                     "  int x = 1;\n"
                                                     "````\n"
                                                     "outer\n"
                                                     "````");
  f.editor()->setText(containerExitSource);
  waitForConcealPublication(f);
  const auto containerExitBlocks = hl->getCodeBlocks();
  verifyCodeBlocksWellFormed(containerExitBlocks);
  QCOMPARE(containerExitBlocks.size(), 1);
  QCOMPARE(containerExitBlocks.at(0).m_startBlock, 4);
  QCOMPARE(containerExitBlocks.at(0).m_endBlock, 6);
}

namespace {
QWidget *findIndicatorsBorder(VTextEditor &p_editor) {
  const auto children = p_editor.findChildren<QWidget *>();
  for (auto *child : children) {
    if (QLatin1String(child->metaObject()->className()) == QLatin1String("vte::IndicatorsBorder")) {
      return child;
    }
  }
  return nullptr;
}

int blockCenterY(VTextEditor &p_editor, int p_blockNumber) {
  const auto block = p_editor.document()->findBlockByNumber(p_blockNumber);
  QTextCursor cursor(block);
  return p_editor.getTextEdit()->cursorRect(cursor).center().y();
}

void sendBorderMouseEvent(QWidget *p_border, QEvent::Type p_type, const QPoint &p_pos,
                          Qt::MouseButton p_button, Qt::MouseButtons p_buttons,
                          Qt::KeyboardModifiers p_modifiers = Qt::NoModifier) {
  QMouseEvent event(p_type, QPointF(p_pos), QPointF(p_border->mapToGlobal(p_pos)), p_button,
                    p_buttons, p_modifiers);
  QCoreApplication::sendEvent(p_border, &event);
}
} // namespace

void TestMarkdownEditor::testLineNumberClickSelectsWholeLine() {
  auto config = makeConfig();
  config->m_textEditorConfig->m_lineNumberType = VTextEditor::LineNumberType::Absolute;
  config->m_textEditorConfig->m_textFoldingEnabled = true;
  Fixture f(QStringLiteral("# Heading\nmiddle line\n\nlast line"), 0, 0, config);
  f.editor()->resize(600, 400);
  f.editor()->show();
  QVERIFY(QTest::qWaitForWindowExposed(f.editor()));
  QCoreApplication::processEvents();

  QWidget *border = findIndicatorsBorder(*f.editor());
  QVERIFY(border);
  QVERIFY(border->width() > 8);
  const int lineNumX = 4;
  auto *doc = f.editor()->document();

  // Click block 0 (first line).
  const QPoint p0(lineNumX, blockCenterY(*f.editor(), 0));
  sendBorderMouseEvent(border, QEvent::MouseButtonPress, p0, Qt::LeftButton, Qt::LeftButton);
  sendBorderMouseEvent(border, QEvent::MouseButtonRelease, p0, Qt::LeftButton, Qt::NoButton);
  QCOMPARE(f.edit()->textCursor().anchor(), doc->findBlockByNumber(0).position());
  QCOMPARE(f.edit()->textCursor().position(), doc->findBlockByNumber(1).position());
  QCOMPARE(f.edit()->selectedText(),
           QStringLiteral("# Heading") + QChar(QChar::ParagraphSeparator));
  QTextBlock selectedStartBlock;
  QCOMPARE(TextEditUtils::getSelectedBlockRange(f.edit(), selectedStartBlock), 1);
  QCOMPARE(selectedStartBlock.blockNumber(), 0);

  // Click block 2 (empty middle line).
  const QPoint p2(lineNumX, blockCenterY(*f.editor(), 2));
  sendBorderMouseEvent(border, QEvent::MouseButtonPress, p2, Qt::LeftButton, Qt::LeftButton);
  sendBorderMouseEvent(border, QEvent::MouseButtonRelease, p2, Qt::LeftButton, Qt::NoButton);
  QCOMPARE(f.edit()->textCursor().anchor(), doc->findBlockByNumber(2).position());
  QCOMPARE(f.edit()->textCursor().position(), doc->findBlockByNumber(3).position());
  QCOMPARE(f.edit()->selectedText(), QString(QChar(QChar::ParagraphSeparator)));

  // Click block 3 (non-empty last line).
  const QPoint p3(lineNumX, blockCenterY(*f.editor(), 3));
  sendBorderMouseEvent(border, QEvent::MouseButtonPress, p3, Qt::LeftButton, Qt::LeftButton);
  sendBorderMouseEvent(border, QEvent::MouseButtonRelease, p3, Qt::LeftButton, Qt::NoButton);
  const auto lastBlock = doc->findBlockByNumber(3);
  QCOMPARE(f.edit()->textCursor().anchor(), lastBlock.position());
  QCOMPARE(f.edit()->textCursor().position(), lastBlock.position() + lastBlock.length() - 1);
  QCOMPARE(f.edit()->selectedText(), QStringLiteral("last line"));

  // Clicking the folding marker column on block 0 still folds and does not select line 0.
  QTextCursor caret(doc->findBlockByNumber(1));
  f.edit()->setTextCursor(caret);
  const QPoint foldPos(border->width() - 3, blockCenterY(*f.editor(), 0));
  sendBorderMouseEvent(border, QEvent::MouseMove, foldPos, Qt::NoButton, Qt::NoButton);
  QTest::qWait(350);
  sendBorderMouseEvent(border, QEvent::MouseButtonPress, foldPos, Qt::LeftButton, Qt::LeftButton);
  sendBorderMouseEvent(border, QEvent::MouseButtonRelease, foldPos, Qt::LeftButton, Qt::NoButton);
  QVERIFY(!f.edit()->textCursor().hasSelection());
}

void TestMarkdownEditor::testLineNumberDragSelectsMultipleLines() {
  auto config = makeConfig();
  config->m_textEditorConfig->m_lineNumberType = VTextEditor::LineNumberType::Absolute;
  Fixture f(QStringLiteral("line0\nline1\nline2\nline3\nline4"), 0, 0, config);
  f.editor()->resize(600, 400);
  f.editor()->show();
  QVERIFY(QTest::qWaitForWindowExposed(f.editor()));
  QCoreApplication::processEvents();

  QWidget *border = findIndicatorsBorder(*f.editor());
  QVERIFY(border);
  const int lineNumX = 4;
  auto *doc = f.editor()->document();

  // Press on block 1, drag down to block 3.
  const QPoint p1(lineNumX, blockCenterY(*f.editor(), 1));
  const QPoint p3(lineNumX, blockCenterY(*f.editor(), 3));
  sendBorderMouseEvent(border, QEvent::MouseButtonPress, p1, Qt::LeftButton, Qt::LeftButton);
  sendBorderMouseEvent(border, QEvent::MouseMove, p3, Qt::NoButton, Qt::LeftButton);
  QCOMPARE(f.edit()->textCursor().anchor(), doc->findBlockByNumber(1).position());
  QCOMPARE(f.edit()->textCursor().position(), doc->findBlockByNumber(4).position());

  // Continue dragging upward past anchor to block 0.
  const QPoint p0(lineNumX, blockCenterY(*f.editor(), 0));
  sendBorderMouseEvent(border, QEvent::MouseMove, p0, Qt::NoButton, Qt::LeftButton);
  QCOMPARE(f.edit()->textCursor().anchor(), doc->findBlockByNumber(2).position());
  QCOMPARE(f.edit()->textCursor().position(), doc->findBlockByNumber(0).position());

  // Drag back down to last block (block 4).
  const QPoint p4(lineNumX, blockCenterY(*f.editor(), 4));
  sendBorderMouseEvent(border, QEvent::MouseMove, p4, Qt::NoButton, Qt::LeftButton);
  const auto b4 = doc->findBlockByNumber(4);
  QCOMPARE(f.edit()->textCursor().anchor(), doc->findBlockByNumber(1).position());
  QCOMPARE(f.edit()->textCursor().position(), b4.position() + b4.length() - 1);

  // Release and verify further hover moves do not modify the selection.
  sendBorderMouseEvent(border, QEvent::MouseButtonRelease, p4, Qt::LeftButton, Qt::NoButton);
  const int settledAnchor = f.edit()->textCursor().anchor();
  const int settledPos = f.edit()->textCursor().position();
  sendBorderMouseEvent(border, QEvent::MouseMove, p0, Qt::NoButton, Qt::NoButton);
  QCOMPARE(f.edit()->textCursor().anchor(), settledAnchor);
  QCOMPARE(f.edit()->textCursor().position(), settledPos);
}

void TestMarkdownEditor::testLineNumberShiftClickExtendsSelection() {
  auto config = makeConfig();
  config->m_textEditorConfig->m_lineNumberType = VTextEditor::LineNumberType::Absolute;
  Fixture f(QStringLiteral("line0\nline1\nline2\nline3\nline4\n"), 0, 0, config);
  f.editor()->resize(600, 400);
  f.editor()->show();
  QVERIFY(QTest::qWaitForWindowExposed(f.editor()));
  QCoreApplication::processEvents();

  QWidget *border = findIndicatorsBorder(*f.editor());
  QVERIFY(border);
  const int lineNumX = 4;
  auto *doc = f.editor()->document();
  QCOMPARE(doc->blockCount(), 6);

  // Click block 2, then Shift+click block 4 -> blocks 2..4 selected.
  const QPoint p2(lineNumX, blockCenterY(*f.editor(), 2));
  const QPoint p4(lineNumX, blockCenterY(*f.editor(), 4));
  sendBorderMouseEvent(border, QEvent::MouseButtonPress, p2, Qt::LeftButton, Qt::LeftButton);
  sendBorderMouseEvent(border, QEvent::MouseButtonRelease, p2, Qt::LeftButton, Qt::NoButton);
  sendBorderMouseEvent(border, QEvent::MouseButtonPress, p4, Qt::LeftButton, Qt::LeftButton,
                       Qt::ShiftModifier);
  sendBorderMouseEvent(border, QEvent::MouseButtonRelease, p4, Qt::LeftButton, Qt::NoButton,
                       Qt::ShiftModifier);
  QCOMPARE(f.edit()->textCursor().anchor(), doc->findBlockByNumber(2).position());
  QCOMPARE(f.edit()->textCursor().position(), doc->findBlockByNumber(5).position());

  // Drag up from block 3 to block 2, release, then Shift+click block 0 -> blocks 0..3 selected.
  const QPoint p3(lineNumX, blockCenterY(*f.editor(), 3));
  const QPoint p0(lineNumX, blockCenterY(*f.editor(), 0));
  sendBorderMouseEvent(border, QEvent::MouseButtonPress, p3, Qt::LeftButton, Qt::LeftButton);
  sendBorderMouseEvent(border, QEvent::MouseMove, p2, Qt::NoButton, Qt::LeftButton);
  sendBorderMouseEvent(border, QEvent::MouseButtonRelease, p2, Qt::LeftButton, Qt::NoButton);
  sendBorderMouseEvent(border, QEvent::MouseButtonPress, p0, Qt::LeftButton, Qt::LeftButton,
                       Qt::ShiftModifier);
  sendBorderMouseEvent(border, QEvent::MouseButtonRelease, p0, Qt::LeftButton, Qt::NoButton,
                       Qt::ShiftModifier);
  QCOMPARE(f.edit()->textCursor().anchor(), doc->findBlockByNumber(4).position());
  QCOMPARE(f.edit()->textCursor().position(), doc->findBlockByNumber(0).position());

  // Empty final block (block 5): drag up from block 5 to block 4, release, Shift+click block 5
  // must keep anchor on block 5 (not decrement to block 4).
  const QPoint p5(lineNumX, blockCenterY(*f.editor(), 5));
  sendBorderMouseEvent(border, QEvent::MouseButtonPress, p5, Qt::LeftButton, Qt::LeftButton);
  sendBorderMouseEvent(border, QEvent::MouseMove, p4, Qt::NoButton, Qt::LeftButton);
  sendBorderMouseEvent(border, QEvent::MouseButtonRelease, p4, Qt::LeftButton, Qt::NoButton);
  sendBorderMouseEvent(border, QEvent::MouseButtonPress, p5, Qt::LeftButton, Qt::LeftButton,
                       Qt::ShiftModifier);
  sendBorderMouseEvent(border, QEvent::MouseButtonRelease, p5, Qt::LeftButton, Qt::NoButton,
                       Qt::ShiftModifier);
  QCOMPARE(f.edit()->textCursor().anchor(), doc->findBlockByNumber(5).position());
  QCOMPARE(f.edit()->textCursor().position(), doc->findBlockByNumber(5).position());
}

void TestMarkdownEditor::testLineNumberSelectionUnfoldsFoldedBlocks() {
  auto config = makeConfig();
  config->m_textEditorConfig->m_lineNumberType = VTextEditor::LineNumberType::Absolute;
  config->m_textEditorConfig->m_textFoldingEnabled = true;
  Fixture f(QStringLiteral("lead\n# H1\nbody1\n## H2\nbody2\n# Tail\nhidden"), 0, 0, config);
  f.editor()->resize(600, 500);
  f.editor()->show();
  QVERIFY(QTest::qWaitForWindowExposed(f.editor()));
  waitForConcealPublication(f);

  QWidget *border = findIndicatorsBorder(*f.editor());
  QVERIFY(border);
  const int lineNumX = 4;
  auto *doc = f.editor()->document();

  auto foldBlock = [&](int p_blockNumber) {
    QTextCursor c(doc->findBlockByNumber(p_blockNumber));
    f.edit()->setTextCursor(c);
    QVERIFY(f.editor()->foldAtCursor());
    QCoreApplication::processEvents();
  };

  // 1) Click on folded header # H1 unfolds it first, then selects # H1.
  foldBlock(3); // ## H2 -> hides body2 (4)
  foldBlock(1); // # H1 -> hides 2..4
  QVERIFY(!doc->findBlockByNumber(2).isVisible());
  QVERIFY(!doc->findBlockByNumber(4).isVisible());
  const QPoint pH1(lineNumX, blockCenterY(*f.editor(), 1));
  sendBorderMouseEvent(border, QEvent::MouseButtonPress, pH1, Qt::LeftButton, Qt::LeftButton);
  sendBorderMouseEvent(border, QEvent::MouseButtonRelease, pH1, Qt::LeftButton, Qt::NoButton);
  QVERIFY(doc->findBlockByNumber(2).isVisible());
  QCOMPARE(f.edit()->textCursor().anchor(), doc->findBlockByNumber(1).position());
  QCOMPARE(f.edit()->textCursor().position(), doc->findBlockByNumber(2).position());

  // 2) Drag from lead directly below folded tail (# Tail) unfolds both # H1/## H2 and # Tail.
  foldBlock(1); // # H1
  foldBlock(5); // # Tail -> hides hidden (6)
  QVERIFY(!doc->findBlockByNumber(2).isVisible());
  QVERIFY(!doc->findBlockByNumber(6).isVisible());
  const QPoint pLead(lineNumX, blockCenterY(*f.editor(), 0));
  const QPoint pBelowTail(lineNumX, blockCenterY(*f.editor(), 5) + 80);
  sendBorderMouseEvent(border, QEvent::MouseButtonPress, pLead, Qt::LeftButton, Qt::LeftButton);
  sendBorderMouseEvent(border, QEvent::MouseMove, pBelowTail, Qt::NoButton, Qt::LeftButton);
  sendBorderMouseEvent(border, QEvent::MouseButtonRelease, pBelowTail, Qt::LeftButton,
                       Qt::NoButton);
  for (int i = 0; i < doc->blockCount(); ++i) {
    QVERIFY2(doc->findBlockByNumber(i).isVisible(), qPrintable(QString::number(i)));
  }
  const auto b6 = doc->findBlockByNumber(6);
  QCOMPARE(f.edit()->textCursor().anchor(), doc->findBlockByNumber(0).position());
  QCOMPARE(f.edit()->textCursor().position(), b6.position() + b6.length() - 1);

  // 3) Drag upward from # Tail across folded # H1 (with nested folded ## H2) unfolds all.
  foldBlock(3);
  foldBlock(1);
  QVERIFY(!doc->findBlockByNumber(2).isVisible());
  QVERIFY(!doc->findBlockByNumber(4).isVisible());
  const QPoint pTail(lineNumX, blockCenterY(*f.editor(), 5));
  const QPoint pH1Again(lineNumX, blockCenterY(*f.editor(), 1));
  sendBorderMouseEvent(border, QEvent::MouseButtonPress, pTail, Qt::LeftButton, Qt::LeftButton);
  sendBorderMouseEvent(border, QEvent::MouseMove, pH1Again, Qt::NoButton, Qt::LeftButton);
  sendBorderMouseEvent(border, QEvent::MouseButtonRelease, pH1Again, Qt::LeftButton, Qt::NoButton);
  QVERIFY(doc->findBlockByNumber(2).isVisible());
  QVERIFY(doc->findBlockByNumber(4).isVisible());
  QCOMPARE(f.edit()->textCursor().anchor(), doc->findBlockByNumber(6).position());
  QCOMPARE(f.edit()->textCursor().position(), doc->findBlockByNumber(1).position());
}

void TestMarkdownEditor::testLineNumberSelectionWithConcealmentAndViMode() {
  // Persistent concealment on following line must not shift the whole-line endpoint past '**'.
  {
    auto config = makeConfig();
    config->m_textEditorConfig->m_lineNumberType = VTextEditor::LineNumberType::Absolute;
    config->m_concealRules.setPreset(MarkdownConcealPreset::Aggressive);
    Fixture f(QStringLiteral("first\n**bold**\nlast"), 2, 0, config);
    f.editor()->resize(600, 400);
    f.editor()->show();
    QVERIFY(QTest::qWaitForWindowExposed(f.editor()));
    waitForConcealPublication(f);

    QWidget *border = findIndicatorsBorder(*f.editor());
    QVERIFY(border);
    auto *doc = f.editor()->document();
    const QPoint p0(4, blockCenterY(*f.editor(), 0));
    sendBorderMouseEvent(border, QEvent::MouseButtonPress, p0, Qt::LeftButton, Qt::LeftButton);
    sendBorderMouseEvent(border, QEvent::MouseButtonRelease, p0, Qt::LeftButton, Qt::NoButton);
    QCOMPARE(f.edit()->textCursor().anchor(), doc->findBlockByNumber(0).position());
    QCOMPARE(f.edit()->textCursor().position(), doc->findBlockByNumber(1).position());
    QCOMPARE(f.edit()->selectedText(), QStringLiteral("first") + QChar(QChar::ParagraphSeparator));
  }

  // Vi mode: whole-line selection preserves exact endpoints and supports delete & Escape.
  {
    auto config = makeConfig();
    config->m_textEditorConfig->m_inputMode = InputMode::ViMode;
    config->m_textEditorConfig->m_lineNumberType = VTextEditor::LineNumberType::Absolute;
    config->m_concealRules.setPreset(MarkdownConcealPreset::Aggressive);
    Fixture f(QStringLiteral("first\n**bold**\nlast"), 2, 0, config);
    f.editor()->resize(600, 400);
    f.editor()->show();
    QVERIFY(QTest::qWaitForWindowExposed(f.editor()));
    waitForConcealPublication(f);

    QWidget *border = findIndicatorsBorder(*f.editor());
    QVERIFY(border);
    auto *doc = f.editor()->document();
    const QPoint p0(4, blockCenterY(*f.editor(), 0));
    sendBorderMouseEvent(border, QEvent::MouseButtonPress, p0, Qt::LeftButton, Qt::LeftButton);
    sendBorderMouseEvent(border, QEvent::MouseButtonRelease, p0, Qt::LeftButton, Qt::NoButton);
    QCOMPARE(f.edit()->textCursor().anchor(), doc->findBlockByNumber(0).position());
    QCOMPARE(f.edit()->textCursor().position(), doc->findBlockByNumber(1).position());

    QTest::keyClick(f.edit(), Qt::Key_D);
    QCOMPARE(f.text(), QStringLiteral("**bold**\nlast"));

    // Select EOF line in Vi mode and Escape back to normal mode cleanly.
    const QPoint pLast(4, blockCenterY(*f.editor(), 1));
    sendBorderMouseEvent(border, QEvent::MouseButtonPress, pLast, Qt::LeftButton, Qt::LeftButton);
    sendBorderMouseEvent(border, QEvent::MouseButtonRelease, pLast, Qt::LeftButton, Qt::NoButton);
    QCOMPARE(f.edit()->selectedText(), QStringLiteral("last"));
    QTest::keyClick(f.edit(), Qt::Key_Escape);
    QVERIFY(!f.edit()->hasSelection());
    QCOMPARE(f.text(), QStringLiteral("**bold**\nlast"));
  }

  // Pending async conceal publication after selecting line 0 must not advance endpoint past '**'.
  for (const auto mode : {InputMode::NormalMode, InputMode::ViMode}) {
    auto config = makeConfig();
    config->m_textEditorConfig->m_inputMode = mode;
    config->m_textEditorConfig->m_lineNumberType = VTextEditor::LineNumberType::Absolute;
    config->m_concealRules.setPreset(MarkdownConcealPreset::Aggressive);
    Fixture f(QStringLiteral("seed\nplain\nlast"), 2, 0, config);
    f.editor()->resize(600, 400);
    f.editor()->show();
    QVERIFY(QTest::qWaitForWindowExposed(f.editor()));
    waitForConcealPublication(f);

    QWidget *border = findIndicatorsBorder(*f.editor());
    QVERIFY(border);
    f.editor()->setText(QStringLiteral("first\n**bold**\nlast"));
    auto *doc = f.editor()->document();
    const QPoint p0(4, blockCenterY(*f.editor(), 0));
    sendBorderMouseEvent(border, QEvent::MouseButtonPress, p0, Qt::LeftButton, Qt::LeftButton);
    sendBorderMouseEvent(border, QEvent::MouseButtonRelease, p0, Qt::LeftButton, Qt::NoButton);
    waitForConcealPublication(f);
    QCOMPARE(f.edit()->textCursor().anchor(), doc->findBlockByNumber(0).position());
    QCOMPARE(f.edit()->textCursor().position(), doc->findBlockByNumber(1).position());
    QCOMPARE(f.edit()->selectedText(), QStringLiteral("first") + QChar(QChar::ParagraphSeparator));

    if (mode == InputMode::ViMode) {
      QTest::keyClick(f.edit(), Qt::Key_D);
    } else {
      f.edit()->removeSelectedText();
    }
    QCOMPARE(f.text(), QStringLiteral("**bold**\nlast"));
  }
}

void TestMarkdownEditor::testLineNumberSelectionScrollPolicy() {
  // 1) Horizontally scrolled unwrapped document preserves horizontal scrollbar on click and drag.
  {
    auto config = makeConfig();
    config->m_textEditorConfig->m_lineNumberType = VTextEditor::LineNumberType::Absolute;
    config->m_textEditorConfig->m_wrapMode = WrapMode::NoWrap;
    const QString longLine(300, QLatin1Char('x'));
    Fixture f(longLine + QStringLiteral("\n") + longLine + QStringLiteral("\n") + longLine, 0, 0,
              config);
    f.editor()->resize(300, 200);
    f.editor()->show();
    QVERIFY(QTest::qWaitForWindowExposed(f.editor()));
    QCoreApplication::processEvents();

    auto *hbar = f.edit()->horizontalScrollBar();
    QVERIFY(hbar && hbar->maximum() > 40);
    hbar->setValue(40);
    QCoreApplication::processEvents();
    const int hBefore = hbar->value();
    QVERIFY(hBefore > 0);

    QWidget *border = findIndicatorsBorder(*f.editor());
    QVERIFY(border);
    const QPoint p0(4, blockCenterY(*f.editor(), 0));
    const QPoint p2(4, blockCenterY(*f.editor(), 2));
    sendBorderMouseEvent(border, QEvent::MouseButtonPress, p0, Qt::LeftButton, Qt::LeftButton);
    QCOMPARE(hbar->value(), hBefore);
    sendBorderMouseEvent(border, QEvent::MouseMove, p2, Qt::NoButton, Qt::LeftButton);
    QCOMPARE(hbar->value(), hBefore);
    sendBorderMouseEvent(border, QEvent::MouseButtonRelease, p2, Qt::LeftButton, Qt::NoButton);
    QCOMPARE(hbar->value(), hBefore);
  }

  // 2) Stationary pointer below viewport auto-scrolls vertically (including wrapped lines)
  //    and stops cleanly on release.
  {
    auto config = makeConfig();
    config->m_textEditorConfig->m_lineNumberType = VTextEditor::LineNumberType::Absolute;
    config->m_textEditorConfig->m_wrapMode = WrapMode::WordWrapOrAnywhere;
    QStringList lines;
    for (int i = 0; i < 30; ++i) {
      lines << (i == 3 ? QString(240, QLatin1Char('w')) : QStringLiteral("line %1").arg(i));
    }
    Fixture f(lines.join(QLatin1Char('\n')), 0, 0, config);
    f.editor()->resize(260, 140);
    f.editor()->show();
    QVERIFY(QTest::qWaitForWindowExposed(f.editor()));
    QCoreApplication::processEvents();

    auto *vbar = f.edit()->verticalScrollBar();
    QVERIFY(vbar && vbar->maximum() > 0);
    vbar->setValue(0);
    QCoreApplication::processEvents();

    QWidget *border = findIndicatorsBorder(*f.editor());
    QVERIFY(border);
    const QPoint p0(4, blockCenterY(*f.editor(), 0));
    const QPoint pBelow(4, border->height() + 20);
    sendBorderMouseEvent(border, QEvent::MouseButtonPress, p0, Qt::LeftButton, Qt::LeftButton);
    sendBorderMouseEvent(border, QEvent::MouseMove, pBelow, Qt::NoButton, Qt::LeftButton);
    const int posAfterFirstMove = f.edit()->textCursor().position();
    QTRY_VERIFY_WITH_TIMEOUT(
        vbar->value() > 0 && f.edit()->textCursor().position() > posAfterFirstMove, 1000);

    sendBorderMouseEvent(border, QEvent::MouseButtonRelease, pBelow, Qt::LeftButton, Qt::NoButton);
    const int vAfterRelease = vbar->value();
    const int posAfterRelease = f.edit()->textCursor().position();
    QTest::qWait(150);
    QCOMPARE(vbar->value(), vAfterRelease);
    QCOMPARE(f.edit()->textCursor().position(), posAfterRelease);

    // Intervening popup taking capture cancels auto-scroll without a mouseReleaseEvent.
    vbar->setValue(0);
    QCoreApplication::processEvents();
    sendBorderMouseEvent(border, QEvent::MouseButtonPress, p0, Qt::LeftButton, Qt::LeftButton);
    sendBorderMouseEvent(border, QEvent::MouseMove, pBelow, Qt::NoButton, Qt::LeftButton);
    QTRY_VERIFY_WITH_TIMEOUT(vbar->value() > 0, 1000);

    QWidget popup(nullptr, Qt::Popup);
    popup.resize(40, 40);
    popup.show();
    QCoreApplication::processEvents();
    QTest::qWait(80);
    const int vAfterPopup = vbar->value();
    const int posAfterPopup = f.edit()->textCursor().position();
    QTest::qWait(150);
    QCOMPARE(vbar->value(), vAfterPopup);
    QCOMPARE(f.edit()->textCursor().position(), posAfterPopup);
    popup.close();
  }
}

QTEST_MAIN(tests::TestMarkdownEditor)

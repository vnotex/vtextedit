#include "test_richtexteditor.h"

#include <QAbstractItemView>
#include <QAbstractTextDocumentLayout>
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QContextMenuEvent>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFileInfo>
#include <QGuiApplication>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMimeData>
#include <QPdfWriter>
#include <QScopeGuard>
#include <QScrollBar>
#include <QSignalSpy>
#include <QSpinBox>
#include <QStyleHints>
#include <QTemporaryDir>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextFrame>
#include <QTextList>
#include <QTextTable>
#include <QToolButton>
#include <QVBoxLayout>

#include <inputmode/abstractinputmode.h>
#include <vtextedit/markdowneditorconfig.h>
#include <vtextedit/richtexteditorconfig.h>
#include <vtextedit/vmarkdowneditor.h>
#include <vtextedit/vrichtexteditor.h>
#include <vtextedit/vtextedit.h>

using namespace tests;
using namespace vte;

namespace {
// createMimeDataFromSelection() is protected API; a subclass is the supported
// way to reach it.
class ExposedTextEdit : public VTextEdit {
public:
  using VTextEdit::createMimeDataFromSelection;
};

QSharedPointer<RichTextEditorConfig> configWithMode(InputMode p_mode) {
  auto config = QSharedPointer<RichTextEditorConfig>::create();
  config->m_inputMode = p_mode;
  return config;
}

// Own the published status widget separately from the host, including on assertion failure.
struct ViSearchHost {
  QWidget m_host;
  VRichTextEditor *m_editor;
  VTextEdit *m_edit;
  QSharedPointer<QWidget> m_status;

  explicit ViSearchHost(const QString &p_source) {
    auto layout = new QVBoxLayout(&m_host);
    m_editor = new VRichTextEditor(configWithMode(InputMode::ViMode), &m_host);
    m_edit = m_editor->getTextEdit();
    m_edit->setPlainText(p_source);
    layout->addWidget(m_editor);
    m_status = m_editor->inputModeStatusWidget();
    layout->addWidget(m_status.data());
    m_status->show();
    m_host.show();
    m_host.activateWindow();
    m_edit->setFocus();
  }

  ~ViSearchHost() { m_status->setParent(nullptr); }

  void setPosition(int p_position) {
    auto cursor = m_edit->textCursor();
    cursor.setPosition(p_position);
    m_edit->setTextCursor(cursor);
  }

  bool search(const QString &p_keys, const QString &p_pattern) {
    QTest::keyClicks(m_edit, p_keys);
    auto prompt = qobject_cast<QLineEdit *>(QApplication::focusWidget());
    if (!prompt || !prompt->isVisible() ||
        prompt->objectName() != QStringLiteral("CommandText.EmulatedCommandBar.KateVi")) {
      return false;
    }
    QTest::keyClicks(prompt, p_pattern);
    return prompt->hasFocus();
  }

  bool close(int p_key = Qt::Key_Return, Qt::KeyboardModifiers p_modifiers = Qt::NoModifier) {
    QTest::keyClick(QApplication::focusWidget(), static_cast<Qt::Key>(p_key), p_modifiers);
    return m_edit->hasFocus();
  }

  int position() const { return m_edit->textCursor().position(); }
};

QImage characterPixels(VTextEdit *p_edit, int p_position) {
  QTextCursor cursor(p_edit->document());
  cursor.setPosition(p_position);
  auto rect = p_edit->cursorRect(cursor);
  cursor.movePosition(QTextCursor::NextCharacter);
  rect.setRight(qMax(rect.left() + 1, p_edit->cursorRect(cursor).left() - 1));
  return p_edit->viewport()->grab(rect).toImage();
}

// A short document with a bold run and a bullet list.
const char *c_html = "<p>plain <b>bold</b> tail</p>"
                     "<ul><li>alpha</li><li>beta</li></ul>";

bool isBoldAt(QTextDocument *p_doc, int p_position) {
  QTextCursor cursor(p_doc);
  cursor.setPosition(p_position);
  return cursor.charFormat().fontWeight() > QFont::Normal;
}
} // namespace

void TestRichTextEditor::testViGraphemeEdits_data() {
  QTest::addColumn<QString>("character");
  QTest::newRow("non-bmp") << QStringLiteral("\U0001F600");
  QTest::newRow("combining-mark") << QStringLiteral("e\u0301");
  QTest::newRow("joined-emoji") << QStringLiteral("\U0001F469\u200D\U0001F4BB");
}

void TestRichTextEditor::testViGraphemeEdits() {
  QFETCH(QString, character);
  ViSearchHost host(QStringLiteral("a") + character + QStringLiteral("b"));
  auto edit = host.m_edit;
  const QString original = edit->toPlainText();
  QTest::keyClicks(edit, "2l");
  QCOMPARE(host.position(), 1 + character.size());
  QTest::keyClicks(edit, "h");
  QCOMPARE(host.position(), 1);
  QTest::keyClicks(edit, "x");
  QCOMPARE(edit->toPlainText(), QStringLiteral("ab"));
  QTest::keyClicks(edit, "P");
  QCOMPARE(edit->toPlainText(), original);
  QCOMPARE(host.position(), 1);
  QTest::keyClicks(edit, "lX");
  QCOMPARE(edit->toPlainText(), QStringLiteral("ab"));
  edit->setPlainText(original);
  QTest::keyClicks(edit, "lrz");
  QCOMPARE(edit->toPlainText(), QStringLiteral("azb"));
  edit->setPlainText(original);
  QTest::keyClicks(edit, "vld");
  QCOMPARE(edit->toPlainText(), QStringLiteral("b"));
  edit->setPlainText(character + character);
  QTest::keyClicks(edit, "$");
  QCOMPARE(host.position(), character.size());
  QTest::keyClicks(edit, "3rx");
  QCOMPARE(edit->toPlainText(), character + character);
  QTest::keyClicks(edit, "a!");
  QTest::keyClick(edit, Qt::Key_Escape);
  QCOMPARE(edit->toPlainText(), character + character + QStringLiteral("!"));
}

void TestRichTextEditor::testViVisualReplacementPreservesParagraphs() {
  const auto source = QStringLiteral("a\U0001F600\n\ne\u0301d\ntail");
  ViSearchHost host(source);
  auto edit = host.m_edit;
  QTest::keyClicks(edit, "v2j$rx");
  QCOMPARE(edit->toPlainText(), QStringLiteral("xx\n\nxx\ntail"));
  QTest::keyClicks(edit, "u");
  QCOMPARE(edit->toPlainText(), source);
  host.setPosition(0);
  QTest::keyClicks(edit, "V2jrZ");
  QCOMPARE(edit->toPlainText(), QStringLiteral("ZZ\n\nZZ\ntail"));
  edit->setPlainText(QStringLiteral("ab\ncd"));
  QTest::keyClicks(edit, "vjyp");
  QCOMPARE(edit->toPlainText(), QStringLiteral("aab\ncb\ncd"));
  QCOMPARE(host.position(), 1);
}

void TestRichTextEditor::testViReadOnlyCommands() {
  ViSearchHost host(QStringLiteral("123 one\ntwo\nthree"));
  auto edit = host.m_edit;
  QTest::keyClicks(edit, "qaxq");
  QCOMPARE(edit->toPlainText(), QStringLiteral("23 one\ntwo\nthree"));
  const auto original = edit->toPlainText();
  host.m_editor->setReadOnly(true);
  const auto revision = edit->document()->revision();
  for (const auto *keys : {"x", "dd", "cw", "rZ", "R", "p", "u", ".", "J", ">>", "<<", "==", "~",
                           "@a", "Vd", "o", "i"}) {
    host.setPosition(0);
    QTest::keyClicks(edit, keys);
    QCOMPARE(host.m_editor->getEditorMode(), EditorMode::ViModeNormal);
    QCOMPARE(edit->toPlainText(), original);
  }
  // Visual '=' deliberately keeps the selection. It must not realign the document.
  QTest::keyClicks(edit, "v=");
  QCOMPARE(host.m_editor->getEditorMode(), EditorMode::ViModeVisual);
  QTest::keyClick(edit, Qt::Key_Escape);
  QCOMPARE(host.m_editor->getEditorMode(), EditorMode::ViModeNormal);
  for (auto key : {Qt::Key_R, Qt::Key_A, Qt::Key_X}) {
    QTest::keyClick(edit, key, Qt::ControlModifier);
  }
  QCOMPARE(edit->document()->revision(), revision);
  QTest::keyClicks(edit, "ggvj");
  QCOMPARE(host.m_editor->getEditorMode(), EditorMode::ViModeVisual);
  QCOMPARE(edit->textCursor().blockNumber(), 1);
  QTest::keyClick(edit, Qt::Key_Escape);
  QTest::keyClicks(edit, "V");
  QCOMPARE(host.m_editor->getEditorMode(), EditorMode::ViModeVisualLine);
  QTest::keyClicks(edit, "y");
  host.m_editor->setReadOnly(false);
  QTest::keyClicks(edit, "ggp");
  QCOMPARE(edit->toPlainText(), QStringLiteral("23 one\ntwo\ntwo\nthree"));
}

void TestRichTextEditor::testViCountLimits() {
  ViSearchHost host(QStringLiteral("abc\ndef"));
  auto edit = host.m_edit;
  QTest::keyClicks(edit, "4294967297dd");
  QCOMPARE(edit->toPlainText(), QStringLiteral("abc\ndef"));
  QTest::keyClicks(edit, "65536d65536l");
  QCOMPARE(edit->toPlainText(), QStringLiteral("abc\ndef"));
  QTest::keyClicks(edit, "99yyP");
  QCOMPARE(edit->toPlainText(), QStringLiteral("abc\ndef\nabc\ndef"));
  QTest::keyClicks(edit, "gg2d2l");
  QCOMPARE(edit->toPlainText(), QStringLiteral("\ndef\nabc\ndef"));
}

void TestRichTextEditor::testViMarksAndVisualObjects() {
  ViSearchHost host(QStringLiteral("zero\n  one two"));
  auto edit = host.m_edit;
  host.setPosition(8);
  QTest::keyClicks(edit, "magg");
  QCOMPARE(host.position(), 0);
  QTest::keyClicks(edit, "iXY");
  QTest::keyClick(edit, Qt::Key_Escape);
  QTest::keyClicks(edit, "`a");
  QCOMPARE(host.position(), 10);
  QTest::keyClicks(edit, "'a");
  QCOMPARE(host.position(), 9);
  QTest::keyClicks(edit, "lviwmb");
  QCOMPARE(host.m_editor->getEditorMode(), EditorMode::ViModeVisual);
  QTest::keyClicks(edit, "d");
  QCOMPARE(edit->toPlainText(), QStringLiteral("XYzero\n   two"));
  edit->setPlainText(QStringLiteral("a(bcd)e"));
  QTest::keyClicks(edit, "3lvi)d");
  QCOMPARE(edit->toPlainText(), QStringLiteral("a()e"));

  // vip from middle of a multi-line paragraph must select the whole paragraph, not paste.
  edit->setPlainText(QStringLiteral("first line\nsecond line\n\nthird line"));
  host.setPosition(15); // line 1, col 4 ('n' in "second")
  QTest::keyClicks(edit, "vip");
  QCOMPARE(host.m_editor->getEditorMode(), EditorMode::ViModeVisual);
  // Vi block cursor sits on the final selected char ('e'); Qt selection ends at the cursor,
  // while Vi's inclusive command range covers the full paragraph (verified by 'd' below).
  QCOMPARE(edit->textCursor().selectionStart(), 0);
  QCOMPARE(host.position(), 21); // line 1, col 10 ('e' in "second line")
  QTest::keyClicks(edit, "d");
  QCOMPARE(edit->toPlainText(), QStringLiteral("\n\nthird line"));

  // vap from middle of a paragraph includes trailing blank line (or leading on last paragraph).
  edit->setPlainText(QStringLiteral("p1 a\np1 b\n\np2 a\np2 b"));
  host.setPosition(7); // line 1, col 2 (' ' in "p1 b")
  QTest::keyClicks(edit, "vapd");
  QCOMPARE(edit->toPlainText(), QStringLiteral("\np2 a\np2 b"));

  edit->setPlainText(QStringLiteral("p1\n\np2 a\np2 b"));
  host.setPosition(11); // line 3, col 2 (' ' in "p2 b")
  QTest::keyClicks(edit, "vapd");
  QCOMPARE(edit->toPlainText(), QStringLiteral("p1\n"));

  // vis / vas from middle of a sentence.
  edit->setPlainText(QStringLiteral("One two. Three four."));
  host.setPosition(13); // 'e' in "Three"
  QTest::keyClicks(edit, "visd");
  QCOMPARE(edit->toPlainText(), QStringLiteral("One two. "));

  edit->setPlainText(QStringLiteral("One two. Three four."));
  host.setPosition(4); // 't' in "two"
  QTest::keyClicks(edit, "vasd");
  QCOMPARE(edit->toPlainText(), QStringLiteral("Three four."));

  // Normal-mode yip / yis keep cursor placement at start of object and yank the object.
  edit->setPlainText(QStringLiteral("alpha\nbeta\n\ngamma"));
  host.setPosition(8); // line 1, col 2 ('t' in "beta")
  QTest::keyClicks(edit, "yip");
  QCOMPARE(host.position(), 0);
  QTest::keyClicks(edit, "G$p");
  QCOMPARE(edit->toPlainText(), QStringLiteral("alpha\nbeta\n\ngammaalpha\nbeta"));

  edit->setPlainText(QStringLiteral("One two. Three four."));
  host.setPosition(13);
  QTest::keyClicks(edit, "yis");
  QCOMPARE(host.position(), 9);
  QTest::keyClicks(edit, "$p");
  QCOMPARE(edit->toPlainText(), QStringLiteral("One two. Three four.Three four."));

  // Visual-mode text objects after moving the cursor:
  // 1) Enclosing/straddling text object expands m_start backward (vl then iw, vl then i), vi)a)).
  edit->setPlainText(QStringLiteral("alpha beta"));
  host.setPosition(7); // 'e' in "beta"
  QTest::keyClicks(edit, "vliwd");
  QCOMPARE(edit->toPlainText(), QStringLiteral("alpha "));

  edit->setPlainText(QStringLiteral("a(bcd)e"));
  host.setPosition(3); // 'c'
  QTest::keyClicks(edit, "vli)d");
  QCOMPARE(edit->toPlainText(), QStringLiteral("a()e"));

  edit->setPlainText(QStringLiteral("a(bcd)e"));
  host.setPosition(3); // 'c'
  QTest::keyClicks(edit, "vi)a)d");
  QCOMPARE(edit->toPlainText(), QStringLiteral("ae"));

  // 2) Forward extension across words: m_start stays at 0, cursor extends to end of "beta".
  edit->setPlainText(QStringLiteral("alpha beta"));
  host.setPosition(0);
  QTest::keyClicks(edit, "vwiwd");
  QCOMPARE(edit->toPlainText(), QString());

  // 3) Backward extension across words: m_start stays at col 6 ('b'), cursor extends to col 0.
  edit->setPlainText(QStringLiteral("alpha beta"));
  host.setPosition(6); // 'b' in "beta"
  QTest::keyClicks(edit, "vbiwd");
  QCOMPARE(edit->toPlainText(), QStringLiteral("eta"));
}

void TestRichTextEditor::testViJumpMarks() {
  // Basic `` / '' toggle, aliases `' / '`, unset mark no-op, and tracked edits.
  {
    ViSearchHost host(QStringLiteral("alpha\n  beta gamma\n  delta\nomega"));
    auto edit = host.m_edit;
    // Before any jump, `` and '' are no-ops.
    host.setPosition(11); // line 1, col 5 ('a' in "beta")
    QTest::keyClicks(edit, "``");
    QCOMPARE(host.position(), 11);
    QTest::keyClicks(edit, "''");
    QCOMPARE(host.position(), 11);

    // G jumps to line 3 col 0; `` returns to exact col 5 on line 1 and toggles back.
    QTest::keyClicks(edit, "G");
    QCOMPARE(edit->textCursor().blockNumber(), 3);
    QTest::keyClicks(edit, "``");
    QCOMPARE(host.position(), 11);
    QTest::keyClicks(edit, "``");
    QCOMPARE(edit->textCursor().blockNumber(), 3);
    QCOMPARE(edit->textCursor().positionInBlock(), 0);

    // '' jumps to first non-blank of previous jump line (line 1, col 2) and toggles.
    QTest::keyClicks(edit, "''");
    QCOMPARE(edit->textCursor().blockNumber(), 1);
    QCOMPARE(edit->textCursor().positionInBlock(), 2);
    QTest::keyClicks(edit, "''");
    QCOMPARE(edit->textCursor().blockNumber(), 3);

    // Aliases `' (exact) and '` (first non-blank).
    host.setPosition(14); // line 1, col 8 ('a' in "gamma")
    QTest::keyClicks(edit, "gg");
    QCOMPARE(host.position(), 0);
    QTest::keyClicks(edit, "`'");
    QCOMPARE(host.position(), 14);
    QTest::keyClicks(edit, "'`");
    QCOMPARE(host.position(), 0);

    // Edits before the marked line shift the tracked last-jump mark.
    QTest::keyClicks(edit, "iNEW");
    QTest::keyClick(edit, Qt::Key_Return);
    QTest::keyClick(edit, Qt::Key_Escape);
    QTest::keyClicks(edit, "``");
    QCOMPARE(edit->textCursor().blockNumber(), 2);
    QCOMPARE(edit->textCursor().positionInBlock(), 8);

    // Shortening the marked line clamps `` to the last character of that line in Normal mode.
    // Use non-jump motion (`2k`) to leave line 2 so the original mark at col 11 is preserved.
    QTest::keyClicks(edit, "$");    // end of "  beta gamma" (col 11)
    QTest::keyClicks(edit, "gg");   // sets `` to line 2, col 11
    QTest::keyClicks(edit, "2j$x"); // delete 'a' at end of line 2 -> length 11, mark sits at col 11
    QTest::keyClicks(edit, "2k");   // non-jump motion back to line 0
    QTest::keyClicks(edit, "``");
    QCOMPARE(edit->textCursor().blockNumber(), 2);
    QCOMPARE(edit->textCursor().positionInBlock(), 10);

    // A jump that does not move the cursor (e.g. repeated G on last line) preserves ``.
    QTest::keyClicks(edit, "gg"); // line 0, col 0
    QTest::keyClicks(edit, "G");  // line 4, col 0; `` = (0, 0)
    QTest::keyClicks(edit, "G");  // already at (4, 0); must preserve `` = (0, 0)
    QTest::keyClicks(edit, "``");
    QCOMPARE(edit->textCursor().blockNumber(), 0);
    QCOMPARE(edit->textCursor().positionInBlock(), 0);
  }

  // Search (/, ?, n, *), paragraph ({, }), sentence ((, )), and % (bracket + counted) update ``.
  // Cancelled/invalid/unmatched/operator-pending searches and failed marks preserve prior ``.
  {
    ViSearchHost host(QStringLiteral("first. second third.\n\nfoo (bar) foo\nend"));
    QVERIFY(QTest::qWaitForWindowActive(&host.m_host));
    auto edit = host.m_edit;

    // Previous sentence `(` from inside "second" jumps to start of previous sentence (0)
    // and records origin (10), not intermediate punctuation (5).
    host.setPosition(10); // line 0, col 10 ('o' in "second")
    QTest::keyClicks(edit, "(");
    QCOMPARE(host.position(), 0); // 'f' in "first."
    QTest::keyClicks(edit, "``");
    QCOMPARE(host.position(), 10);

    // Forward search `/` updates `` to pre-search origin.
    QVERIFY(host.search(QStringLiteral("/"), QStringLiteral("foo")));
    QVERIFY(host.close());
    QCOMPARE(edit->textCursor().blockNumber(), 2);
    QCOMPARE(edit->textCursor().positionInBlock(), 0);
    QTest::keyClicks(edit, "``");
    QCOMPARE(host.position(), 10);

    // Backward search `?`, repeat `n`, and sole-match wrap preserve/update `` properly.
    QTest::keyClicks(edit, "G");
    QVERIFY(host.search(QStringLiteral("?"), QStringLiteral("bar")));
    QVERIFY(host.close());
    QCOMPARE(edit->textCursor().blockNumber(), 2);
    QCOMPARE(edit->textCursor().positionInBlock(), 5);
    QTest::keyClicks(edit, "``");
    QCOMPARE(edit->textCursor().blockNumber(), 3);
    // `n` jumps back to "bar" on line 2; `` returns to line 3.
    QTest::keyClicks(edit, "n");
    QCOMPARE(edit->textCursor().blockNumber(), 2);
    QCOMPARE(edit->textCursor().positionInBlock(), 5);
    // Searching for sole match "bar" while already on it wraps back to same position; preserves ``.
    QVERIFY(host.search(QStringLiteral("/"), QStringLiteral("bar")));
    QVERIFY(host.close());
    QCOMPARE(edit->textCursor().blockNumber(), 2);
    QCOMPARE(edit->textCursor().positionInBlock(), 5);
    QTest::keyClicks(edit, "``");
    QCOMPARE(edit->textCursor().blockNumber(), 3);

    // Same-line jump via `*`, toggle with ``, and same-line `y''` linewise yank.
    host.setPosition(22); // line 2, col 0 ("foo")
    QTest::keyClicks(edit, "*");
    QCOMPARE(edit->textCursor().blockNumber(), 2);
    QCOMPARE(edit->textCursor().positionInBlock(), 10);
    QTest::keyClicks(edit, "``");
    QCOMPARE(edit->textCursor().blockNumber(), 2);
    QCOMPARE(edit->textCursor().positionInBlock(), 0);
    QTest::keyClicks(edit, "``");
    QCOMPARE(edit->textCursor().blockNumber(), 2);
    QCOMPARE(edit->textCursor().positionInBlock(), 10);
    QTest::keyClicks(edit, "y''");
    QTest::keyClicks(edit, "p");
    QCOMPARE(edit->document()->findBlockByNumber(3).text(), QStringLiteral("foo (bar) foo"));

    // Bracket `%` and counted `%` record jump origin.
    host.setPosition(26); // line 2, col 4 ('(' in "(bar)")
    QTest::keyClicks(edit, "%");
    QCOMPARE(edit->textCursor().blockNumber(), 2);
    QCOMPARE(edit->textCursor().positionInBlock(), 8); // ')'
    QTest::keyClicks(edit, "``");
    QCOMPARE(edit->textCursor().blockNumber(), 2);
    QCOMPARE(edit->textCursor().positionInBlock(), 4);

    host.setPosition(3); // line 0, col 3
    QTest::keyClicks(edit, "100%");
    QCOMPARE(edit->textCursor().blockNumber(), edit->document()->blockCount() - 1);
    QTest::keyClicks(edit, "``");
    QCOMPARE(host.position(), 3);

    // Seed a known mark at (0, 3) by jumping to line 1, then verify non-jumping / failed actions
    // preserve it.
    QTest::keyClicks(edit, "}");
    QCOMPARE(edit->textCursor().blockNumber(), 1);
    // Cancelled search preserves ``.
    QVERIFY(host.search(QStringLiteral("/"), QStringLiteral("foo")));
    QVERIFY(host.close(Qt::Key_Escape));
    // Invalid regex preserves ``.
    QVERIFY(host.search(QStringLiteral("/"), QStringLiteral("[")));
    QVERIFY(host.close());
    // Unmatched search preserves ``.
    QVERIFY(host.search(QStringLiteral("/"), QStringLiteral("zzzzzz")));
    QVERIFY(host.close());
    // Failed mark motion preserves ``.
    QTest::keyClicks(edit, "`z");
    // Operator-pending search preserves ``.
    QTest::keyClicks(edit, "y");
    QVERIFY(host.search(QStringLiteral("/"), QStringLiteral("foo")));
    QVERIFY(host.close());
    QTest::keyClicks(edit, "``");
    QCOMPARE(host.position(), 3);
  }

  // Operator-pending (`d```), Visual mode (`v```, `V''`), and stale jump-list entry safety.
  {
    ViSearchHost host(QStringLiteral("aaaa\nbbbb\ncccc\ndddd"));
    QVERIFY(QTest::qWaitForWindowActive(&host.m_host));
    auto edit = host.m_edit;

    // Visual mode jump updates selection and ``.
    host.setPosition(1); // line 0, col 1
    QTest::keyClicks(edit, "G");
    QCOMPARE(edit->textCursor().blockNumber(), 3);
    QTest::keyClicks(edit, "v``d");
    // Reversed visual selection from (3,0) back to (0,1) inclusive deletes from (0,1) through
    // (3,0).
    QCOMPARE(edit->toPlainText(), QStringLiteral("addd"));

    // Visual-line `V''d` deletes lines from current line through previous jump line.
    edit->setPlainText(QStringLiteral("aaaa\nbbbb\ncccc\ndddd"));
    host.setPosition(6);         // line 1, col 1
    QTest::keyClicks(edit, "G"); // line 3; `` = (1, 1)
    QTest::keyClicks(edit, "V''d");
    QCOMPARE(edit->toPlainText(), QStringLiteral("aaaa"));

    // Operator-pending `d``` deletes charwise from current cursor to previous jump mark.
    edit->setPlainText(QStringLiteral("abcdef"));
    host.setPosition(1); // 'b'
    QVERIFY(host.search(QStringLiteral("/"), QStringLiteral("e")));
    QVERIFY(host.close());
    QCOMPARE(host.position(), 4); // 'e'; `` = (0, 1)
    QTest::keyClicks(edit, "d``");
    QCOMPARE(edit->toPlainText(), QStringLiteral("aef"));

    // Stale jump-list coordinate after deleting lines clamps safely on `<C-o>` and `<C-i>`.
    ViSearchHost staleHost(QStringLiteral("one\ntwo\nthree\nfour"));
    auto staleEdit = staleHost.m_edit;
    staleHost.setPosition(14);           // line 3 ("four")
    QTest::keyClicks(staleEdit, "gg");   // jump list: [(3, 0)]
    QTest::keyClicks(staleEdit, "3jdd"); // non-jump move to line 3 and delete it -> 3 lines (0..2)
    QTest::keyClicks(staleEdit,
                     "2k"); // non-jump move to line 0 so <C-o> must visibly move to line 2
    QCOMPARE(staleEdit->textCursor().blockNumber(), 0);
    QTest::keyClick(staleEdit, Qt::Key_O,
                    Qt::ControlModifier); // navigates to stale (3, 0) -> clamped to line 2
    QCOMPARE(staleEdit->textCursor().blockNumber(), 2);
    QTest::keyClick(staleEdit, Qt::Key_I, Qt::ControlModifier); // navigates forward back to line 0
    QCOMPARE(staleEdit->textCursor().blockNumber(), 0);

    // Unicode surrogate pair: zero-movement jump after grapheme normalization preserves ``.
    ViSearchHost unicodeHost(QStringLiteral("first\n\U0001F600"));
    auto unicodeEdit = unicodeHost.m_edit;
    QTest::keyClicks(unicodeEdit, "G"); // line 1, col 0; `` = (0, 0)
    QCOMPARE(unicodeEdit->textCursor().blockNumber(), 1);
    QCOMPARE(unicodeEdit->textCursor().positionInBlock(), 0);
    QTest::keyClicks(unicodeEdit,
                     "}"); // raw target is col 1 (inside surrogate), normalizes to (1, 0)
    QTest::keyClicks(unicodeEdit, "``");
    QCOMPARE(unicodeEdit->textCursor().blockNumber(), 0);
    QCOMPARE(unicodeEdit->textCursor().positionInBlock(), 0);

    // Zero-width EOL search origin is preserved across `` toggles.
    ViSearchHost eolHost(QStringLiteral("a\nb"));
    QVERIFY(QTest::qWaitForWindowActive(&eolHost.m_host));
    auto eolEdit = eolHost.m_edit;
    QVERIFY(eolHost.search(QStringLiteral("/"), QStringLiteral("$")));
    QVERIFY(eolHost.close());
    QCOMPARE(eolHost.position(), 1); // EOL on line 0; `` = 0
    QTest::keyClicks(eolEdit, "``");
    QCOMPARE(eolHost.position(), 0);
    QTest::keyClicks(eolEdit, "``");
    QCOMPARE(eolHost.position(), 1);
    // Named mark at EOL preserves existing exact restoration behavior.
    QTest::keyClicks(eolEdit, "maG`a");
    QCOMPARE(eolHost.position(), 1);
  }
}

void TestRichTextEditor::testSearchAcrossParagraphs() {
  VRichTextEditor editor;
  editor.setHtml(QStringLiteral("<p><b>alpha</b></p><p>beta</p><p>gamma</p>"));
  auto edit = editor.getTextEdit();
  const auto html = editor.document()->toHtml();
  const int revision = editor.document()->revision();
  const auto regex = edit->findAllText(QStringLiteral("alpha\\nbeta"), FindFlag::RegularExpression);
  QCOMPARE(regex.size(), 1);
  QCOMPARE(regex[0].selectionStart(), 0);
  QCOMPARE(regex[0].selectionEnd(), 10);
  for (const auto &query : {QStringLiteral("alpha\nbeta"), QStringLiteral("alpha\r\nbeta"),
                            QStringLiteral("alpha\rbeta")}) {
    const auto literal = edit->findAllText(query, FindFlag::None);
    QCOMPARE(literal.size(), 1);
    QCOMPARE(literal[0].selectionStart(), 0);
    QCOMPARE(literal[0].selectionEnd(), 10);
  }
  QVERIFY(edit->findAllText(QStringLiteral("alpha\\nbeta"), FindFlag::None).isEmpty());
  QCOMPARE(editor.document()->toHtml(), html);
  QCOMPARE(editor.document()->revision(), revision);

  VTextEdit source;
  const auto nbsp = QStringLiteral("a\u00a0b");
  source.setPlainText(nbsp);
  const auto matches = source.findAllText(nbsp, FindFlag::None);
  QCOMPARE(matches.size(), 1);
  QCOMPARE(matches[0].selectedText(), nbsp);
  QVERIFY(source.findAllText(QStringLiteral("a b"), FindFlag::None).isEmpty());
  source.setPlainText(QStringLiteral("a\u2028b"));
  QCOMPARE(source.findAllText(QStringLiteral("a\nb"), FindFlag::None).size(), 1);
}

void TestRichTextEditor::testSearchRegexOptions() {
  VTextEdit edit;
  edit.setPlainText(QStringLiteral("alpha\nbeta"));
  const auto flags = FindFlag::RegularExpression;
  const auto anchor = edit.findAllText(QStringLiteral("^beta$"), flags);
  QCOMPARE(anchor.size(), 1);
  QCOMPARE(anchor[0].selectionStart(), 6);
  QCOMPARE(anchor[0].selectionEnd(), 10);
  QVERIFY(edit.findAllText(QStringLiteral("alpha.*beta"), flags).isEmpty());
  const auto dotAll = edit.findAllText(QStringLiteral("(?s)alpha.*beta"), flags);
  QCOMPARE(dotAll.size(), 1);
  QCOMPARE(dotAll[0].selectionStart(), 0);
  QCOMPARE(dotAll[0].selectionEnd(), 10);
  QCOMPARE(edit.findAllText(QStringLiteral("ALPHA"), flags).size(), 1);
  QVERIFY(edit.findAllText(QStringLiteral("ALPHA"), flags | FindFlag::CaseSensitive).isEmpty());
  QVERIFY(edit.findAllText(QStringLiteral("(?-i)ALPHA"), flags).isEmpty());
  QVERIFY(edit.findAllText(QStringLiteral("["), flags).isEmpty());
  edit.setPlainText(QStringLiteral("xcaty (cat) _cat_"));
  const auto words = edit.findAllText(QStringLiteral("cat"), flags | FindFlag::WholeWordOnly);
  QCOMPARE(words.size(), 2);
  QCOMPARE(words[0].selectionStart(), 7);
  QCOMPARE(words[1].selectionStart(), 13);
}

void TestRichTextEditor::testSearchRangesAndZeroLengthMatches() {
  VTextEdit edit;
  edit.setPlainText(QStringLiteral("A\nB\nC"));
  const auto flags = FindFlag::RegularExpression;
  QCOMPARE(edit.findAllText(QStringLiteral("A\\nB"), flags, 0, 3).size(), 1);
  QVERIFY(edit.findAllText(QStringLiteral("A\\nB"), flags, 0, 2).isEmpty());
  QList<QRegularExpressionMatch> captures;
  const auto behind =
      edit.findAllText(QStringLiteral("(?<=A\\n)(B)(?=\\nC)"), flags, 2, 3, &captures);
  QCOMPARE(behind.size(), 1);
  QCOMPARE(behind[0].selectionStart(), 2);
  QCOMPARE(behind[0].selectionEnd(), 3);
  QCOMPARE(captures.size(), 1);
  QCOMPARE(captures[0].captured(1), QStringLiteral("B"));
  const auto eof = edit.findAllText(QStringLiteral("\\z"), flags);
  QCOMPARE(eof.size(), 1);
  QVERIFY(!eof[0].isNull());
  QCOMPARE(eof[0].selectionStart(), 5);
  QCOMPARE(eof[0].selectionEnd(), 5);
  QVERIFY(edit.findAllText(QStringLiteral("\\z"), flags, 0, 5).isEmpty());
  QCOMPARE(edit.findAllText(QStringLiteral("C"), flags, 0, 99).size(), 1);
  for (const auto &range : {QPair<int, int>(-1, -1), {6, -1}, {0, -2}, {3, 3}, {3, 2}}) {
    QVERIFY(edit.findAllText(QStringLiteral("."), flags, range.first, range.second, &captures)
                .isEmpty());
    QVERIFY(captures.isEmpty());
  }
  edit.findAllText(QStringLiteral("(.)"), flags, 0, -1, &captures);
  edit.findAllText(QStringLiteral("A"), FindFlag::None, 0, -1, &captures);
  QVERIFY(captures.isEmpty());
  edit.findAllText(QStringLiteral("(.)"), flags, 0, -1, &captures);
  QVERIFY(edit.findAllText(QStringLiteral("["), flags, 0, -1, &captures).isEmpty());
  QVERIFY(captures.isEmpty());
  edit.clear();
  const auto empty = edit.findAllText(QStringLiteral("^"), flags);
  QCOMPARE(empty.size(), 1);
  QVERIFY(!empty[0].isNull());
  QCOMPARE(empty[0].position(), 0);
  QVERIFY(edit.findAllText(QString(), flags).isEmpty());
  edit.setPlainText(QString::fromUtf8("\xf0\x9f\x98\x80x"));
  const auto unicode = edit.findAllText(QStringLiteral("^|."), flags);
  QCOMPARE(unicode.size(), 2);
  QCOMPARE(unicode[0].selectionStart(), 0);
  QCOMPARE(unicode[0].selectionEnd(), 0);
  QCOMPARE(unicode[1].selectionStart(), 2);
  QCOMPARE(unicode[1].selectionEnd(), 3);
}

void TestRichTextEditor::testSearchForwardBackwardWrap() {
  VTextEdit edit;
  edit.setPlainText(QStringLiteral("A\nB\nA\nB"));
  const auto flags = FindFlag::RegularExpression;
  const auto pattern = QStringLiteral("A\\nB");
  const auto matches = edit.findAllText(pattern, flags | FindFlag::FindBackward);
  QCOMPARE(matches.size(), 2);
  QCOMPARE(matches[0].selectionStart(), 0);
  QCOMPARE(matches[1].selectionStart(), 4);
  QCOMPARE(edit.findText(pattern, flags, 1).selectionStart(), 4);
  QCOMPARE(edit.findText(pattern, flags, 7).selectionStart(), 0);
  QCOMPARE(edit.findText(pattern, flags | FindFlag::FindBackward, 4).selectionStart(), 0);
  QCOMPARE(edit.findText(pattern, flags | FindFlag::FindBackward, 0).selectionStart(), 4);
  QVERIFY(edit.findText(pattern, flags, -1).isNull());
  QVERIFY(edit.findText(pattern, flags, 8).isNull());
  const auto eof = edit.findText(QStringLiteral("\\z"), flags | FindFlag::FindBackward, 0);
  QVERIFY(!eof.isNull());
  QCOMPARE(eof.position(), 7);
  QCOMPARE(edit.findText(QStringLiteral("\\z"), flags, 7).position(), 7);
}

void TestRichTextEditor::testFoldKeysFallThroughWithoutFolding() {
  VRichTextEditor editor(configWithMode(InputMode::ViMode));
  editor.setHtml(QString::fromUtf8(c_html));
  auto edit = editor.getTextEdit();

  const auto before = editor.document()->toPlainText();

  // Vi normal mode: zc/zo are fold commands. With no text folding they must be
  // ignored rather than swallowed into an edit.
  QTest::keyClicks(edit, QStringLiteral("zc"));
  QTest::keyClicks(edit, QStringLiteral("zo"));

  QCOMPARE(editor.document()->toPlainText(), before);
  QCOMPARE(editor.getEditorMode(), EditorMode::ViModeNormal);
}

void TestRichTextEditor::testCompletionKeysDoNothing() {
  VRichTextEditor editor(configWithMode(InputMode::ViMode));
  editor.setHtml(QString::fromUtf8(c_html));
  auto edit = editor.getTextEdit();

  // Enter insert mode, then ask for a completion. There is no completer, so
  // nothing may be inserted.
  QTest::keyClick(edit, Qt::Key_I);
  QCOMPARE(editor.getEditorMode(), EditorMode::ViModeInsert);

  const auto before = editor.document()->toPlainText();
  QTest::keyClick(edit, Qt::Key_P, Qt::ControlModifier);
  QTest::keyClick(edit, Qt::Key_N, Qt::ControlModifier);
  QCOMPARE(editor.document()->toPlainText(), before);

  QTest::keyClick(edit, Qt::Key_Escape);
  QCOMPARE(editor.getEditorMode(), EditorMode::ViModeNormal);
}

void TestRichTextEditor::testSetInputModeSwitchesAndIsIdempotent() {
  VRichTextEditor editor;
  QCOMPARE(editor.getInputMode()->mode(), InputMode::NormalMode);

  QSignalSpy modeSpy(&editor, &VRichTextEditor::modeChanged);

  editor.setInputMode(InputMode::VscodeMode);
  QCOMPARE(editor.getInputMode()->mode(), InputMode::VscodeMode);
  QCOMPARE(modeSpy.count(), 1);

  // Idempotent: no mode object is created, no signal.
  editor.setInputMode(InputMode::VscodeMode);
  QCOMPARE(modeSpy.count(), 1);

  modeSpy.clear();
  editor.setInputMode(InputMode::ViMode);
  QCOMPARE(editor.getInputMode()->mode(), InputMode::ViMode);
  // Exactly one host emission per call: entering Vi normal mode is reported by
  // the interface relay before the final host emission, and the relay is
  // suppressed because the mode did not change afterwards.
  QCOMPARE(modeSpy.count(), 1);
  QCOMPARE(editor.getEditorMode(), EditorMode::ViModeNormal);

  modeSpy.clear();
  editor.setInputMode(InputMode::NormalMode);
  QCOMPARE(modeSpy.count(), 1);
}

void TestRichTextEditor::testLineMappingIsIdentity() {
  VRichTextEditor editor(configWithMode(InputMode::ViMode));
  editor.setHtml(QStringLiteral("<p>one</p><p>two</p><p>three</p><p>four</p>"));
  auto edit = editor.getTextEdit();
  auto doc = editor.document();
  QCOMPARE(doc->blockCount(), 4);

  auto cursor = edit->textCursor();
  cursor.movePosition(QTextCursor::Start);
  edit->setTextCursor(cursor);

  // G/gg go through lineToVisibleLine()/visibleLineToLine(); without folding
  // the mapping is the identity, so they must land on the real last/first
  // block.
  QTest::keyClicks(edit, QStringLiteral("G"));
  QCOMPARE(edit->textCursor().blockNumber(), 3);

  QTest::keyClicks(edit, QStringLiteral("gg"));
  QCOMPARE(edit->textCursor().blockNumber(), 0);
}

void TestRichTextEditor::testStatusWidgetEmissionsFollowTheTransitions() {
  VRichTextEditor editor;
  QSignalSpy spy(&editor, &VRichTextEditor::inputModeStatusWidgetChanged);

  // Normal <-> VSCode: neither mode publishes a status widget.
  editor.setInputMode(InputMode::VscodeMode);
  QCOMPARE(spy.count(), 0);
  editor.setInputMode(InputMode::NormalMode);
  QCOMPARE(spy.count(), 0);

  // non-Vi -> Vi: exactly one non-null emission.
  editor.setInputMode(InputMode::ViMode);
  QCOMPARE(spy.count(), 1);
  QVERIFY(!spy.at(0).at(0).value<QSharedPointer<QWidget>>().isNull());
  QVERIFY(!editor.inputModeStatusWidget().isNull());

  // Vi -> non-Vi: exactly one null emission, from the detach.
  spy.clear();
  editor.setInputMode(InputMode::NormalMode);
  QCOMPARE(spy.count(), 1);
  QVERIFY(spy.at(0).at(0).value<QSharedPointer<QWidget>>().isNull());
  QVERIFY(editor.inputModeStatusWidget().isNull());
}

void TestRichTextEditor::testDestructionWithAMountedViStatusWidget() {
  QWidget host;
  auto layout = new QVBoxLayout(&host);

  {
    VRichTextEditor editor(configWithMode(InputMode::ViMode), &host);
    layout->addWidget(&editor);

    auto statusWidget = editor.inputModeStatusWidget();
    QVERIFY(!statusWidget.isNull());
    // Mount it, the way a host status bar does.
    layout->addWidget(statusWidget.data());
    QVERIFY(statusWidget->parent() != nullptr);

    // Switching away must unmount it before the mode object dies.
    editor.setInputMode(InputMode::NormalMode);
    QVERIFY(statusWidget->parent() == nullptr);
  }

  // And a destruction directly in Vi mode.
  {
    auto editor = new VRichTextEditor(configWithMode(InputMode::ViMode), &host);
    layout->addWidget(editor);
    auto statusWidget = editor->inputModeStatusWidget();
    QVERIFY(!statusWidget.isNull());
    layout->addWidget(statusWidget.data());

    delete editor;
    QVERIFY(statusWidget->parent() == nullptr);
  }
}

void TestRichTextEditor::testConstructedInViMode() {
  VRichTextEditor editor(configWithMode(InputMode::ViMode));

  QCOMPARE(editor.getInputMode()->mode(), InputMode::ViMode);
  QCOMPARE(editor.getEditorMode(), EditorMode::ViModeNormal);

  // The status widget is available right away.
  QVERIFY(!editor.inputModeStatusWidget().isNull());

  // The input method is already disabled in Vi normal mode.
  QCOMPARE(editor.getTextEdit()->inputMethodQuery(Qt::ImEnabled).toBool(), false);
}

void TestRichTextEditor::testFocusTransitionsFireOncePerConsumer() {
  QWidget host;
  auto layout = new QVBoxLayout(&host);
  auto other = new QWidget(&host);
  other->setFocusPolicy(Qt::StrongFocus);
  auto editor = new VRichTextEditor(configWithMode(InputMode::ViMode), &host);
  layout->addWidget(other);
  layout->addWidget(editor);

  host.show();
  QVERIFY(QTest::qWaitForWindowExposed(&host));

  QSignalSpy inSpy(editor, &VRichTextEditor::focusIn);
  QSignalSpy outSpy(editor, &VRichTextEditor::focusOut);

  const int flashTime = QGuiApplication::styleHints()->cursorFlashTime();
  other->setFocus();
  QTRY_COMPARE(other->hasFocus(), true);

  editor->setFocus();
  QTRY_COMPARE(inSpy.count(), 1);
  QCOMPARE(outSpy.count(), 0);

  // The steady Vi caret is local to the editor, not an application-wide style override.
  QCOMPARE(QGuiApplication::styleHints()->cursorFlashTime(), flashTime);

  other->setFocus();
  QTRY_COMPARE(outSpy.count(), 1);
  QCOMPARE(inSpy.count(), 1);

  QCOMPARE(QGuiApplication::styleHints()->cursorFlashTime(), flashTime);
}

void TestRichTextEditor::testViSearchDirectionsCountsAndRepeat() {
  for (bool readOnly : {false, true}) {
    const QString source = QStringLiteral("one two one\none");
    ViSearchHost host(source);
    QVERIFY(QTest::qWaitForWindowExposed(&host.m_host));
    host.m_edit->setReadOnly(readOnly);
    const auto html = host.m_edit->toHtml();
    const int revision = host.m_edit->document()->revision();
    QVERIFY(host.search("/", "one"));
    QCOMPARE(host.position(), 8);
    QVERIFY(host.close());
    QCOMPARE(host.position(), 8);
    QTest::keyClicks(host.m_edit, "n");
    QCOMPARE(host.position(), 12);
    QTest::keyClicks(host.m_edit, "n");
    QCOMPARE(host.position(), 0);
    QTest::keyClicks(host.m_edit, "N");
    QCOMPARE(host.position(), 12);
    QVERIFY(host.search("?", "one"));
    QCOMPARE(host.position(), 8);
    QVERIFY(host.close());
    QTest::keyClicks(host.m_edit, "n");
    QCOMPARE(host.position(), 0);
    QTest::keyClicks(host.m_edit, "N");
    QCOMPARE(host.position(), 8);
    host.setPosition(0);
    QVERIFY(host.search("2/", "one"));
    QCOMPARE(host.position(), 12);
    QVERIFY(host.close());
    QVERIFY(host.search("/", ""));
    QVERIFY(host.close());
    QCOMPARE(host.position(), 0);
    QVERIFY(host.search("/", "one"));
    QVERIFY(host.close(Qt::Key_Escape));
    QCOMPARE(host.position(), 0);
    QVERIFY(host.search("/", "one"));
    QVERIFY(host.close());
    QCOMPARE(host.position(), 8);
    QCOMPARE(host.m_edit->toPlainText(), source);
    QCOMPARE(host.m_edit->toHtml(), html);
    QCOMPARE(host.m_edit->document()->revision(), revision);
  }
}

void TestRichTextEditor::testViSearchFeedbackAndWrap() {
  ViSearchHost host(QStringLiteral("one two one two one"));
  QVERIFY(QTest::qWaitForWindowActive(&host.m_host));
  QTRY_VERIFY(host.m_edit->hasFocus());
  auto response = host.m_status->findChild<QLabel *>(
      QStringLiteral("CommandResponseMessage.EmulatedCommandBar.KateVi"));
  auto count =
      host.m_status->findChild<QLabel *>(QStringLiteral("SearchCount.EmulatedCommandBar.KateVi"));
  QVERIFY(response && count);
  QVERIFY(host.search("/", ""));
  QVERIFY(host.close());
  QVERIFY(response->isVisible());
  QCOMPARE(response->text(), QStringLiteral("No previous search pattern"));
  QVERIFY(host.search("/", "one"));
  QTRY_COMPARE(count->text(), QStringLiteral("[2/3]"));
  QVERIFY(count->isVisible());
  QVERIFY(host.close());
  QCOMPARE(host.position(), 8);
  QTest::keyClicks(host.m_edit, "2n");
  QCOMPARE(host.position(), 0);
  QVERIFY(response->isVisible());
  QCOMPARE(response->text(), QStringLiteral("Search wrapped to top"));
  QVERIFY(response->alignment().testFlag(Qt::AlignVCenter));
  QTRY_COMPARE(count->text(), QStringLiteral("[1/3]"));
  QTest::keyClicks(host.m_edit, "N");
  QCOMPARE(host.position(), 16);
  QCOMPARE(response->text(), QStringLiteral("Search wrapped to bottom"));
  QTRY_COMPARE(count->text(), QStringLiteral("[3/3]"));
  QVERIFY(host.search("/", "["));
  QVERIFY(host.close());
  QVERIFY(response->isVisible());
  QCOMPARE(response->text(), QStringLiteral("Invalid regular expression"));
  QVERIFY(host.search("?", "absent"));
  QVERIFY(host.close());
  QVERIFY(response->isVisible());
  QCOMPARE(response->text(), QStringLiteral("Pattern not found"));
  QCOMPARE(host.position(), 16);
  QVERIFY(host.m_edit->hasFocus());
}

void TestRichTextEditor::testViSearchDecorationLifetime_data() {
  QTest::addColumn<bool>("dark");
  QTest::newRow("light") << false;
  QTest::newRow("dark") << true;
}

void TestRichTextEditor::testViSearchDecorationLifetime() {
  ViSearchHost host(QStringLiteral("word word word\nmore word"));
  host.m_host.resize(800, 360);
  QVERIFY(QTest::qWaitForWindowExposed(&host.m_host));
  auto *edit = host.m_edit;
  QFETCH(bool, dark);
  auto palette = edit->palette();
  palette.setColor(QPalette::Base, dark ? Qt::black : Qt::white);
  palette.setColor(QPalette::Text, dark ? Qt::white : Qt::black);
  palette.setColor(QPalette::Highlight, dark ? Qt::yellow : Qt::darkBlue);
  edit->setPalette(palette);
  const auto before = edit->toHtml();
  const int undoSteps = edit->document()->availableUndoSteps();
  auto count =
      host.m_status->findChild<QLabel *>(QStringLiteral("SearchCount.EmulatedCommandBar.KateVi"));
  QVERIFY(count);
  const auto baseline = characterPixels(edit, 7);
  const auto secondaryBaseline = characterPixels(edit, 12);
  QVERIFY(!baseline.isNull());
  QVERIFY(host.search("/", "word"));
  const auto primary = characterPixels(edit, 7);
  QVERIFY(primary != baseline);
  QVERIFY(!edit->hasSelection());
  QTRY_COMPARE(count->text(), QStringLiteral("[2/4]"));
  QVERIFY(characterPixels(edit, 12) != secondaryBaseline);
  QVERIFY(host.close());
  QCOMPARE(characterPixels(edit, 7), primary);
  QTest::keyClicks(edit, "n");
  QCOMPARE(host.position(), 10);
  QTRY_COMPARE(count->text(), QStringLiteral("[3/4]"));
  const auto secondary = characterPixels(edit, 7);
  QVERIFY(secondary != primary && secondary != baseline);
  QVERIFY(host.search("/", "more"));
  QVERIFY(host.close(Qt::Key_Escape));
  QCOMPARE(characterPixels(edit, 7), secondary);
  for (const auto *command : {"noh", "nohlsearch"}) {
    QVERIFY(host.search(":", command));
    QVERIFY(host.close());
    QCOMPARE(characterPixels(edit, 7), baseline);
    QTest::keyClicks(edit, "n");
    QTRY_VERIFY(characterPixels(edit, 7) != baseline);
  }
  QVERIFY(host.search("/", QStringLiteral("(?=word)")));
  QTRY_COMPARE(count->text(), QStringLiteral("[2/4]"));
  const auto zero = characterPixels(edit, 10);
  QVERIFY(host.close());
  QVERIFY(host.search(":", "noh"));
  QVERIFY(host.close());
  QVERIFY(characterPixels(edit, 10) != zero);
  QVERIFY(host.search("/", QStringLiteral("word\\nmore")));
  QCOMPARE(host.position(), 10);
  QVERIFY(characterPixels(edit, 12) != secondaryBaseline);
  const auto secondLine = characterPixels(edit, 16);
  QVERIFY(host.close());
  QVERIFY(host.search(":", "noh"));
  QVERIFY(host.close());
  QVERIFY(characterPixels(edit, 16) != secondLine);
  QVERIFY(!edit->hasSelection());
  QCOMPARE(edit->toHtml(), before);
  QCOMPARE(edit->document()->availableUndoSteps(), undoSteps);
}

void TestRichTextEditor::testViSearchClippedDecorations() {
  VTextEdit edit;
  edit.setReadOnly(true);
  edit.setLineWrapMode(QTextEdit::NoWrap);
  edit.resize(420, 150);
  edit.setPlainText(QStringLiteral("abc \u05d0\u05d1\u05d2 xyz\n") +
                    QStringLiteral("ab ").repeated(512));
  edit.show();
  QVERIFY(QTest::qWaitForWindowExposed(&edit));

  // Select an interior RTL glyph between two left-to-right runs. Its visual
  // left edge is at the following source offset.
  const auto before = characterPixels(&edit, 6);
  const auto untouched = characterPixels(&edit, 1);
  edit.setViSearchMatches({4, 7}, {});
  QVERIFY(characterPixels(&edit, 6) != before);
  QCOMPARE(characterPixels(&edit, 1), untouched);

  edit.setViSearchMatches({-1, -1}, {});
  auto scroll = edit.horizontalScrollBar();
  QVERIFY(scroll->maximum() > 0);
  scroll->setValue(scroll->maximum());
  const int start = edit.document()->lastBlock().position();
  const int end = edit.document()->characterCount() - 1;
  const auto tail = characterPixels(&edit, end - 3);
  QVERIFY(!tail.isNull());
  QList<QPair<int, int>> matches;
  for (int pos = start; pos < end; pos += 3) {
    matches.append({pos, pos + 2});
  }
  edit.setViSearchMatches(matches.first(), matches);
  QVERIFY(characterPixels(&edit, end - 3) != tail);
  edit.setViSearchMatches({-1, -1}, {});
  QCOMPARE(characterPixels(&edit, end - 3), tail);
}

void TestRichTextEditor::testViSearchSupersededCounts() {
  ViSearchHost host(QStringLiteral("x ") + QStringLiteral("aaa\n").repeated(4096) +
                    QStringLiteral("end"));
  QVERIFY(QTest::qWaitForWindowExposed(&host.m_host));
  auto count =
      host.m_status->findChild<QLabel *>(QStringLiteral("SearchCount.EmulatedCommandBar.KateVi"));
  QVERIFY(count);
  QVERIFY(host.search("/", "a"));
  QCOMPARE(host.position(), 2);
  QTRY_COMPARE(count->text(), QStringLiteral("[1/12288]"));
  auto prompt = qobject_cast<QLineEdit *>(QApplication::focusWidget());
  QVERIFY(prompt);
  prompt->selectAll();
  QTest::keyClicks(prompt, "end");
  QCOMPARE(host.position(), host.m_edit->document()->characterCount() - 4);
  QTRY_COMPARE(count->text(), QStringLiteral("[1/1]"));
  QVERIFY(host.close());
  QTextCursor cursor(host.m_edit->document());
  cursor.movePosition(QTextCursor::End);
  cursor.insertText(QStringLiteral(" end"));
  QTRY_COMPARE(count->text(), QStringLiteral("[1/2]"));
  QTest::keyClicks(host.m_edit, "n");
  QCOMPARE(host.position(), host.m_edit->document()->characterCount() - 4);
  QTRY_COMPARE(count->text(), QStringLiteral("[2/2]"));
}

void TestRichTextEditor::testViSearchRestoresViewport() {
  const auto source =
      QStringLiteral("first\n") + QStringLiteral("line\n").repeated(120) + QStringLiteral("target");
  ViSearchHost host(source);
  host.m_host.resize(650, 240);
  QVERIFY(QTest::qWaitForWindowExposed(&host.m_host));
  auto *scroll = host.m_edit->verticalScrollBar();
  QVERIFY(scroll->maximum() > 0);
  host.setPosition(6 * 5);
  scroll->setValue(10);
  const int top = scroll->value();
  const int position = host.position();
  QVERIFY(host.search("d/", "target"));
  QVERIFY(scroll->value() > top);
  QVERIFY(host.close(Qt::Key_Escape));
  QCOMPARE(host.position(), position);
  QCOMPARE(scroll->value(), top);
  QCOMPARE(host.m_edit->toPlainText(), source);
}

void TestRichTextEditor::testViSearchCaseEscapes() {
  ViSearchHost host(QStringLiteral("x Foo foo \\c \\C"));
  QVERIFY(QTest::qWaitForWindowExposed(&host.m_host));
  QVERIFY(host.search("/", QStringLiteral("foo\\C")));
  QCOMPARE(host.position(), 6);
  QVERIFY(host.close());
  host.setPosition(0);
  QVERIFY(host.search("/", QStringLiteral("\\CFoo\\c")));
  QCOMPARE(host.position(), 2);
  QVERIFY(host.close());
  QTest::keyClicks(host.m_edit, "n");
  QCOMPARE(host.position(), 6);
  QVERIFY(host.search("/", QStringLiteral("\\\\C")));
  QCOMPARE(host.position(), 13);
  QVERIFY(host.close());
  host.setPosition(0);
  QVERIFY(host.search("/", QStringLiteral("\\\\c")));
  QCOMPARE(host.position(), 10);
  QVERIFY(host.close());
}

void TestRichTextEditor::testViSearchCountedZeroWidthWrap() {
  const auto source = QStringLiteral("aab\na");
  ViSearchHost host(source);
  QVERIFY(QTest::qWaitForWindowExposed(&host.m_host));
  // Starts are 0, 1, 4, 5 (EOF). The non-empty retry at each 'a' must not count twice.
  const auto pattern = QStringLiteral("(?=a)|a|\\z");
  const struct {
    int origin;
    const char *keys;
    int target;
  } cases[] = {{4, "2?", 0}, {1, "2?", 5},      {1, "3/", 0},
               {1, "4/", 1}, {2, "999999?", 5}, {2, "999999/", 0}};
  for (const auto &test : cases) {
    host.setPosition(test.origin);
    QVERIFY(host.search(test.keys, pattern));
    QCOMPARE(host.position(), test.target);
    QVERIFY(host.close());
    QCOMPARE(host.position(), test.target);
  }
  QCOMPARE(host.m_edit->toPlainText(), source);
}

void TestRichTextEditor::testViSearchFullSubjectOnDenseMatches() {
  const auto source = QStringLiteral("aaaaa\n").repeated(512);
  ViSearchHost host(source);
  QVERIFY(QTest::qWaitForWindowExposed(&host.m_host));
  // Each line has two non-overlapping matches at columns 0 and 2. Restarting the
  // regex just past the origin would introduce a spurious match at column 1.
  const auto pattern = QStringLiteral("aa(?=a)");
  QVERIFY(host.search("/", pattern));
  QCOMPARE(host.position(), 2);
  QVERIFY(host.close());
  host.setPosition(3); // The nearest backward match ends past the origin.
  QVERIFY(host.search("2?", pattern));
  QCOMPARE(host.position(), 0);
  QVERIFY(host.close());
  QTest::keyClicks(host.m_edit, "2n");
  QCOMPARE(host.position(), source.size() - 6);
  QTest::keyClicks(host.m_edit, "3N");
  QCOMPARE(host.position(), 2);
  QCOMPARE(host.m_edit->toPlainText(), source);
}

void TestRichTextEditor::testViSearchCancelAndInvalidPattern() {
  ViSearchHost host(QStringLiteral("one two one\none"));
  QVERIFY(QTest::qWaitForWindowExposed(&host.m_host));
  QVERIFY(host.search("/", "one"));
  QVERIFY(host.close());
  QCOMPARE(host.position(), 8);
  QVERIFY(host.search("/", "two"));
  QCOMPARE(host.position(), 4);
  QVERIFY(host.close(Qt::Key_Escape));
  QCOMPARE(host.position(), 8);
  QTest::keyClicks(host.m_edit, "n");
  QCOMPARE(host.position(), 12);
  for (int key : {Qt::Key_C, Qt::Key_BracketLeft}) {
    QVERIFY(host.search("/", "two"));
    QCOMPARE(host.position(), 4);
    QVERIFY(host.close(key, Qt::ControlModifier));
    QCOMPARE(host.position(), 12);
  }
  QVERIFY(host.search("/", ""));
  QVERIFY(host.close(Qt::Key_Backspace));
  QCOMPARE(host.position(), 12);
  QTest::keyClicks(host.m_edit, "n");
  QCOMPARE(host.position(), 0);

  const auto original = host.m_edit->toPlainText();
  for (const auto &pattern : {QStringLiteral("["), QStringLiteral("absent")}) {
    host.setPosition(0);
    QVERIFY(host.search("d/", pattern));
    auto feedback = host.m_status->findChild<QLabel *>(
        QStringLiteral("CommandResponseMessage.EmulatedCommandBar.KateVi"));
    QVERIFY(feedback && feedback->isVisible());
    QVERIFY(host.close());
    QCOMPARE(host.position(), 0);
    QCOMPARE(host.m_edit->toPlainText(), original);
    QTest::keyClicks(host.m_edit, "n");
    QCOMPARE(host.position(), pattern == QStringLiteral("[") ? 8 : 0);
    host.setPosition(0);
    QTest::keyClicks(host.m_edit, "x");
    QCOMPARE(host.m_edit->toPlainText(), original.mid(1));
    QTest::keyClicks(host.m_edit, "u");
    QCOMPARE(host.m_edit->toPlainText(), original);
  }

  ViSearchHost fresh(QStringLiteral("a/b"));
  QVERIFY(QTest::qWaitForWindowExposed(&fresh.m_host));
  QVERIFY(fresh.search("/", ""));
  QVERIFY(fresh.close());
  QCOMPARE(fresh.position(), 0);
  QCOMPARE(fresh.m_edit->getInputMode()->editorMode(), EditorMode::ViModeNormal);
  QTest::keyClicks(fresh.m_edit, "f/");
  QCOMPARE(fresh.position(), 1);
  QVERIFY(fresh.m_edit->hasFocus());
  QTest::keyClicks(fresh.m_edit, "r?");
  QCOMPARE(fresh.m_edit->toPlainText(), QStringLiteral("a?b"));
  QVERIFY(fresh.m_edit->hasFocus());
  QTest::keyClicks(fresh.m_edit, "i/?");
  QCOMPARE(fresh.m_edit->toPlainText(), QStringLiteral("a/??b"));
  QCOMPARE(fresh.m_edit->getInputMode()->editorMode(), EditorMode::ViModeInsert);
}

void TestRichTextEditor::testViSearchRegexBoundaries() {
  ViSearchHost host(QStringLiteral("alpha ALPHA Alpha"));
  QVERIFY(QTest::qWaitForWindowExposed(&host.m_host));
  QVERIFY(host.search("/", "alpha"));
  QCOMPARE(host.position(), 6);
  QVERIFY(host.close());
  host.setPosition(0);
  QVERIFY(host.search("/", "Alpha"));
  QCOMPARE(host.position(), 12);
  QVERIFY(host.close());

  host.m_edit->setPlainText(QStringLiteral("xx\nalpha\nbeta\nalpha\nbeta"));
  host.setPosition(10); // line 2, column 1, inside the multiline match.
  QVERIFY(host.search("?", QStringLiteral("alpha\\nbeta")));
  QCOMPARE(host.m_edit->textCursor().blockNumber(), 1);
  QCOMPARE(host.m_edit->textCursor().positionInBlock(), 0);
  QVERIFY(host.close());

  const QString anchors = QStringLiteral("a\nb\n");
  host.m_edit->setPlainText(anchors);
  const int revision = host.m_edit->document()->revision();
  QVERIFY(host.search("/", "^"));
  QCOMPARE(host.position(), 2);
  QVERIFY(host.close());
  // Qt/PCRE excludes the terminal-newline EOF from ^; \z names that boundary explicitly.
  QTest::keyClicks(host.m_edit, "n");
  QCOMPARE(host.position(), 0);
  QTest::keyClicks(host.m_edit, "N");
  QCOMPARE(host.position(), 2);
  host.setPosition(0);
  QVERIFY(host.search("/", QStringLiteral("^|\\z")));
  QCOMPARE(host.position(), 2);
  QVERIFY(host.close());
  QTest::keyClicks(host.m_edit, "n");
  QCOMPARE(host.position(), 4);
  QTest::keyClicks(host.m_edit, "N");
  QCOMPARE(host.position(), 2);
  QTest::keyClicks(host.m_edit, "1000000n");
  QCOMPARE(host.position(), 4);
  QCOMPARE(host.m_edit->toPlainText(), anchors);
  QCOMPARE(host.m_edit->document()->revision(), revision);

  host.m_edit->setPlainText(QStringLiteral("a\nb"));
  QVERIFY(host.search("/", "$"));
  QCOMPARE(host.position(), 1);
  QVERIFY(host.close());
  QCOMPARE(host.position(), 1);
  QTest::keyClicks(host.m_edit, "n");
  QCOMPARE(host.position(), 3);
  host.setPosition(0);
  QVERIFY(host.search("/", QStringLiteral("\\z")));
  QCOMPARE(host.position(), host.m_edit->document()->characterCount() - 1);
  QVERIFY(host.close());

  host.m_edit->setPlainText(QString());
  const int emptyRevision = host.m_edit->document()->revision();
  QVERIFY(host.search("/", "^"));
  QVERIFY(host.close());
  QCOMPARE(host.position(), 0);
  QCOMPARE(host.m_edit->toPlainText(), QString());
  QCOMPARE(host.m_edit->document()->revision(), emptyRevision);

  const QString unicode = QStringLiteral("x\U0001F600needle");
  host.m_edit->setPlainText(unicode);
  QVERIFY(host.search("/", "needle"));
  QCOMPARE(host.m_edit->textCursor().positionInBlock(), 3);
  QVERIFY(host.close());
  QCOMPARE(host.m_edit->toPlainText(), unicode);
}

void TestRichTextEditor::testViSearchComposesWithOperatorsAndVisualMode() {
  const QString source = QStringLiteral("zero one two one");
  ViSearchHost host(source);
  QVERIFY(QTest::qWaitForWindowExposed(&host.m_host));
  QVERIFY(host.search("d/", "one"));
  QCOMPARE(host.m_edit->toPlainText(), source); // Preview never edits.
  QVERIFY(host.close());
  QCOMPARE(host.m_edit->toPlainText(), QStringLiteral("one two one"));
  QTest::keyClicks(host.m_edit, ".");
  QCOMPARE(host.m_edit->toPlainText(), QStringLiteral("one"));
  QTest::keyClicks(host.m_edit, "u");
  QCOMPARE(host.m_edit->toPlainText(), QStringLiteral("one two one"));
  QTest::keyClicks(host.m_edit, "u");
  QCOMPARE(host.m_edit->toPlainText(), source);

  for (bool cancel : {true, false}) {
    host.setPosition(0);
    QVERIFY(host.search("d/", cancel ? QStringLiteral("one") : QStringLiteral("absent")));
    QVERIFY(host.close(cancel ? Qt::Key_Escape : Qt::Key_Return));
    QCOMPARE(host.m_edit->toPlainText(), source);
    QCOMPARE(host.position(), 0);
    QTest::keyClicks(host.m_edit, "x");
    QCOMPARE(host.m_edit->toPlainText(), source.mid(1));
    QTest::keyClicks(host.m_edit, "u");
    QCOMPARE(host.m_edit->toPlainText(), source);
  }

  host.m_edit->setPlainText(QStringLiteral("one two one tail"));
  host.setPosition(8);
  QVERIFY(host.search("c?", "one"));
  QVERIFY(host.close());
  QCOMPARE(host.m_edit->toPlainText(), QStringLiteral("one tail"));
  QCOMPARE(host.position(), 0);
  QCOMPARE(host.m_edit->getInputMode()->editorMode(), EditorMode::ViModeInsert);
  QTest::keyClicks(host.m_edit, "X");
  QCOMPARE(host.m_edit->toPlainText(), QStringLiteral("Xone tail"));
  QTest::keyClick(host.m_edit, Qt::Key_Escape);

  host.m_edit->setPlainText(source);
  for (bool reversed : {false, true}) {
    host.setPosition(reversed ? 12 : 1);
    QTest::keyClicks(host.m_edit, reversed ? "vhh" : "vl");
    const auto selection = host.m_edit->getSelection();
    const int position = host.position();
    QVERIFY(selection.end() > selection.start());
    QVERIFY(host.search(reversed ? "?" : "/", "one"));
    QVERIFY(host.position() != position);
    QVERIFY(host.close(Qt::Key_Escape));
    QCOMPARE(host.position(), position);
    QCOMPARE(host.m_edit->getSelection().start(), selection.start());
    QCOMPARE(host.m_edit->getSelection().end(), selection.end());
    QCOMPARE(host.m_edit->getInputMode()->editorMode(), EditorMode::ViModeVisual);
    QVERIFY(host.search(reversed ? "?" : "/", "one"));
    QVERIFY(host.close());
    QCOMPARE(host.position(), 5);
    QCOMPARE(host.m_edit->getSelection().start(), reversed ? 5 : selection.start());
    QCOMPARE(host.m_edit->getSelection().end(), reversed ? selection.end() : 6);
    QCOMPARE(host.m_edit->getInputMode()->editorMode(), EditorMode::ViModeVisual);
    QCOMPARE(host.m_edit->toPlainText(), source);
    QTest::keyClick(host.m_edit, Qt::Key_Escape);
  }
}

void TestRichTextEditor::testViSearchRevealsFoldedSource() {
  for (bool interior : {false, true}) {
    QWidget host;
    auto layout = new QVBoxLayout(&host);
    auto config = QSharedPointer<TextEditorConfig>::create();
    config->m_inputMode = InputMode::ViMode;
    auto markdownConfig = QSharedPointer<MarkdownEditorConfig>::create(config);
    auto parameters = QSharedPointer<TextEditorParameters>::create();
    parameters->m_spellCheckEnabled = false;
    auto editor = new VMarkdownEditor(markdownConfig, parameters, &host);
    layout->addWidget(editor);
    auto status = editor->statusWidget();
    layout->addWidget(status.data());
    status->show();
    struct Unmount {
      QWidget *m_widget;
      ~Unmount() { m_widget->setParent(nullptr); }
    } unmount{status.data()};
    // Header-preserving folding keeps only the opening heading block visible, so
    // block 4 ("needle") is hidden in both fixtures; the second adds a trailing
    // block inside ## Inner so it is strictly interior to both folds.
    const QString source =
        interior
            ? QStringLiteral("# Outer\nanchor\n## Inner\nhidden\nneedle\nboundary\n# End\nneedle")
            : QStringLiteral("# Outer\nanchor\n## Inner\nhidden\nneedle\n# End\nneedle");
    editor->setText(source);
    auto edit = editor->getTextEdit();
    host.resize(800, 600);
    host.show();
    host.activateWindow();
    edit->setFocus();
    QVERIFY(QTest::qWaitForWindowExposed(&host));
    QTextCursor cursor(edit->document()->findBlockByNumber(2));
    edit->setTextCursor(cursor);
    // foldAtCursor() also returns true before parsing has produced any ranges.
    QVERIFY(QTest::qWaitFor(
        [editor, edit]() {
          editor->foldAtCursor();
          return !edit->document()->findBlockByNumber(3).isVisible();
        },
        5000));
    cursor.setPosition(0);
    edit->setTextCursor(cursor);
    QVERIFY(editor->foldAtCursor());
    QVERIFY(edit->document()->findBlockByNumber(0).isVisible());
    QVERIFY(!edit->document()->findBlockByNumber(4).isVisible());
    QTest::keyClicks(edit, "/");
    auto prompt = qobject_cast<QLineEdit *>(QApplication::focusWidget());
    QVERIFY(prompt && prompt->isVisible());
    QCOMPARE(prompt->objectName(), QStringLiteral("CommandText.EmulatedCommandBar.KateVi"));
    QTest::keyClicks(prompt, "needle");
    QCOMPARE(edit->textCursor().blockNumber(), 4);
    QCOMPARE(edit->textCursor().positionInBlock(), 0);
    QVERIFY(edit->document()->findBlockByNumber(4).isVisible());
    if (interior) {
      QVERIFY(edit->document()->findBlockByNumber(3).isVisible());
    }
    QTest::keyClick(prompt, Qt::Key_Return);
    QVERIFY(edit->hasFocus());
    QCOMPARE(edit->textCursor().blockNumber(), 4);
    QTest::keyClicks(edit, "n");
    QCOMPARE(edit->textCursor().blockNumber(), interior ? 7 : 6);
    QCOMPARE(edit->textCursor().positionInBlock(), 0);
    QCOMPARE(editor->getText(), source);
  }
}

void TestRichTextEditor::testFocusThroughTheViCommandBar() {
  QWidget host;
  auto layout = new QVBoxLayout(&host);
  auto other = new QWidget(&host);
  other->setFocusPolicy(Qt::StrongFocus);
  layout->addWidget(other);
  auto editor = new VRichTextEditor(configWithMode(InputMode::ViMode), &host);
  layout->addWidget(editor);

  auto statusWidget = editor->inputModeStatusWidget();
  QVERIFY(!statusWidget.isNull());
  layout->addWidget(statusWidget.data());
  statusWidget->show();
  const auto detach = qScopeGuard([&]() { statusWidget->setParent(nullptr); });

  host.show();
  QVERIFY(QTest::qWaitForWindowExposed(&host));

  other->setFocus();
  QTRY_COMPARE(other->hasFocus(), true);

  QSignalSpy inSpy(editor, &VRichTextEditor::focusIn);
  QSignalSpy outSpy(editor, &VRichTextEditor::focusOut);

  auto edit = editor->getTextEdit();
  edit->setFocus();
  QTRY_COMPARE(inSpy.count(), 1);

  // Open the Vi command bar; the editor loses the focus to it.
  QTest::keyClicks(edit, QStringLiteral(":"));
  QTRY_COMPARE(outSpy.count(), 1);
  QCOMPARE(inSpy.count(), 1);
  auto *prompt =
      statusWidget->findChild<QLineEdit *>(QStringLiteral("CommandText.EmulatedCommandBar.KateVi"));
  QVERIFY(prompt && prompt->isVisible() && prompt->hasFocus());

  // Leaving the command bar hands the focus back to the editor.
  QTest::keyClick(QApplication::focusWidget(), Qt::Key_Escape);
  QTRY_COMPARE(inSpy.count(), 2);
  QCOMPARE(outSpy.count(), 1);
  QVERIFY(edit->hasFocus());
}

void TestRichTextEditor::testViMotionsKeepFormatting() {
  VRichTextEditor editor(configWithMode(InputMode::ViMode));
  editor.setHtml(QString::fromUtf8(c_html));
  auto edit = editor.getTextEdit();
  auto doc = editor.document();

  auto cursor = edit->textCursor();
  cursor.movePosition(QTextCursor::Start);
  edit->setTextCursor(cursor);

  const auto firstBlock = doc->firstBlock().text();
  const int boldIndex = firstBlock.indexOf(QStringLiteral("bold"));
  QVERIFY(boldIndex > 0);
  const int boldPosition = doc->firstBlock().position() + boldIndex + 1;
  QVERIFY(isBoldAt(doc, boldPosition));

  // Delete the very first (unformatted) character.
  QTest::keyClick(edit, Qt::Key_X);
  QCOMPARE(doc->firstBlock().text(), firstBlock.mid(1));

  // The bold run is untouched.
  QVERIFY(isBoldAt(doc, boldPosition - 1));

  // A motion down and back must not modify anything.
  const auto snapshot = doc->toPlainText();
  QTest::keyClicks(edit, QStringLiteral("jk"));
  QTest::keyClicks(edit, QStringLiteral("lh"));
  QCOMPARE(doc->toPlainText(), snapshot);
  QVERIFY(isBoldAt(doc, boldPosition - 1));
}

void TestRichTextEditor::testViEditCommandsKeepFormatting() {
  VRichTextEditor editor(configWithMode(InputMode::ViMode));
  editor.setHtml(QStringLiteral("<p>head</p><p>plain <b>bold</b> tail</p>"
                                "<ul><li>alpha</li><li>beta</li></ul>"));
  auto edit = editor.getTextEdit();
  auto doc = editor.document();

  auto cursor = edit->textCursor();
  cursor.movePosition(QTextCursor::Start);
  edit->setTextCursor(cursor);

  const int blockCount = doc->blockCount();
  const auto formattedLine = doc->findBlockByNumber(1).text();

  // dd on the first line leaves the formatted line untouched.
  QTest::keyClicks(edit, QStringLiteral("dd"));
  QCOMPARE(doc->blockCount(), blockCount - 1);
  QCOMPARE(doc->firstBlock().text(), formattedLine);
  const int boldIndex = formattedLine.indexOf(QStringLiteral("bold"));
  QVERIFY(boldIndex > 0);
  QVERIFY(isBoldAt(doc, doc->firstBlock().position() + boldIndex + 1));

  // yy/p duplicate a line. The put is plain text by design (D5), but the
  // source line keeps its formatting.
  QTest::keyClicks(edit, QStringLiteral("yy"));
  QTest::keyClicks(edit, QStringLiteral("p"));
  QCOMPARE(doc->blockCount(), blockCount);
  QCOMPARE(doc->firstBlock().text(), formattedLine);
  QVERIFY(isBoldAt(doc, doc->firstBlock().position() + boldIndex + 1));

  // The put line carries the same characters but none of the formatting: the
  // Vi register is a QString. This pins the accepted D5 limitation.
  const auto pastedBlock = doc->findBlockByNumber(1);
  QCOMPARE(pastedBlock.text(), formattedLine);
  QVERIFY(!isBoldAt(doc, pastedBlock.position() + boldIndex + 1));

  // A appends at the end of the line, Esc returns to normal mode.
  auto cursorAtFirst = edit->textCursor();
  cursorAtFirst.setPosition(doc->firstBlock().position());
  edit->setTextCursor(cursorAtFirst);
  QTest::keyClicks(edit, QStringLiteral("A"));
  QCOMPARE(editor.getEditorMode(), EditorMode::ViModeInsert);
  QTest::keyClicks(edit, QStringLiteral("!"));
  QTest::keyClick(edit, Qt::Key_Escape);
  QCOMPARE(editor.getEditorMode(), EditorMode::ViModeNormal);
  QCOMPARE(doc->firstBlock().text(), formattedLine + QLatin1Char('!'));
  QVERIFY(isBoldAt(doc, doc->firstBlock().position() + boldIndex + 1));
}

void TestRichTextEditor::testOpenLineAtHeading_data() {
  QTest::addColumn<bool>("vi");
  QTest::addColumn<bool>("above");
  QTest::addColumn<bool>("keypad");
  QTest::newRow("vi-o") << true << false << false;
  QTest::newRow("vi-O") << true << true << false;
  QTest::newRow("vscode-below") << false << false << false;
  QTest::newRow("vscode-above") << false << true << false;
  QTest::newRow("vscode-keypad-below") << false << false << true;
  QTest::newRow("vscode-keypad-above") << false << true << true;
}

void TestRichTextEditor::testOpenLineAtHeading() {
  QFETCH(bool, vi);
  QFETCH(bool, above);
  QFETCH(bool, keypad);
  VRichTextEditor editor(configWithMode(vi ? InputMode::ViMode : InputMode::VscodeMode));
  editor.setHtml(QStringLiteral("<h2>Title</h2><p>Following</p>"));
  auto *edit = editor.getTextEdit();
  auto *doc = editor.document();
  QTextCursor cursor(doc);
  cursor.setPosition(2);
  edit->setTextCursor(cursor);

  if (vi) {
    QTest::keyClicks(edit, above ? QStringLiteral("O") : QStringLiteral("o"));
    QCOMPARE(editor.getEditorMode(), EditorMode::ViModeInsert);
  } else {
    Qt::KeyboardModifiers modifiers = Qt::ControlModifier;
    modifiers.setFlag(Qt::ShiftModifier, above);
    modifiers.setFlag(Qt::KeypadModifier, keypad);
    QTest::keyClick(edit, keypad ? Qt::Key_Enter : Qt::Key_Return, modifiers);
  }
  QCOMPARE(edit->textCursor().blockNumber(), above ? 0 : 1);
  QCOMPARE(editor.formatState().m_headingLevel, 0);
  QVERIFY(!editor.formatState().m_bold);
  QTest::keyClicks(edit, QStringLiteral("Body"));
  QCOMPARE(doc->toPlainText(), above ? QStringLiteral("Body\nTitle\nFollowing")
                                     : QStringLiteral("Title\nBody\nFollowing"));
  const auto heading = doc->findBlockByNumber(above ? 1 : 0);
  QCOMPARE(heading.blockFormat().headingLevel(), 2);
  QVERIFY(isBoldAt(doc, heading.position() + 1));
  QCOMPARE(edit->currentCharFormat().fontWeight(), QFont::Normal);
  QCOMPARE(edit->currentCharFormat().intProperty(QTextFormat::FontSizeAdjustment), 0);
  if (vi) {
    QTest::keyClick(edit, Qt::Key_Escape);
  }
}

void TestRichTextEditor::testOpenAboveEmptyHeading_data() {
  QTest::addColumn<bool>("first");
  QTest::newRow("first-block") << true;
  QTest::newRow("after-paragraph") << false;
}

void TestRichTextEditor::testOpenAboveEmptyHeading() {
  QFETCH(bool, first);
  VRichTextEditor editor(configWithMode(InputMode::VscodeMode));
  auto *edit = editor.getTextEdit();
  auto *doc = editor.document();
  if (!first) {
    edit->setPlainText(QStringLiteral("Intro\n"));
    edit->moveCursor(QTextCursor::End);
  }
  const int index = edit->textCursor().blockNumber();
  editor.setHeadingLevel(3);
  QTest::keyClick(edit, Qt::Key_Return, Qt::ControlModifier | Qt::ShiftModifier);
  QCOMPARE(doc->blockCount(), index + 2);
  QCOMPARE(doc->findBlockByNumber(index).blockFormat().headingLevel(), 0);
  QCOMPARE(doc->findBlockByNumber(index).charFormat().fontWeight(), QFont::Normal);
  QCOMPARE(doc->lastBlock().blockFormat().headingLevel(), 3);
  QCOMPARE(doc->lastBlock().charFormat().fontWeight(), QFont::Bold);
  edit->undo();
  QCOMPARE(doc->blockCount(), index + 1);
  QCOMPARE(editor.formatState().m_headingLevel, 3);
  QVERIFY(editor.formatState().m_bold);
  edit->redo();
  QCOMPARE(doc->findBlockByNumber(index).blockFormat().headingLevel(), 0);
  QCOMPARE(doc->findBlockByNumber(index).charFormat().fontWeight(), QFont::Normal);
  QCOMPARE(doc->lastBlock().blockFormat().headingLevel(), 3);
  QCOMPARE(doc->lastBlock().charFormat().fontWeight(), QFont::Bold);
  edit->undo();
  QTest::keyClicks(edit, QStringLiteral("Title"));
  QCOMPARE(doc->toPlainText(), first ? QStringLiteral("Title") : QStringLiteral("Intro\nTitle"));
  QCOMPARE(edit->currentCharFormat().fontWeight(), QFont::Bold);
  QCOMPARE(edit->currentCharFormat().intProperty(QTextFormat::FontSizeAdjustment), 1);
}

void TestRichTextEditor::testMimeDataOfOverriddenSelectionHasHtmlAndPlain() {
  ExposedTextEdit edit;
  edit.setHtml(QStringLiteral("<p>plain <b>bold</b></p><p>second</p>"));

  auto doc = edit.document();
  const int end = doc->lastBlock().position() + doc->lastBlock().length() - 1;
  edit.setOverriddenSelection(0, end);

  QScopedPointer<QMimeData> data(edit.createMimeDataFromSelection());
  QVERIFY(data);
  QVERIFY(data->hasHtml());
  QVERIFY(data->html().contains(QStringLiteral("font-weight")));
  QVERIFY(data->hasText());

  // Paragraph separators are normalized in the plain flavour.
  QVERIFY(!data->text().contains(QChar(QChar::ParagraphSeparator)));
  QVERIFY(data->text().contains(QLatin1Char('\n')));
}

void TestRichTextEditor::testMimeDataOfAListSelection() {
  ExposedTextEdit edit;
  edit.setHtml(QStringLiteral("<ul><li>alpha</li><li>beta</li></ul>"
                              "<table border=\"1\"><tr><td>cell one</td>"
                              "<td>cell two</td></tr></table>"));
  auto doc = edit.document();

  // The list part only.
  const auto secondItem = doc->findBlockByNumber(1);
  edit.setOverriddenSelection(doc->firstBlock().position(),
                              secondItem.position() + secondItem.length() - 1);
  {
    QScopedPointer<QMimeData> data(edit.createMimeDataFromSelection());
    QVERIFY(data->hasHtml());
    QVERIFY(data->html().contains(QStringLiteral("<li")));
    QVERIFY(data->text().contains(QStringLiteral("alpha")));
    QVERIFY(data->text().contains(QStringLiteral("beta")));
    QVERIFY(!data->text().contains(QChar(QChar::ParagraphSeparator)));
  }

  // A single table cell.
  QTextCursor cellCursor(doc);
  cellCursor.movePosition(QTextCursor::End);
  auto table = doc->rootFrame()->childFrames().isEmpty()
                   ? nullptr
                   : qobject_cast<QTextTable *>(doc->rootFrame()->childFrames().first());
  QVERIFY(table);
  auto cell = table->cellAt(0, 0);
  const int start = cell.firstCursorPosition().position();
  const int end = cell.lastCursorPosition().position();
  edit.setOverriddenSelection(start, end);
  {
    QScopedPointer<QMimeData> data(edit.createMimeDataFromSelection());
    QVERIFY(data->hasHtml());
    QCOMPARE(data->text(), QStringLiteral("cell one"));
  }
}

void TestRichTextEditor::testJoinLinesIsFormatLossy() {
  VRichTextEditor editor(configWithMode(InputMode::ViMode));
  editor.setHtml(QStringLiteral("<p>first</p><p><b>second</b></p>"));
  auto edit = editor.getTextEdit();
  auto doc = editor.document();

  auto cursor = edit->textCursor();
  cursor.movePosition(QTextCursor::Start);
  edit->setTextCursor(cursor);

  QCOMPARE(doc->blockCount(), 2);

  // Vi J joins through the QString-based interface, so the joined line ends up
  // with a single, uniform character format. This pins the accepted D5
  // limitation.
  QTest::keyClicks(edit, QStringLiteral("J"));

  QCOMPARE(doc->blockCount(), 1);
  const auto block = doc->firstBlock();
  QCOMPARE(block.textFormats().count(), 1);
}

void TestRichTextEditor::testVscodeMoveLineIsFormatLossy() {
  VRichTextEditor editor(configWithMode(InputMode::VscodeMode));
  editor.setHtml(QStringLiteral("<p>first</p><p><b>second</b></p><p>third</p>"));
  auto edit = editor.getTextEdit();
  auto doc = editor.document();

  auto cursor = edit->textCursor();
  cursor.movePosition(QTextCursor::Start);
  edit->setTextCursor(cursor);

  QVERIFY(isBoldAt(doc, doc->findBlockByNumber(1).position() + 1));

  // Alt+Down moves the current line down through the QString-based interface.
  // The moved lines are rebuilt as plain text, which is the accepted D5
  // limitation.
  QTest::keyClick(edit, Qt::Key_Down, Qt::AltModifier);

  QCOMPARE(doc->firstBlock().text(), QStringLiteral("second"));
  QCOMPARE(doc->findBlockByNumber(1).text(), QStringLiteral("first"));
  // Formatting of the touched lines is gone.
  QVERIFY(!isBoldAt(doc, doc->firstBlock().position() + 1));
}

void TestRichTextEditor::testVscodeDuplicateLineIsFormatLossy() {
  VRichTextEditor editor(configWithMode(InputMode::VscodeMode));
  editor.setHtml(QStringLiteral("<p>plain <b>bold</b> tail</p><p>second</p>"));
  auto edit = editor.getTextEdit();
  auto doc = editor.document();

  auto cursor = edit->textCursor();
  cursor.movePosition(QTextCursor::Start);
  edit->setTextCursor(cursor);

  const auto formattedLine = doc->firstBlock().text();
  const int boldIndex = formattedLine.indexOf(QStringLiteral("bold"));
  QVERIFY(boldIndex > 0);
  const int blockCount = doc->blockCount();

  // Shift+Alt+Down duplicates the current line through the QString-based
  // interface, so the copy is plain text (accepted D5 limitation).
  QTest::keyClick(edit, Qt::Key_Down, Qt::ShiftModifier | Qt::AltModifier);

  QCOMPARE(doc->blockCount(), blockCount + 1);
  QCOMPARE(doc->firstBlock().text(), formattedLine);
  QCOMPARE(doc->findBlockByNumber(1).text(), formattedLine);
  QVERIFY(!isBoldAt(doc, doc->findBlockByNumber(1).position() + boldIndex + 1));
}

void TestRichTextEditor::testViMotionsTraverseATable() {
  VRichTextEditor editor(configWithMode(InputMode::ViMode));
  editor.setHtml(QStringLiteral("<p>before</p>"
                                "<table border=\"1\"><tr><td>one</td><td>two</td></tr>"
                                "<tr><td>three</td><td>four</td></tr></table>"
                                "<p>after</p>"));
  auto edit = editor.getTextEdit();
  auto doc = editor.document();

  auto cursor = edit->textCursor();
  cursor.movePosition(QTextCursor::Start);
  edit->setTextCursor(cursor);

  // Accepted D6 limitation: the line model is flat, so j walks into the table
  // cells one by one instead of skipping the table.
  const int blocks = doc->blockCount();
  QVERIFY(blocks > 3);

  QTest::keyClicks(edit, QStringLiteral("j"));
  QCOMPARE(edit->textCursor().blockNumber(), 1);
  QCOMPARE(edit->textCursor().block().text(), QStringLiteral("one"));

  // G still reaches the very last block.
  QTest::keyClicks(edit, QStringLiteral("G"));
  QCOMPARE(edit->textCursor().blockNumber(), blocks - 1);
  QCOMPARE(edit->textCursor().block().text(), QStringLiteral("after"));
}

void TestRichTextEditor::testInlineFormattingUndoAndReadOnly() {
  VRichTextEditor editor;
  editor.setHtml(QStringLiteral("<p>hello world</p>"));
  auto *edit = editor.getTextEdit();
  auto *doc = editor.document();

  auto selectWord = [&](int start, int end) {
    QTextCursor c(doc);
    c.setPosition(start);
    c.setPosition(end, QTextCursor::KeepAnchor);
    edit->setTextCursor(c);
  };

  selectWord(0, 5);
  editor.toggleBold();
  QVERIFY(editor.formatState().m_bold);
  editor.toggleItalic();
  QVERIFY(editor.formatState().m_italic);
  editor.toggleUnderline();
  QVERIFY(editor.formatState().m_underline);
  editor.toggleStrikethrough();
  QVERIFY(editor.formatState().m_strikethrough);
  QCOMPARE(edit->textCursor().selectedText(), QStringLiteral("hello"));
  editor.setTextColor(QColor(Qt::red));
  QCOMPARE(editor.formatState().m_textColor, QColor(Qt::red));
  QVERIFY(!edit->hasSelection());
  QCOMPARE(edit->textCursor().position(), 5);

  selectWord(5, 0);
  editor.setTextColor(QColor());
  QVERIFY(!edit->hasSelection());
  QCOMPARE(edit->textCursor().position(), 5);
  QVERIFY(!editor.formatState().m_textColor.isValid());
  edit->undo();
  QCOMPARE(QTextCursor(doc->firstBlock()).charFormat().foreground().color(), QColor(Qt::red));

  selectWord(0, 5);
  editor.setBackgroundColor(QColor(Qt::yellow));
  QCOMPARE(editor.formatState().m_backgroundColor, QColor(Qt::yellow));
  QVERIFY(!edit->hasSelection());
  QCOMPARE(edit->textCursor().position(), 5);
  QTest::keyClicks(edit, QStringLiteral("!"));
  QCOMPARE(doc->toPlainText(), QStringLiteral("hello! world"));
  edit->undo();

  selectWord(5, 0);
  editor.setBackgroundColor(QColor());
  QVERIFY(!edit->hasSelection());
  QCOMPARE(edit->textCursor().position(), 5);
  QVERIFY(!editor.formatState().m_backgroundColor.isValid());
  edit->undo();
  QCOMPARE(QTextCursor(doc->firstBlock()).charFormat().background().color(), QColor(Qt::yellow));

  selectWord(0, 5);
  editor.setFontFamily(QStringLiteral("Arial"));
  QCOMPARE(editor.formatState().m_fontFamily, QStringLiteral("Arial"));
  editor.setFontPointSize(18.0);
  QCOMPARE(editor.formatState().m_fontPointSize, 18.0);

  // Single undo reverts last op.
  edit->undo();
  QVERIFY(!qFuzzyCompare(editor.formatState().m_fontPointSize, 18.0));

  // Clear formatting resets inline properties.
  selectWord(0, 5);
  editor.clearFormatting();
  const auto cleared = editor.formatState();
  QVERIFY(!cleared.m_bold);
  QVERIFY(!cleared.m_italic);
  QVERIFY(!cleared.m_underline);
  QVERIFY(!cleared.m_strikethrough);
  QVERIFY(!cleared.m_inlineCode);

  // Read-only rejects mutations.
  editor.setReadOnly(true);
  selectWord(0, 5);
  editor.toggleBold();
  QVERIFY(!editor.formatState().m_bold);
  editor.setTextColor(QColor(Qt::blue));
  QCOMPARE(edit->textCursor().selectedText(), QStringLiteral("hello"));
  QVERIFY(!editor.formatState().m_textColor.isValid());
  editor.setBackgroundColor(QColor(Qt::green));
  QCOMPARE(edit->textCursor().selectedText(), QStringLiteral("hello"));
  QVERIFY(!editor.formatState().m_backgroundColor.isValid());
}

void TestRichTextEditor::testFormatUndoRedoPreservesCursorPosition() {
  VRichTextEditor editor;
  auto *edit = editor.getTextEdit();
  auto *doc = editor.document();

  const QString kTwoParagraphs = QStringLiteral("<p>first paragraph</p><p>second paragraph</p>");
  auto selectRange = [&](int anchor, int pos) {
    QTextCursor c(doc);
    c.setPosition(anchor);
    c.setPosition(pos, QTextCursor::KeepAnchor);
    edit->setTextCursor(c);
  };
  auto probeFormatAt = [&](int pos) {
    QTextCursor probe(doc);
    probe.setPosition(pos);
    probe.setPosition(pos + 1, QTextCursor::KeepAnchor);
    return probe.charFormat();
  };

  // "first paragraph" is [0, 15), block separator at 15, "second" is [16, 22).
  const int kStart = 16;
  const int kEnd = 22;

  auto verifyInlineOp = [&](const std::function<void()> &apply,
                            const std::function<bool(const QTextCharFormat &)> &hasFormat) {
    editor.setHtml(kTwoParagraphs);
    selectRange(kStart, kEnd);
    apply();
    QVERIFY(hasFormat(probeFormatAt(kStart)));

    edit->undo();
    QVERIFY(!hasFormat(probeFormatAt(kStart)));
    QCOMPARE(edit->textCursor().position(), kEnd);

    edit->redo();
    QVERIFY(hasFormat(probeFormatAt(kStart)));
    QCOMPARE(edit->textCursor().position(), kEnd);

    edit->undo();
    QVERIFY(!hasFormat(probeFormatAt(kStart)));
    QCOMPARE(edit->textCursor().position(), kEnd);
  };

  // All six reported inline formatting ops: Bold, Italic, Underline, Strikethrough, Highlight,
  // Color.
  verifyInlineOp([&]() { editor.toggleBold(); },
                 [](const QTextCharFormat &f) { return f.fontWeight() >= QFont::Bold; });
  verifyInlineOp([&]() { editor.toggleItalic(); },
                 [](const QTextCharFormat &f) { return f.fontItalic(); });
  verifyInlineOp([&]() { editor.toggleUnderline(); },
                 [](const QTextCharFormat &f) { return f.fontUnderline(); });
  verifyInlineOp([&]() { editor.toggleStrikethrough(); },
                 [](const QTextCharFormat &f) { return f.fontStrikeOut(); });
  verifyInlineOp([&]() { editor.setBackgroundColor(QColor(255, 243, 160)); },
                 [](const QTextCharFormat &f) {
                   return f.background().style() != Qt::NoBrush &&
                          f.background().color() == QColor(255, 243, 160);
                 });
  verifyInlineOp([&]() { editor.setTextColor(QColor(Qt::red)); },
                 [](const QTextCharFormat &f) {
                   return f.foreground().style() != Qt::NoBrush &&
                          f.foreground().color() == QColor(Qt::red);
                 });
  verifyInlineOp([&]() { editor.setBackgroundColor(QColor(Qt::cyan)); },
                 [](const QTextCharFormat &f) {
                   return f.background().style() != Qt::NoBrush &&
                          f.background().color() == QColor(Qt::cyan);
                 });

  // Backward selection still restores cursor to range end (not 0) on undo.
  editor.setHtml(kTwoParagraphs);
  selectRange(kEnd, kStart);
  editor.toggleBold();
  QVERIFY(probeFormatAt(kStart).fontWeight() >= QFont::Bold);
  edit->undo();
  QVERIFY(probeFormatAt(kStart).fontWeight() < QFont::Bold);
  QCOMPARE(edit->textCursor().position(), kEnd);

  // Multi-range selection across a code block restores cursor to last non-code range end on undo.
  editor.setHtml(QStringLiteral("<p>alpha</p><pre><code>code</code></pre><p>omega</p>"));
  const QTextBlock lastBlock = doc->lastBlock();
  const int omegaStart = lastBlock.position();
  const int omegaEnd = omegaStart + lastBlock.length() - 1;
  QVERIFY(omegaStart > 0);
  selectRange(2, omegaEnd);
  editor.toggleBold();
  QVERIFY(probeFormatAt(2).fontWeight() >= QFont::Bold);
  QVERIFY(probeFormatAt(omegaStart).fontWeight() >= QFont::Bold);
  edit->undo();
  QVERIFY(probeFormatAt(2).fontWeight() < QFont::Bold);
  QVERIFY(probeFormatAt(omegaStart).fontWeight() < QFont::Bold);
  QCOMPARE(edit->textCursor().position(), omegaEnd);

  // Toggle inline code (enable & disable), heading, blockquote, code block, and removeLink.
  editor.setHtml(kTwoParagraphs);
  selectRange(kStart, kEnd);
  editor.toggleInlineCode();
  QVERIFY(editor.formatState().m_inlineCode);
  edit->undo();
  QCOMPARE(edit->textCursor().position(), kEnd);
  edit->redo();
  QCOMPARE(edit->textCursor().position(), kEnd);
  selectRange(kStart, kEnd);
  editor.toggleInlineCode();
  QVERIFY(!editor.formatState().m_inlineCode);
  edit->undo();
  QCOMPARE(edit->textCursor().position(), kEnd);

  editor.setHtml(kTwoParagraphs);
  selectRange(kStart + 2, kStart + 2);
  editor.setHeadingLevel(2);
  edit->undo();
  QCOMPARE(edit->textCursor().position(), kStart + 2);

  editor.setHtml(kTwoParagraphs);
  selectRange(kStart + 2, kStart + 2);
  editor.toggleBlockquote();
  edit->undo();
  QCOMPARE(edit->textCursor().position(), kStart + 2);

  editor.setHtml(kTwoParagraphs);
  selectRange(kStart + 2, kStart + 2);
  editor.toggleCodeBlock(QStringLiteral("cpp"));
  edit->undo();
  QCOMPARE(edit->textCursor().position(), kStart + 2);

  editor.setHtml(
      QStringLiteral("<p>first paragraph</p><p><a href=\"https://example.com\">second</a></p>"));
  selectRange(kStart, kEnd);
  editor.removeLink();
  edit->undo();
  QCOMPARE(edit->textCursor().position(), kEnd);

  // Genuine text edit at position 0 still returns cursor to 0 on undo.
  editor.setHtml(kTwoParagraphs);
  selectRange(0, 0);
  QTest::keyClicks(edit, QStringLiteral("X"));
  QCOMPARE(edit->textCursor().position(), 1);
  edit->undo();
  QCOMPARE(edit->textCursor().position(), 0);

  // Direct doc->undo() followed synchronously by setTextCursor(0) stays at 0.
  editor.setHtml(kTwoParagraphs);
  selectRange(kStart, kEnd);
  editor.toggleBold();
  doc->undo();
  selectRange(0, 0);
  QCOMPARE(edit->textCursor().position(), 0);
}

void TestRichTextEditor::testHeadingsH1ToH6PopulatedEmptyAndRoundTrip() {
  VRichTextEditor editor;
  auto *edit = editor.getTextEdit();
  auto *doc = editor.document();

  // Populated paragraph -> H1..H6 -> round-trip -> H0.
  for (int level = 1; level <= 6; ++level) {
    editor.setHtml(QStringLiteral("<p>Heading text</p>"));
    QTextCursor c(doc);
    c.setPosition(3);
    edit->setTextCursor(c);

    editor.setHeadingLevel(level);
    QCOMPARE(editor.formatState().m_headingLevel, level);
    QCOMPARE(doc->firstBlock().blockFormat().headingLevel(), level);
    // Populated text itself must be bold (not only blockCharFormat).
    QTextCursor check(doc);
    check.setPosition(2);
    QVERIFY(check.charFormat().fontWeight() >= QFont::Bold);

    // Save & reload preserves heading level and bold text.
    const QString html = editor.toHtml();
    VRichTextEditor reloaded;
    reloaded.setHtml(html);
    QCOMPARE(reloaded.document()->firstBlock().blockFormat().headingLevel(), level);
    QTextCursor rCheck(reloaded.document());
    rCheck.setPosition(2);
    QVERIFY(rCheck.charFormat().fontWeight() >= QFont::Bold);

    // Reset to level 0 restores normal weight and headingLevel 0.
    editor.setHeadingLevel(0);
    QCOMPARE(editor.formatState().m_headingLevel, 0);
    check.setPosition(2);
    QVERIFY(check.charFormat().fontWeight() < QFont::Bold);

    // Single undo restores heading level.
    doc->undo();
    QCOMPARE(doc->firstBlock().blockFormat().headingLevel(), level);
  }

  // Empty paragraph -> H2 -> type text.
  editor.setHtml(QStringLiteral("<p></p>"));
  editor.setHeadingLevel(2);
  editor.insertText(QStringLiteral("Typed"));
  QCOMPARE(doc->firstBlock().blockFormat().headingLevel(), 2);
  QTextCursor tc(doc);
  tc.setPosition(2);
  QVERIFY(tc.charFormat().fontWeight() >= QFont::Bold);

  // Multi-paragraph partial selection -> H3.
  editor.setHtml(QStringLiteral("<p>first para</p><p>second para</p>"));
  QTextCursor sel(doc);
  sel.setPosition(2);
  sel.setPosition(doc->findBlockByNumber(1).position() + 3, QTextCursor::KeepAnchor);
  edit->setTextCursor(sel);
  editor.setHeadingLevel(3);
  QCOMPARE(doc->firstBlock().blockFormat().headingLevel(), 3);
  QCOMPARE(doc->findBlockByNumber(1).blockFormat().headingLevel(), 3);
}

void TestRichTextEditor::testEnterAfterHeading() {
  VRichTextEditor editor;
  auto *edit = editor.getTextEdit();
  auto *doc = editor.document();

  editor.setHeadingLevel(2);
  QTest::keyClicks(edit, QStringLiteral("Title"));
  QTest::keyClick(edit, Qt::Key_Return);
  QCOMPARE(doc->firstBlock().text(), QStringLiteral("Title"));
  QCOMPARE(doc->firstBlock().blockFormat().headingLevel(), 2);
  QCOMPARE(editor.formatState().m_headingLevel, 0);
  QVERIFY(!editor.formatState().m_bold);
  QCOMPARE(doc->lastBlock().charFormat().intProperty(QTextFormat::FontSizeAdjustment), 0);

  edit->undo();
  QCOMPARE(doc->blockCount(), 1);
  QCOMPARE(editor.formatState().m_headingLevel, 2);
  QVERIFY(editor.formatState().m_bold);
  edit->redo();
  QCOMPARE(doc->blockCount(), 2);
  QCOMPARE(editor.formatState().m_headingLevel, 0);
  QTest::keyClicks(edit, QStringLiteral("Body"));
  QCOMPARE(doc->lastBlock().text(), QStringLiteral("Body"));
  QCOMPARE(edit->currentCharFormat().fontWeight(), QFont::Normal);
  QCOMPARE(edit->currentCharFormat().intProperty(QTextFormat::FontSizeAdjustment), 0);

  editor.setHtml(QStringLiteral("<h1 align=\"center\"><i>Imported</i></h1>"));
  edit->moveCursor(QTextCursor::End);
  const auto heading = edit->textCursor().blockFormat();
  QTest::keyClick(edit, Qt::Key_Enter, Qt::KeypadModifier);
  QTest::keyClicks(edit, QStringLiteral("Next"));
  QCOMPARE(doc->lastBlock().text(), QStringLiteral("Next"));
  QCOMPARE(editor.formatState().m_headingLevel, 0);
  QVERIFY(!editor.formatState().m_bold);
  QVERIFY(editor.formatState().m_italic);
  QCOMPARE(edit->currentCharFormat().intProperty(QTextFormat::FontSizeAdjustment), 0);
  QCOMPARE(doc->lastBlock().blockFormat().alignment(), heading.alignment());
  QCOMPARE(doc->lastBlock().blockFormat().topMargin(), heading.topMargin());

  editor.setHtml(QStringLiteral("<p></p>"));
  editor.setHeadingLevel(3);
  QTest::keyClick(edit, Qt::Key_Return);
  QCOMPARE(doc->firstBlock().blockFormat().headingLevel(), 3);
  QCOMPARE(editor.formatState().m_headingLevel, 0);
  QVERIFY(!editor.formatState().m_bold);

  editor.setHtml(QStringLiteral("<h2>Split</h2>"));
  edit->moveCursor(QTextCursor::NextCharacter);
  QTest::keyClick(edit, Qt::Key_Return);
  QCOMPARE(doc->lastBlock().text(), QStringLiteral("plit"));
  QCOMPARE(editor.formatState().m_headingLevel, 2);
}

void TestRichTextEditor::testListsIndentAlignmentBlockquoteAndHr() {
  VRichTextEditor editor;
  editor.setHtml(QStringLiteral("<p>item one</p><p>item two</p>"));
  auto *edit = editor.getTextEdit();
  auto *doc = editor.document();

  QTextCursor c(doc);
  c.setPosition(0);
  edit->setTextCursor(c);

  editor.toggleBulletList();
  QCOMPARE(editor.formatState().m_listStyle, QTextListFormat::ListDisc);
  editor.toggleNumberedList();
  QCOMPARE(editor.formatState().m_listStyle, QTextListFormat::ListDecimal);
  editor.toggleNumberedList();
  QCOMPARE(editor.formatState().m_listStyle, QTextListFormat::ListStyleUndefined);

  editor.setAlignment(Qt::AlignCenter);
  QCOMPARE(editor.formatState().m_alignment, Qt::AlignCenter);

  editor.indentBlock();
  QCOMPARE(doc->firstBlock().blockFormat().indent(), 1);
  editor.outdentBlock();
  QCOMPARE(doc->firstBlock().blockFormat().indent(), 0);

  editor.toggleBlockquote();
  QVERIFY(editor.formatState().m_inBlockquote);
  editor.toggleBlockquote();
  QVERIFY(!editor.formatState().m_inBlockquote);

  const auto checkHorizontalRule = [&]() {
    editor.insertHorizontalRule();
    QCOMPARE(doc->toHtml().count(QStringLiteral("<hr")), 1);
    const auto paragraph = edit->textCursor().block();
    constexpr auto rule = QTextFormat::BlockTrailingHorizontalRulerWidth;
    QVERIFY(paragraph.previous().blockFormat().hasProperty(rule));
    QVERIFY(!paragraph.blockFormat().hasProperty(rule));
    QTest::keyClicks(edit, QStringLiteral("after"));
    QVERIFY(paragraph.text().startsWith(QStringLiteral("after")));
  };
  checkHorizontalRule();
  edit->clear();
  checkHorizontalRule();
}

void TestRichTextEditor::testLinksInsertUpdateRemoveAndActivation() {
  VRichTextEditor editor;
  editor.setHtml(QStringLiteral("<p>visit example here</p>"));
  auto *edit = editor.getTextEdit();
  auto *doc = editor.document();

  QTextCursor c(doc);
  c.setPosition(6);
  c.setPosition(13, QTextCursor::KeepAnchor);
  edit->setTextCursor(c);

  editor.insertOrUpdateLink(QStringLiteral("https://example.com"));
  c.setPosition(8);
  edit->setTextCursor(c);
  QCOMPARE(editor.linkAtCursor(), QStringLiteral("https://example.com"));
  QCOMPARE(editor.formatState().m_linkHref, QStringLiteral("https://example.com"));

  // Update existing link without selection.
  editor.insertOrUpdateLink(QStringLiteral("https://vnote.fun"), QStringLiteral("VNote"));
  QVERIFY(doc->toPlainText().contains(QStringLiteral("VNote")));
  c.setPosition(8);
  edit->setTextCursor(c);
  QCOMPARE(editor.linkAtCursor(), QStringLiteral("https://vnote.fun"));

  // Remove link.
  editor.removeLink();
  QVERIFY(editor.linkAtCursor().isEmpty());
  QVERIFY(doc->toPlainText().contains(QStringLiteral("VNote")));

  // Context menu ("Open Link", "Copy Link"), Ctrl+click, and virtual openLink() hook.
  class LinkHookEditor : public VRichTextEditor {
  public:
    using VRichTextEditor::VRichTextEditor;
    QStringList m_openedUrls;
    std::unique_ptr<QMenu>
    buildContextMenuAt(const QPoint &p_vpPos,
                       QContextMenuEvent::Reason p_reason = QContextMenuEvent::Mouse) {
      QContextMenuEvent ev(p_reason, p_vpPos, getTextEdit()->viewport()->mapToGlobal(p_vpPos));
      std::unique_ptr<QMenu> menu(getTextEdit()->createStandardContextMenu(ev.pos()));
      prependLinkMenu(&ev, menu.get());
      return menu;
    }

  protected:
    void openLink(const QString &p_url) Q_DECL_OVERRIDE { m_openedUrls.append(p_url); }
  };

  LinkHookEditor hookEditor;
  hookEditor.resize(400, 200);
  hookEditor.setHtml(
      QStringLiteral("<p>Click <a href=\"https://vnote.fun\">VNoteLink</a> plain</p>"));
  hookEditor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&hookEditor));
  QCoreApplication::processEvents();

  auto *hDoc = hookEditor.document();
  auto *hEdit = hookEditor.getTextEdit();
  auto *hVp = hEdit->viewport();
  QTextCursor linkCur(hDoc);
  linkCur.setPosition(8); // inside "VNoteLink"
  const QPoint linkPt = hEdit->cursorRect(linkCur).center();
  QCOMPARE(hEdit->anchorAt(linkPt), QStringLiteral("https://vnote.fun"));

  QTextCursor plainCur(hDoc);
  plainCur.setPosition(1); // inside "Click"
  const QPoint plainPt = hEdit->cursorRect(plainCur).center();
  QVERIFY(hEdit->anchorAt(plainPt).isEmpty());

  // Right-click on plain text -> no OpenLink / CopyLink / RemoveLink actions.
  {
    auto plainMenu = hookEditor.buildContextMenuAt(plainPt);
    QVERIFY(plainMenu->findChild<QAction *>(QStringLiteral("OpenLink")) == nullptr);
    QVERIFY(plainMenu->findChild<QAction *>(QStringLiteral("CopyLink")) == nullptr);
    QVERIFY(plainMenu->findChild<QAction *>(QStringLiteral("RemoveLink")) == nullptr);
  }

  // Right-click on link -> Open Link, Copy Link, Remove Link prepended at top + separator.
  {
    QSignalSpy spy(&hookEditor, &VRichTextEditor::linkActivated);
    auto linkMenu = hookEditor.buildContextMenuAt(linkPt);
    const QList<QAction *> acts = linkMenu->actions();
    QVERIFY(acts.size() >= 4);
    QCOMPARE(acts[0]->objectName(), QStringLiteral("OpenLink"));
    QCOMPARE(acts[1]->objectName(), QStringLiteral("CopyLink"));
    QCOMPARE(acts[2]->objectName(), QStringLiteral("RemoveLink"));
    QVERIFY(acts[3]->isSeparator());

    acts[0]->trigger();
    QCOMPARE(hookEditor.m_openedUrls, QStringList{QStringLiteral("https://vnote.fun")});
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.at(0).at(0).toString(), QStringLiteral("https://vnote.fun"));

    QApplication::clipboard()->clear();
    acts[1]->trigger();
    QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("https://vnote.fun"));
  }

  // Read-only editor omits RemoveLink while keeping OpenLink and CopyLink.
  {
    hookEditor.setReadOnly(true);
    auto roMenu = hookEditor.buildContextMenuAt(linkPt);
    const QList<QAction *> acts = roMenu->actions();
    QVERIFY(acts.size() >= 3);
    QCOMPARE(acts[0]->objectName(), QStringLiteral("OpenLink"));
    QCOMPARE(acts[1]->objectName(), QStringLiteral("CopyLink"));
    QVERIFY(acts[2]->isSeparator());
    QVERIFY(roMenu->findChild<QAction *>(QStringLiteral("RemoveLink")) == nullptr);
    hookEditor.setReadOnly(false);
  }

  // Keyboard context menu with caret inside link also prepends OpenLink, CopyLink, RemoveLink.
  {
    hEdit->setTextCursor(linkCur);
    auto kbMenu = hookEditor.buildContextMenuAt(plainPt, QContextMenuEvent::Keyboard);
    QVERIFY(kbMenu->findChild<QAction *>(QStringLiteral("OpenLink")) != nullptr);
    QVERIFY(kbMenu->findChild<QAction *>(QStringLiteral("CopyLink")) != nullptr);
    QVERIFY(kbMenu->findChild<QAction *>(QStringLiteral("RemoveLink")) != nullptr);
  }

  // Triggering RemoveLink via mouse right-click while cursor is on plain text removes the
  // clicked hyperlink, keeps its text, supports single-step undo, and does not leak link format.
  {
    hEdit->setTextCursor(plainCur);
    auto linkMenu = hookEditor.buildContextMenuAt(linkPt);
    auto *removeAct = linkMenu->findChild<QAction *>(QStringLiteral("RemoveLink"));
    QVERIFY(removeAct != nullptr);
    removeAct->trigger();

    QCOMPARE(hDoc->toPlainText(), QStringLiteral("Click VNoteLink plain"));
    QVERIFY(!hookEditor.toHtml().contains(QStringLiteral("https://vnote.fun")));
    QTextCursor probe(hDoc);
    probe.setPosition(8); // inside "VNote"
    QVERIFY(!probe.charFormat().isAnchor());
    QVERIFY(probe.charFormat().anchorHref().isEmpty());
    QVERIFY(!hEdit->currentCharFormat().isAnchor());

    // Single undo restores the hyperlink.
    hEdit->undo();
    QCOMPARE(hDoc->toPlainText(), QStringLiteral("Click VNoteLink plain"));
    QVERIFY(hookEditor.toHtml().contains(QStringLiteral("https://vnote.fun")));
  }

  // Adjacent links: right-clicking near the leading edge of the second link removes only the
  // second link; keyboard invocation with a selection spanning both links removes only the link
  // at the caret.
  {
    LinkHookEditor adjEditor;
    adjEditor.resize(400, 160);
    adjEditor.setHtml(QStringLiteral("<p><a href=\"https://first.example\">First</a><a "
                                     "href=\"https://second.example\">Second</a></p>"));
    adjEditor.show();
    QCoreApplication::processEvents();
    auto *aEdit = adjEditor.getTextEdit();
    auto *aDoc = adjEditor.document();

    // Find a viewport point where anchorAt() hits the second link while cursorForPosition()
    // resolves to the shared boundary (pos 5).
    QTextCursor boundaryCur(aDoc);
    boundaryCur.setPosition(5);
    const QRect bRect = aEdit->cursorRect(boundaryCur);
    QPoint secondEdgePt(bRect.left() + 1, bRect.center().y());
    for (int dx = 0; dx <= 6; ++dx) {
      const QPoint cand(bRect.left() + dx, bRect.center().y());
      if (aEdit->anchorAt(cand) == QStringLiteral("https://second.example")) {
        secondEdgePt = cand;
        break;
      }
    }
    QCOMPARE(aEdit->anchorAt(secondEdgePt), QStringLiteral("https://second.example"));
    QCOMPARE(aEdit->cursorForPosition(secondEdgePt).position(), 5);

    auto adjMenu = adjEditor.buildContextMenuAt(secondEdgePt);
    auto *removeAct = adjMenu->findChild<QAction *>(QStringLiteral("RemoveLink"));
    QVERIFY(removeAct != nullptr);
    removeAct->trigger();

    QCOMPARE(aDoc->toPlainText(), QStringLiteral("FirstSecond"));
    QVERIFY(adjEditor.toHtml().contains(QStringLiteral("https://first.example")));
    QVERIFY(!adjEditor.toHtml().contains(QStringLiteral("https://second.example")));

    // Restore both links and test keyboard context menu with selection spanning both links
    // (caret at pos 8 inside "Second").
    aEdit->undo();
    QVERIFY(adjEditor.toHtml().contains(QStringLiteral("https://second.example")));
    QTextCursor spanSel(aDoc);
    spanSel.setPosition(2);
    spanSel.setPosition(8, QTextCursor::KeepAnchor);
    aEdit->setTextCursor(spanSel);

    auto kbAdjMenu = adjEditor.buildContextMenuAt(QPoint(5, 5), QContextMenuEvent::Keyboard);
    auto *kbRemoveAct = kbAdjMenu->findChild<QAction *>(QStringLiteral("RemoveLink"));
    QVERIFY(kbRemoveAct != nullptr);
    kbRemoveAct->trigger();

    QCOMPARE(aDoc->toPlainText(), QStringLiteral("FirstSecond"));
    QVERIFY(adjEditor.toHtml().contains(QStringLiteral("https://first.example")));
    QVERIFY(!adjEditor.toHtml().contains(QStringLiteral("https://second.example")));
  }

  // Ctrl+click on link invokes virtual openLink() hook and emits linkActivated().
  {
    hookEditor.m_openedUrls.clear();
    QSignalSpy spy(&hookEditor, &VRichTextEditor::linkActivated);
    QMouseEvent press(QEvent::MouseButtonPress, QPointF(linkPt), QPointF(hVp->mapToGlobal(linkPt)),
                      Qt::LeftButton, Qt::LeftButton, Qt::ControlModifier);
    QMouseEvent release(QEvent::MouseButtonRelease, QPointF(linkPt),
                        QPointF(hVp->mapToGlobal(linkPt)), Qt::LeftButton, Qt::NoButton,
                        Qt::ControlModifier);
    QCoreApplication::sendEvent(hVp, &press);
    QCoreApplication::sendEvent(hVp, &release);
    QCOMPARE(hookEditor.m_openedUrls, QStringList{QStringLiteral("https://vnote.fun")});
    QCOMPARE(spy.count(), 1);
  }

  // Plain click (without Ctrl) in writable mode does NOT open link.
  {
    hookEditor.m_openedUrls.clear();
    QSignalSpy spy(&hookEditor, &VRichTextEditor::linkActivated);
    QMouseEvent press(QEvent::MouseButtonPress, QPointF(linkPt), QPointF(hVp->mapToGlobal(linkPt)),
                      Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QMouseEvent release(QEvent::MouseButtonRelease, QPointF(linkPt),
                        QPointF(hVp->mapToGlobal(linkPt)), Qt::LeftButton, Qt::NoButton,
                        Qt::NoModifier);
    QCoreApplication::sendEvent(hVp, &press);
    QCoreApplication::sendEvent(hVp, &release);
    QVERIFY(hookEditor.m_openedUrls.isEmpty());
    QCOMPARE(spy.count(), 0);
  }
}

void TestRichTextEditor::testImagesInsertResizeAndBasePath() {
  VRichTextEditor editor;
  editor.setBasePath(QStringLiteral("/tmp/vnote_assets"));
  QCOMPARE(editor.getBasePath(), QStringLiteral("/tmp/vnote_assets"));
  QVERIFY(!editor.document()->baseUrl().isEmpty());

  editor.insertImage(QStringLiteral("pic.png"), QStringLiteral("alt text"), 120, 80);
  const auto info = editor.imageAtCursor();
  QVERIFY(info.isValid());
  QCOMPARE(info.m_src, QStringLiteral("pic.png"));
  QCOMPARE(info.m_width, 120);
  QCOMPARE(info.m_height, 80);

  QVERIFY(editor.resizeImageAtCursor(240, 160));
  const auto resized = editor.imageAtCursor();
  QCOMPARE(resized.m_width, 240);
  QCOMPARE(resized.m_height, 160);
}

void TestRichTextEditor::testTablesInsertRowsColsMergeSplit() {
  VRichTextEditor editor;
  editor.insertTable(2, 2);
  QVERIFY(editor.isInTable());
  auto *edit = editor.getTextEdit();
  auto *table = edit->textCursor().currentTable();
  QVERIFY(table != nullptr);
  QCOMPARE(table->rows(), 2);
  QCOMPARE(table->columns(), 2);

  editor.resize(640, 300);
  editor.show();
  editor.activateWindow();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  const auto firstColumnWidth = [edit, table]() {
    const int left = edit->cursorRect(table->cellAt(0, 0).firstCursorPosition()).x();
    const int right = edit->cursorRect(table->cellAt(0, 1).firstCursorPosition()).x();
    return right - left;
  };
  const auto tableWidth = [edit, table]() {
    return edit->document()->documentLayout()->frameBoundingRect(table).width();
  };
  const int emptyWidth = firstColumnWidth();
  const qreal emptyTableWidth = tableWidth();
  const auto cellFormat = table->cellAt(0, 0).format().toTableCellFormat();
  QCOMPARE(cellFormat.leftPadding(), 12.0);
  QCOMPARE(cellFormat.rightPadding(), 12.0);
  QVERIFY(emptyWidth >= 24);
  QVERIFY(emptyTableWidth < edit->viewport()->width() / 2);

  // Several short words should widen just the populated column, not wrap at the floor.
  QTextCursor text = table->cellAt(1, 0).firstCursorPosition();
  text.insertText(QStringLiteral("one two three four five six"));
  const int populatedWidth = firstColumnWidth();
  QVERIFY(populatedWidth > emptyWidth);
  QCOMPARE(text.block().layout()->lineCount(), 1);
  QVERIFY(qAbs((tableWidth() - emptyTableWidth) - (populatedWidth - emptyWidth)) <= 1);
  text.movePosition(QTextCursor::StartOfBlock, QTextCursor::KeepAnchor);
  text.removeSelectedText();
  QCOMPARE(firstColumnWidth(), emptyWidth);

  editor.insertTableRow(true);
  QCOMPARE(table->rows(), 3);
  editor.removeTableRow();
  QCOMPARE(table->rows(), 2);

  editor.insertTableColumn(true);
  QCOMPARE(table->columns(), 3);
  QVERIFY(qAbs(tableWidth() - emptyTableWidth - emptyWidth) <= 1);
  editor.removeTableColumn();
  QCOMPARE(table->columns(), 2);

  // Select (0,0) and (0,1) and merge.
  QTextCursor c = table->cellAt(0, 0).firstCursorPosition();
  c.setPosition(table->cellAt(0, 1).lastPosition(), QTextCursor::KeepAnchor);
  edit->setTextCursor(c);
  QVERIFY(editor.formatState().m_canMergeTableCells);
  editor.mergeTableCells();
  QCOMPARE(table->cellAt(0, 0).columnSpan(), 2);

  c = table->cellAt(0, 0).firstCursorPosition();
  edit->setTextCursor(c);
  QVERIFY(editor.formatState().m_canSplitTableCell);
  editor.splitTableCell();
  QCOMPARE(table->cellAt(0, 0).columnSpan(), 1);
}

void TestRichTextEditor::testFormatStateAndCoalescedSignal() {
  VRichTextEditor editor;
  editor.setHtml(QStringLiteral("<p>abc</p>"));
  QCoreApplication::processEvents();

  QSignalSpy spy(&editor, &VRichTextEditor::formatStateChanged);
  auto *edit = editor.getTextEdit();
  QTextCursor c(editor.document());
  c.setPosition(0);
  c.setPosition(3, QTextCursor::KeepAnchor);
  edit->setTextCursor(c);

  editor.toggleBold();
  editor.toggleItalic();
  QCoreApplication::processEvents();
  // Coalesced into one emission for the turn.
  QCOMPARE(spy.count(), 1);
}

void TestRichTextEditor::testCodeBlockMultilineAndLanguageRoundTrip() {
  VRichTextEditor editor;
  const QString input = QStringLiteral("<pre class=\"language-cpp\">/*\nint x = 1;\n*/</pre>"
                                       "<pre class=\"language-ANSI_20C89\">int main(void);</pre>"
                                       "<pre>unlabelled code</pre>"
                                       "<p>ordinary paragraph</p>");
  editor.setHtml(input);

  auto *doc = editor.document();
  // Verify EVERY line of multiline <pre> carries code-block identity and language.
  QCOMPARE(doc->blockCount(), 6);
  for (int i = 0; i < 3; ++i) {
    QTextCursor c(doc->findBlockByNumber(i));
    editor.getTextEdit()->setTextCursor(c);
    const auto st = editor.formatState();
    QVERIFY(st.m_inCodeBlock);
    QCOMPARE(st.m_codeBlockLanguage, QStringLiteral("cpp"));
  }
  {
    QTextCursor c(doc->findBlockByNumber(3));
    editor.getTextEdit()->setTextCursor(c);
    const auto st = editor.formatState();
    QVERIFY(st.m_inCodeBlock);
    QCOMPARE(st.m_codeBlockLanguage, QStringLiteral("ANSI C89"));
  }
  {
    QTextCursor c(doc->findBlockByNumber(4));
    editor.getTextEdit()->setTextCursor(c);
    const auto st = editor.formatState();
    QVERIFY(st.m_inCodeBlock);
    QVERIFY(st.m_codeBlockLanguage.isEmpty());
  }
  {
    QTextCursor c(doc->findBlockByNumber(5));
    editor.getTextEdit()->setTextCursor(c);
    QVERIFY(!editor.formatState().m_inCodeBlock);
  }

  // Round-trip through toHtml() -> setHtml() preserves all languages including multiword ANSI C89.
  const QString exported = editor.toHtml();
  QVERIFY(exported.contains(QStringLiteral("language-cpp")));
  QVERIFY(exported.contains(QStringLiteral("language-ANSI_20C89")));

  VRichTextEditor reloaded;
  reloaded.setHtml(exported);
  QCOMPARE(reloaded.document()->blockCount(), 6);
  for (int i = 0; i < 3; ++i) {
    QTextCursor c(reloaded.document()->findBlockByNumber(i));
    reloaded.getTextEdit()->setTextCursor(c);
    QVERIFY(reloaded.formatState().m_inCodeBlock);
    QCOMPARE(reloaded.formatState().m_codeBlockLanguage, QStringLiteral("cpp"));
  }
  {
    QTextCursor c(reloaded.document()->findBlockByNumber(3));
    reloaded.getTextEdit()->setTextCursor(c);
    QVERIFY(reloaded.formatState().m_inCodeBlock);
    QCOMPARE(reloaded.formatState().m_codeBlockLanguage, QStringLiteral("ANSI C89"));
  }
  {
    QTextCursor c(reloaded.document()->findBlockByNumber(4));
    reloaded.getTextEdit()->setTextCursor(c);
    QVERIFY(reloaded.formatState().m_inCodeBlock);
    QVERIFY(reloaded.formatState().m_codeBlockLanguage.isEmpty());
  }
  {
    QTextCursor c(reloaded.document()->findBlockByNumber(5));
    reloaded.getTextEdit()->setTextCursor(c);
    QVERIFY(!reloaded.formatState().m_inCodeBlock);
  }
}

void TestRichTextEditor::testPreVsNonPreAndHighIndentCollisionPreservation() {
  // Adjacent identical-text non-<pre> preformatted paragraph + labelled <pre>,
  // plus high-indent, fractional-indent, and max-int-indent ordinary paragraphs.
  const QString input =
      QStringLiteral("<p style=\"white-space:pre\">x</p>"
                     "<pre class=\"language-python\">x</pre>"
                     "<p style=\"text-indent: 1000001px\">int collision</p>"
                     "<p style=\"text-indent: 1000001.0000001px\">frac collision</p>"
                     "<p style=\"text-indent: 2147483647px\">huge indent</p>");

  VRichTextEditor editor;
  editor.setHtml(input);

  auto checkBlocks = [](VRichTextEditor &ed, const char *stage) {
    auto *doc = ed.document();
    QCOMPARE(doc->blockCount(), 5);
    // Block 0: <p style="white-space:pre">x</p> is NOT a code block.
    ed.getTextEdit()->setTextCursor(QTextCursor(doc->findBlockByNumber(0)));
    QVERIFY2(!ed.formatState().m_inCodeBlock, stage);
    QCOMPARE(doc->findBlockByNumber(0).text(), QStringLiteral("x"));

    // Block 1: <pre class="language-python">x</pre> IS a python code block.
    ed.getTextEdit()->setTextCursor(QTextCursor(doc->findBlockByNumber(1)));
    QVERIFY2(ed.formatState().m_inCodeBlock,
             qPrintable(QStringLiteral("%1 html=%2").arg(stage, ed.toHtml())));
    QCOMPARE(ed.formatState().m_codeBlockLanguage, QStringLiteral("python"));
    // Blocks 2..4: ordinary high/fractional/huge-indent paragraphs remain non-code and keep indent.
    for (int i = 2; i <= 4; ++i) {
      ed.getTextEdit()->setTextCursor(QTextCursor(doc->findBlockByNumber(i)));
      QVERIFY2(!ed.formatState().m_inCodeBlock, stage);
      const qreal indent = doc->findBlockByNumber(i).blockFormat().textIndent();
      QVERIFY2(indent > 1000000.0, qPrintable(QStringLiteral("%1 block %2 indent=%3 html=%4")
                                                  .arg(stage)
                                                  .arg(i)
                                                  .arg(indent)
                                                  .arg(ed.toHtml())));
    }
  };

  checkBlocks(editor, "initial");

  // Two consecutive save/reload cycles must preserve negative identity on block 0.
  const QString html1 = editor.toHtml();
  VRichTextEditor cycle1;
  cycle1.setHtml(html1);
  checkBlocks(cycle1, "cycle1");

  const QString html2 = cycle1.toHtml();
  QVERIFY2(html2.contains(QStringLiteral("<pre")),
           qPrintable(QStringLiteral("html1=%1\nhtml2=%2").arg(html1, html2)));
  VRichTextEditor cycle2;
  cycle2.setHtml(html2);
  checkBlocks(cycle2, "cycle2");
}

void TestRichTextEditor::testBlockquoteTopologyAndNegativeIdentity() {
  // Compare nested <blockquote><p>x</p></blockquote> block count & text against raw QTextDocument.
  const QString bqHtml =
      QStringLiteral("<blockquote><p>quoted</p></blockquote>"
                     "<p style=\"margin-left:24px; margin-right:24px;\">styled non-quote</p>");
  QTextDocument baseline;
  baseline.setHtml(bqHtml);

  VRichTextEditor editor;
  editor.setHtml(bqHtml);
  QCOMPARE(editor.document()->blockCount(), baseline.blockCount());
  QCOMPARE(editor.document()->toPlainText(), baseline.toPlainText());

  // Block 0 is blockquote; block 1 is visually similar but NOT a blockquote.
  editor.getTextEdit()->setTextCursor(QTextCursor(editor.document()->findBlockByNumber(0)));
  QVERIFY(editor.formatState().m_inBlockquote);
  editor.getTextEdit()->setTextCursor(QTextCursor(editor.document()->findBlockByNumber(1)));
  QVERIFY(!editor.formatState().m_inBlockquote);

  // Round-trip preserves both positive and negative blockquote identity.
  const QString exported = editor.toHtml();
  VRichTextEditor reloaded;
  reloaded.setHtml(exported);
  reloaded.getTextEdit()->setTextCursor(QTextCursor(reloaded.document()->findBlockByNumber(0)));
  QVERIFY(reloaded.formatState().m_inBlockquote);
  reloaded.toggleBlockquote();
  QVERIFY(!reloaded.formatState().m_inBlockquote);

  reloaded.getTextEdit()->setTextCursor(QTextCursor(reloaded.document()->findBlockByNumber(1)));
  QVERIFY(!reloaded.formatState().m_inBlockquote);
}

void TestRichTextEditor::testInlineCodeDescendantsFontShorthandAndNegativeIdentity() {
  const QString html = QStringLiteral(
      "<p><code>a<span title=\"help\">b</span><font face=\"Arial\">c</font>"
      "<span style=\"font: 12pt Arial\">d</span>e</code> "
      "<span style=\"font-family:'Courier New'; background-color:#f2f3f5;\">notcode</span></p>");

  VRichTextEditor editor;
  editor.setHtml(html);
  auto *doc = editor.document();

  // Every char in "abcde" (positions 0..4) must have inline-code identity.
  for (int pos = 0; pos < 5; ++pos) {
    QTextCursor c(doc);
    c.setPosition(pos + 1);
    editor.getTextEdit()->setTextCursor(c);
    QVERIFY2(editor.formatState().m_inlineCode, qPrintable(QStringLiteral("pos %1").arg(pos)));
  }
  // 'b' retains tooltip "help".
  {
    QTextCursor c(doc);
    c.setPosition(2);
    QCOMPARE(c.charFormat().toolTip(), QStringLiteral("help"));
  }
  // 'd' retains Arial and 12pt without any sentinel family.
  {
    QTextCursor c(doc);
    c.setPosition(4);
    const auto fams = c.charFormat().fontFamilies().toStringList();
    QVERIFY(fams.contains(QStringLiteral("Arial")));
    for (const auto &f : fams) {
      QVERIFY(!f.startsWith(QStringLiteral("__vte_")));
    }
    QCOMPARE(c.charFormat().fontPointSize(), 12.0);
  }
  // "notcode" (visually monospace + bg) must NOT be classified as inline code.
  {
    const int idx = doc->toPlainText().indexOf(QStringLiteral("notcode"));
    QVERIFY(idx > 0);
    QTextCursor c(doc);
    c.setPosition(idx + 2);
    editor.getTextEdit()->setTextCursor(c);
    QVERIFY(!editor.formatState().m_inlineCode);
  }

  // Round-trip preserves inline code and allows toggling off.
  const QString exported = editor.toHtml();
  VRichTextEditor reloaded;
  reloaded.setHtml(exported);
  QTextCursor rc(reloaded.document());
  rc.setPosition(1);
  reloaded.getTextEdit()->setTextCursor(rc);
  QVERIFY(reloaded.formatState().m_inlineCode);

  rc.setPosition(0);
  rc.setPosition(5, QTextCursor::KeepAnchor);
  reloaded.getTextEdit()->setTextCursor(rc);
  reloaded.toggleInlineCode();
  rc.setPosition(1);
  reloaded.getTextEdit()->setTextCursor(rc);
  QVERIFY(!reloaded.formatState().m_inlineCode);
}

void TestRichTextEditor::testZoomAndExplicitFontSizeRoundTrip() {
  VRichTextEditor editor;
  const int basePt = editor.baseEditorFontPointSize();
  editor.setHtml(QStringLiteral("<p>ordinary pinned</p>"));
  auto *edit = editor.getTextEdit();
  auto *doc = editor.document();

  // Explicitly set "pinned" to the EXACT current default font size (otherwise needs no CSS span).
  QTextCursor c(doc);
  c.setPosition(9);
  c.setPosition(15, QTextCursor::KeepAnchor);
  edit->setTextCursor(c);
  editor.setFontPointSize(basePt);

  // Save & reload.
  const QString exported = editor.toHtml();
  VRichTextEditor reloaded;
  reloaded.setHtml(exported);
  reloaded.zoom(4);
  QCOMPARE(reloaded.zoomDelta(), 4);
  QCOMPARE(reloaded.editorFontPointSize(), reloaded.baseEditorFontPointSize() + 4);

  // Ordinary text follows zoomed defaultFont(); explicit span stays pinned at basePt.
  QTextCursor ordCur(reloaded.document());
  ordCur.setPosition(2);
  QVERIFY(!ordCur.charFormat().hasProperty(QTextFormat::FontPointSize));
  QCOMPARE(reloaded.document()->defaultFont().pointSize(), reloaded.baseEditorFontPointSize() + 4);

  QTextCursor pinCur(reloaded.document());
  pinCur.setPosition(11);
  QVERIFY(pinCur.charFormat().hasProperty(QTextFormat::FontPointSize));
  QCOMPARE(qRound(pinCur.charFormat().fontPointSize()), basePt);
}

void TestRichTextEditor::testCodeBlockMultilineHighlightingAndThemeSwitch() {
  VRichTextEditor editor;
  editor.setHtml(
      QStringLiteral("<pre class=\"language-cpp\">int a = 1;\nint b = 2;\nint c = 3;</pre>"));
  QCoreApplication::processEvents();

  auto *doc = editor.document();
  const QTextBlock line1 = doc->findBlockByNumber(1);
  const auto beforeFormats = line1.layout()->formats();
  QVERIFY(!beforeFormats.isEmpty());

  // Insert multiline comment opener "/* " at start of line 0 -> line 1 must update to comment
  // style.
  QTextCursor c(doc);
  c.setPosition(0);
  c.insertText(QStringLiteral("/* "));
  QCoreApplication::processEvents();

  const auto commentedFormats = doc->findBlockByNumber(1).layout()->formats();
  QVERIFY(!commentedFormats.isEmpty());
  QVERIFY(commentedFormats != beforeFormats);

  // Remove "/* " -> line 1 returns to code style.
  c.setPosition(0);
  c.setPosition(3, QTextCursor::KeepAnchor);
  c.removeSelectedText();
  QCoreApplication::processEvents();
  QCOMPARE(doc->findBlockByNumber(1).layout()->formats(), beforeFormats);

  // Theme switch updates displayed formats without mutating source text or undo/dirty state.
  const QString htmlBeforeTheme = editor.toHtml();
  auto cfg = QSharedPointer<RichTextEditorConfig>::create(editor.getConfig());
  cfg->m_syntaxTheme = QStringLiteral("Breeze Dark");
  editor.setConfig(cfg);
  QCoreApplication::processEvents();
  const auto darkFormats = doc->findBlockByNumber(1).layout()->formats();
  QVERIFY(!darkFormats.isEmpty());
  QVERIFY(darkFormats != beforeFormats);
  QCOMPARE(editor.toHtml(), htmlBeforeTheme);
}

void TestRichTextEditor::testCodeBlockPendingRehighlightSurvivesDeletionAndMultiGroupEdits() {
  VRichTextEditor editor;
  editor.setHtml(QStringLiteral("<p>header</p>"
                                "<pre class=\"language-cpp\">int a = 1;\nint b = 2;</pre>"
                                "<p>middle</p>"
                                "<pre class=\"language-cpp\">int c = 3;\nint d = 4;</pre>"));
  QCoreApplication::processEvents();

  auto *doc = editor.document();
  const auto origB = doc->findBlockByNumber(2).layout()->formats();
  const auto origD = doc->findBlockByNumber(5).layout()->formats();

  // Edit group A (line 0 of group A), delete header paragraph, and edit group B BEFORE
  // processing queued events.
  {
    QTextCursor c(doc->findBlockByNumber(1));
    c.insertText(QStringLiteral("/* "));
  }
  {
    // Delete the header paragraph (shifts all block numbers).
    QTextCursor c(doc->findBlockByNumber(0));
    c.setPosition(doc->findBlockByNumber(1).position(), QTextCursor::KeepAnchor);
    c.removeSelectedText();
  }
  {
    // Group B is now at blocks 3 & 4.
    QTextCursor c(doc->findBlockByNumber(3));
    c.insertText(QStringLiteral("/* "));
  }

  QCoreApplication::processEvents();

  // Both second lines (now blocks 1 and 4) must reflect multiline comment highlighting.
  QVERIFY(doc->findBlockByNumber(1).layout()->formats() != origB);
  QVERIFY(doc->findBlockByNumber(4).layout()->formats() != origD);
}

void TestRichTextEditor::testSpellCheckNonDestructiveAndSkipsInlineCode() {
  auto paras = QSharedPointer<TextEditorParameters>::create();
  paras->m_spellCheckEnabled = true;
  VRichTextEditor editor(nullptr, paras);
  editor.setHtml(QStringLiteral("<p>helllo <code>wrldd</code></p>"));
  QCoreApplication::processEvents();

  QVERIFY(!editor.isModified());
  QVERIFY(editor.isSpellCheckEnabled());

  // Toggle spell check state via public API and verify signal.
  QSignalSpy spy(&editor, &VRichTextEditor::spellCheckStateChanged);
  editor.setSpellCheckEnabled(false);
  QCOMPARE(spy.count(), 1);
  QVERIFY(!editor.isSpellCheckEnabled());
  editor.setSpellCheckEnabled(true);
  QCOMPARE(spy.count(), 2);
  QVERIFY(!editor.isModified());
}

void TestRichTextEditor::testFindReplaceAndRegex() {
  VRichTextEditor editor;
  editor.setHtml(QStringLiteral("<p>foo 12 bar 34 foo 56</p>"));

  // With cursor at pos 0, findText skips the match at cursor and jumps to index 1;
  // passing currentMatchLine = 0 selects index 0.
  const auto found = editor.findText(QStringList{QStringLiteral("foo")}, FindFlag::None, 0, -1, 0);
  QCOMPARE(found.m_totalMatches, 2);
  QCOMPARE(found.m_currentMatchIndex, 0);

  const auto repOne =
      editor.replaceText(QStringLiteral("foo"), FindFlag::None, QStringLiteral("baz"));
  QCOMPARE(repOne.m_totalMatches, 1);
  QVERIFY(editor.document()->toPlainText().startsWith(QStringLiteral("baz 12")));

  const auto repAll = editor.replaceAll(QStringLiteral("(\\d+)"), FindFlag::RegularExpression,
                                        QStringLiteral("[\\1]"));
  QCOMPARE(repAll.m_totalMatches, 3);
  QCOMPARE(editor.document()->toPlainText(), QStringLiteral("baz [12] bar [34] foo [56]"));
}

void TestRichTextEditor::testLineSpacingLoadOnlyPreservesUndoRedo() {
  auto cfg = QSharedPointer<RichTextEditorConfig>::create();
  cfg->m_lineSpacing = 1.5;
  VRichTextEditor editor(cfg);
  editor.setHtml(QStringLiteral("<p>line one</p>"));
  auto *doc = editor.document();

  // Fresh load applied 1.5x line spacing without polluting undo or modified state.
  QCOMPARE(doc->firstBlock().blockFormat().lineHeight(), 150.0);
  QVERIFY(!doc->isUndoAvailable());
  QVERIFY(!editor.isModified());

  // Perform a user edit so undo history exists.
  editor.insertText(QStringLiteral("edit "));
  QVERIFY(doc->isUndoAvailable());
  QVERIFY(editor.isModified());

  // Live setConfig() with new lineSpacing must NOT touch undo/redo or block format.
  auto cfg2 = QSharedPointer<RichTextEditorConfig>::create(*cfg);
  cfg2->m_lineSpacing = 2.0;
  editor.setConfig(cfg2);
  QCOMPARE(doc->firstBlock().blockFormat().lineHeight(), 150.0);
  QVERIFY(doc->isUndoAvailable());

  // Undo user edit -> redo-only history exists; live setConfig() still preserves redo stack.
  doc->undo();
  QVERIFY(!doc->isUndoAvailable());
  QVERIFY(doc->isRedoAvailable());
  auto cfg3 = QSharedPointer<RichTextEditorConfig>::create(*cfg2);
  cfg3->m_lineSpacing = 2.2;
  editor.setConfig(cfg3);
  QCOMPARE(doc->firstBlock().blockFormat().lineHeight(), 150.0);
  QVERIFY(doc->isRedoAvailable());

  // Redo still replays only the user edit.
  doc->redo();
  QVERIFY(doc->toPlainText().contains(QStringLiteral("edit ")));

  // Deferred lineSpacing takes effect on next setHtml().
  editor.setHtml(QStringLiteral("<p>reloaded</p>"));
  QCOMPARE(doc->firstBlock().blockFormat().lineHeight(), 220.0);
  QVERIFY(!doc->isUndoAvailable());
  QVERIFY(!editor.isModified());
}

void TestRichTextEditor::testImplReviewRegressions() {
  // 1. Blocker 1: removing the last row of a 1-row table must not dereference a deleted table.
  {
    VRichTextEditor editor;
    editor.insertTable(1, 2);
    QVERIFY(editor.isInTable());
    editor.removeTableRow();
    QVERIFY(!editor.isInTable());
  }

  // 2. Blocker 2: inline-code / link removal preserves unrelated bold/italic/color;
  //    code-block conversion strips custom inline styling (restorable via Undo).
  {
    VRichTextEditor editor;
    editor.setHtml(QStringLiteral("<p><b>bold</b> and <i>italic</i></p>"));
    auto *edit = editor.getTextEdit();
    auto *doc = editor.document();
    QTextCursor c(doc);
    c.select(QTextCursor::Document);
    edit->setTextCursor(c);

    // Apply then remove inline code over mixed bold + italic selection.
    editor.toggleInlineCode();
    editor.toggleInlineCode();
    c.setPosition(2);
    QVERIFY(c.charFormat().fontWeight() >= QFont::Bold);
    QVERIFY(!c.charFormat().fontItalic());
    c.setPosition(11);
    QVERIFY(c.charFormat().fontItalic());
    QVERIFY(c.charFormat().fontWeight() < QFont::Bold);

    // Apply then remove link over mixed bold + italic selection.
    c.select(QTextCursor::Document);
    edit->setTextCursor(c);
    editor.insertOrUpdateLink(QStringLiteral("https://example.com"));
    c.setPosition(2);
    QVERIFY(c.charFormat().fontWeight() >= QFont::Bold);
    c.setPosition(11);
    QVERIFY(c.charFormat().fontItalic());

    c.select(QTextCursor::Document);
    edit->setTextCursor(c);
    editor.removeLink();
    c.setPosition(2);
    QVERIFY(c.charFormat().fontWeight() >= QFont::Bold);
    c.setPosition(11);
    QVERIFY(c.charFormat().fontItalic());

    // Toggle code block on strips bold + italic; toggling off keeps clean plain text,
    // while undoing both steps restores the original bold + italic.
    c.select(QTextCursor::Document);
    edit->setTextCursor(c);
    editor.toggleCodeBlock(QStringLiteral("cpp"));
    c.setPosition(2);
    QVERIFY(c.charFormat().fontWeight() < QFont::Bold);
    c.setPosition(11);
    QVERIFY(!c.charFormat().fontItalic());

    editor.toggleCodeBlock();
    c.setPosition(2);
    QVERIFY(c.charFormat().fontWeight() < QFont::Bold);
    c.setPosition(11);
    QVERIFY(!c.charFormat().fontItalic());

    edit->undo();
    edit->undo();
    c.setPosition(2);
    QVERIFY(c.charFormat().fontWeight() >= QFont::Bold);
    c.setPosition(11);
    QVERIFY(c.charFormat().fontItalic());
  }

  // 3. Blocker 3: multiline highlighting with identical token offsets/indices ("int\nint").
  {
    VRichTextEditor editor;
    editor.setHtml(QStringLiteral("<pre class=\"language-cpp\">int\nint</pre>"));
    QCoreApplication::processEvents();
    auto *doc = editor.document();
    const auto beforeLine1 = doc->findBlockByNumber(1).layout()->formats();
    QVERIFY(!beforeLine1.isEmpty());

    QTextCursor c(doc);
    c.setPosition(0);
    c.insertText(QStringLiteral("/* "));
    QCoreApplication::processEvents();
    const auto afterLine1 = doc->findBlockByNumber(1).layout()->formats();
    QVERIFY(!afterLine1.isEmpty());
    QVERIFY(afterLine1 != beforeLine1);
  }

  // 4. Blocker 4: font family with quotes, ampersands, and angle brackets safely escaped on export.
  {
    VRichTextEditor editor;
    editor.setHtml(QStringLiteral("<p>sample</p>"));
    QTextCursor c(editor.document());
    c.select(QTextCursor::Document);
    editor.getTextEdit()->setTextCursor(c);
    editor.setFontFamily(QStringLiteral("A'B\"<>&"));
    editor.setFontPointSize(editor.baseEditorFontPointSize());
    const QString html = editor.toHtml();
    QVERIFY(!html.contains(QStringLiteral("A'B\"<>&")));
    QVERIFY(html.contains(QStringLiteral("&quot;")));
    QVERIFY(html.contains(QStringLiteral("&lt;")));
    QVERIFY(html.contains(QStringLiteral("&amp;")));
  }

  // 5. Blocker 5: quoted code block survives repeated save/reload cycles.
  {
    VRichTextEditor editor;
    editor.setHtml(QStringLiteral("<p>code line</p>"));
    editor.toggleCodeBlock(QStringLiteral("cpp"));
    editor.toggleBlockquote();
    QVERIFY(editor.formatState().m_inCodeBlock);
    QVERIFY(editor.formatState().m_inBlockquote);
    QCOMPARE(editor.formatState().m_codeBlockLanguage, QStringLiteral("cpp"));

    const QString h1 = editor.toHtml();
    VRichTextEditor r1;
    r1.setHtml(h1);
    QVERIFY(r1.formatState().m_inCodeBlock);
    QVERIFY(r1.formatState().m_inBlockquote);
    QCOMPARE(r1.formatState().m_codeBlockLanguage, QStringLiteral("cpp"));

    const QString h2 = r1.toHtml();
    VRichTextEditor r2;
    r2.setHtml(h2);
    QVERIFY(r2.formatState().m_inCodeBlock);
    QVERIFY(r2.formatState().m_inBlockquote);
    QCOMPARE(r2.formatState().m_codeBlockLanguage, QStringLiteral("cpp"));
  }

  // 6. Blocker 6: setCodeBlockLanguage respects group boundaries & skips non-code blocks.
  {
    VRichTextEditor editor;
    editor.setHtml(QStringLiteral("<pre class=\"language-cpp\">a\nb</pre>"
                                  "<pre class=\"language-python\">c</pre>"
                                  "<p>plain</p>"));
    auto *doc = editor.document();
    editor.getTextEdit()->setTextCursor(QTextCursor(doc->findBlockByNumber(0)));
    editor.setCodeBlockLanguage(QStringLiteral("rust"));

    // C++ group (blocks 0, 1) becomes rust; adjacent Python group (block 2) stays python.
    editor.getTextEdit()->setTextCursor(QTextCursor(doc->findBlockByNumber(0)));
    QCOMPARE(editor.formatState().m_codeBlockLanguage, QStringLiteral("rust"));
    editor.getTextEdit()->setTextCursor(QTextCursor(doc->findBlockByNumber(1)));
    QCOMPARE(editor.formatState().m_codeBlockLanguage, QStringLiteral("rust"));
    editor.getTextEdit()->setTextCursor(QTextCursor(doc->findBlockByNumber(2)));
    QCOMPARE(editor.formatState().m_codeBlockLanguage, QStringLiteral("python"));

    // Mixed selection covering python code block + plain paragraph does not turn plain into code.
    QTextCursor sel(doc);
    sel.setPosition(doc->findBlockByNumber(2).position());
    sel.setPosition(doc->findBlockByNumber(3).position() + 3, QTextCursor::KeepAnchor);
    editor.getTextEdit()->setTextCursor(sel);
    editor.setCodeBlockLanguage(QStringLiteral("go"));
    editor.getTextEdit()->setTextCursor(QTextCursor(doc->findBlockByNumber(2)));
    QCOMPARE(editor.formatState().m_codeBlockLanguage, QStringLiteral("go"));
    editor.getTextEdit()->setTextCursor(QTextCursor(doc->findBlockByNumber(3)));
    QVERIFY(!editor.formatState().m_inCodeBlock);
  }

  // 7. Link hover & read-only click activation signals.
  {
    VRichTextEditor editor;
    editor.resize(400, 200);
    editor.setHtml(QStringLiteral("<p><a href=\"https://vnote.fun\">VNote</a></p>"));
    editor.setReadOnly(true);
    editor.show();
    QVERIFY(QTest::qWaitForWindowExposed(&editor));

    QSignalSpy hoverSpy(&editor, &VRichTextEditor::linkHovered);
    QSignalSpy activateSpy(&editor, &VRichTextEditor::linkActivated);

    QTextCursor c(editor.document());
    c.setPosition(2);
    const QPoint pt = editor.getTextEdit()->cursorRect(c).center();
    QMouseEvent moveEv(QEvent::MouseMove, QPointF(pt),
                       QPointF(editor.getTextEdit()->viewport()->mapToGlobal(pt)), Qt::NoButton,
                       Qt::NoButton, Qt::NoModifier);
    QCoreApplication::sendEvent(editor.getTextEdit()->viewport(), &moveEv);
    QTest::mouseClick(editor.getTextEdit()->viewport(), Qt::LeftButton, Qt::NoModifier, pt);

    QVERIFY(hoverSpy.count() >= 1);
    QCOMPARE(hoverSpy.takeFirst().at(0).toString(), QStringLiteral("https://vnote.fun"));
    QCOMPARE(activateSpy.count(), 1);
    QCOMPARE(activateSpy.takeFirst().at(0).toString(), QStringLiteral("https://vnote.fun"));
  }

  // 8. Code block inserted inside a list item detaches bullet while keeping list indent &
  // numbering.
  {
    VRichTextEditor editor;
    editor.setHtml(
        QStringLiteral("<ol><li>first</li><li>second</li><li>code</li><li>third</li></ol>"));
    auto *doc = editor.document();
    QTextList *origList = doc->findBlockByNumber(0).textList();
    QVERIFY(origList != nullptr);
    const int listIndent = origList->format().indent();

    editor.getTextEdit()->setTextCursor(QTextCursor(doc->findBlockByNumber(2)));
    editor.toggleCodeBlock(QStringLiteral("cpp"));

    const QTextBlock codeBlk = doc->findBlockByNumber(2);
    QVERIFY(codeBlk.textList() == nullptr);
    QCOMPARE(codeBlk.blockFormat().indent(), listIndent);
    // Single-line code block reserves default theme margin (8px) + padding (8px) = 16px.
    QCOMPARE(codeBlk.blockFormat().topMargin(), 16.0);
    QCOMPARE(codeBlk.blockFormat().bottomMargin(), 16.0);
    QVERIFY(editor.formatState().m_inCodeBlock);
    QCOMPARE(editor.formatState().m_codeBlockLanguage, QStringLiteral("cpp"));

    // Surrounding list items remain in the same QTextList (numbering stays continuous).
    QCOMPARE(doc->findBlockByNumber(1).textList(), origList);
    QCOMPARE(doc->findBlockByNumber(3).textList(), origList);
  }
}

void TestRichTextEditor::testThemedRichTextStylesAndCodeBlockOuterMargins() {
  const auto customTheme = Theme::createThemeFromContent(QStringLiteral(R"({
    "metadata": {"type": "vtextedit", "name": "CustomRT"},
    "editor-styles": {"Text": {}},
    "richtext-styles": {
      "CodeBlock": {
        "background-color": "#e0e8f0",
        "margin-top": 12,
        "margin-bottom": 14,
        "margin-left": 10,
        "margin-right": 16
      },
      "InlineCode": {
        "text-color": "#990000",
        "background-color": "#f5f5f5"
      },
      "Blockquote": {
        "background-color": "#faf0e6",
        "margin-top": 6,
        "margin-bottom": 6,
        "margin-left": 32,
        "margin-right": 20
      },
      "Link": {
        "text-color": "#116622",
        "underline": false
      }
    }
  })"));
  QVERIFY(customTheme);

  auto cfg = QSharedPointer<RichTextEditorConfig>::create();
  cfg->m_theme = customTheme;
  VRichTextEditor editor(cfg);
  auto *edit = editor.getTextEdit();
  auto *doc = editor.document();

  // 1. Multi-line code block via setHtml(): outer top/bottom on edges, 0 between inner lines,
  //    and adjacent different-language groups each keep their own outer margins.
  editor.setHtml(QStringLiteral("<pre class=\"language-cpp\">line0\nline1\nline2</pre>"
                                "<pre class=\"language-python\">py0\npy1</pre>"));
  QCOMPARE(doc->blockCount(), 5);
  QCOMPARE(doc->findBlockByNumber(0).blockFormat().topMargin(), 12.0);
  QCOMPARE(doc->findBlockByNumber(0).blockFormat().bottomMargin(), 0.0);
  QCOMPARE(doc->findBlockByNumber(0).blockFormat().leftMargin(), 10.0);
  QCOMPARE(doc->findBlockByNumber(0).blockFormat().rightMargin(), 16.0);
  QCOMPARE(doc->findBlockByNumber(0).blockFormat().background().color(), QColor(0xe0, 0xe8, 0xf0));

  QCOMPARE(doc->findBlockByNumber(1).blockFormat().topMargin(), 0.0);
  QCOMPARE(doc->findBlockByNumber(1).blockFormat().bottomMargin(), 0.0);

  QCOMPARE(doc->findBlockByNumber(2).blockFormat().topMargin(), 0.0);
  QCOMPARE(doc->findBlockByNumber(2).blockFormat().bottomMargin(), 14.0);

  // Adjacent Python group has its own top/bottom outer margins.
  QCOMPARE(doc->findBlockByNumber(3).blockFormat().topMargin(), 12.0);
  QCOMPARE(doc->findBlockByNumber(3).blockFormat().bottomMargin(), 0.0);
  QCOMPARE(doc->findBlockByNumber(4).blockFormat().topMargin(), 0.0);
  QCOMPARE(doc->findBlockByNumber(4).blockFormat().bottomMargin(), 14.0);

  // 2. Joining adjacent groups via setCodeBlockLanguage() collapses their facing margins to 0.
  edit->setTextCursor(QTextCursor(doc->findBlockByNumber(3)));
  editor.setCodeBlockLanguage(QStringLiteral("cpp"));
  QCOMPARE(doc->findBlockByNumber(2).blockFormat().bottomMargin(), 0.0);
  QCOMPARE(doc->findBlockByNumber(3).blockFormat().topMargin(), 0.0);
  QCOMPARE(doc->findBlockByNumber(4).blockFormat().bottomMargin(), 14.0);

  // 3. Clearing formatting on a middle line splits into two groups with fresh outer edges.
  edit->setTextCursor(QTextCursor(doc->findBlockByNumber(2)));
  editor.clearFormatting();
  QCOMPARE(doc->findBlockByNumber(1).blockFormat().bottomMargin(), 14.0);
  QVERIFY(!doc->findBlockByNumber(2).blockFormat().hasProperty(QTextFormat::BlockTopMargin));
  QVERIFY(!doc->findBlockByNumber(2).blockFormat().hasProperty(QTextFormat::BlockBottomMargin));
  QCOMPARE(doc->findBlockByNumber(3).blockFormat().topMargin(), 12.0);

  // Single undo restores the merged group and margins.
  edit->undo();
  QCOMPARE(doc->findBlockByNumber(1).blockFormat().bottomMargin(), 0.0);
  QCOMPARE(doc->findBlockByNumber(3).blockFormat().topMargin(), 0.0);

  // 4. Multiline insertion inside a code block normalizes margins in the same undo step.
  {
    QTextCursor c(doc->findBlockByNumber(4));
    c.movePosition(QTextCursor::EndOfBlock);
    edit->setTextCursor(c);
    editor.insertText(QStringLiteral("\nappended"));
    QCOMPARE(doc->blockCount(), 6);
    QCOMPARE(doc->findBlockByNumber(4).blockFormat().bottomMargin(), 0.0);
    QCOMPARE(doc->findBlockByNumber(5).blockFormat().topMargin(), 0.0);
    QCOMPARE(doc->findBlockByNumber(5).blockFormat().bottomMargin(), 14.0);

    edit->undo();
    QCOMPARE(doc->blockCount(), 5);
    QCOMPARE(doc->findBlockByNumber(4).blockFormat().bottomMargin(), 14.0);
  }

  // 5. Themed InlineCode, Blockquote, and Link apply and cleanly remove theme-owned properties.
  editor.setHtml(QStringLiteral("<p>hello world</p>"));
  QTextCursor sel(doc);
  sel.setPosition(0);
  sel.setPosition(5, QTextCursor::KeepAnchor);
  edit->setTextCursor(sel);
  editor.toggleInlineCode();
  QCOMPARE(editor.formatState().m_textColor, QColor(0x99, 0x00, 0x00));
  QCOMPARE(editor.formatState().m_backgroundColor, QColor(0xf5, 0xf5, 0xf5));
  editor.toggleInlineCode();
  QVERIFY(!editor.formatState().m_inlineCode);
  QVERIFY(!editor.formatState().m_textColor.isValid());
  QVERIFY(!editor.formatState().m_backgroundColor.isValid());

  editor.toggleBlockquote();
  QCOMPARE(doc->firstBlock().blockFormat().leftMargin(), 32.0);
  QCOMPARE(doc->firstBlock().blockFormat().rightMargin(), 20.0);
  QCOMPARE(doc->firstBlock().blockFormat().topMargin(), 6.0);
  QCOMPARE(doc->firstBlock().blockFormat().bottomMargin(), 6.0);
  QCOMPARE(doc->firstBlock().blockFormat().background().color(), QColor(0xfa, 0xf0, 0xe6));
  editor.toggleBlockquote();
  QCOMPARE(doc->firstBlock().blockFormat().leftMargin(), 0.0);
  QVERIFY(!doc->firstBlock().blockFormat().hasProperty(QTextFormat::BackgroundBrush));

  sel.setPosition(6);
  sel.setPosition(11, QTextCursor::KeepAnchor);
  edit->setTextCursor(sel);
  editor.insertOrUpdateLink(QStringLiteral("https://example.com"));
  sel.setPosition(8);
  edit->setTextCursor(sel);
  QCOMPARE(editor.formatState().m_textColor, QColor(0x11, 0x66, 0x22));
  QVERIFY(!editor.formatState().m_underline);

  // 6. Blocker 1: same-block-count multiline replacement inside a code block still normalizes
  //    outer/inner margins and preserves Undo/Redo.
  {
    editor.setHtml(QStringLiteral("<pre class=\"language-cpp\">a\nb</pre>"));
    QTextCursor c(doc);
    c.select(QTextCursor::Document);
    edit->setTextCursor(c);
    editor.insertText(QStringLiteral("x\ny"));
    QCOMPARE(doc->blockCount(), 2);
    QCOMPARE(doc->findBlockByNumber(0).blockFormat().topMargin(), 12.0);
    QCOMPARE(doc->findBlockByNumber(0).blockFormat().bottomMargin(), 0.0);
    QCOMPARE(doc->findBlockByNumber(1).blockFormat().topMargin(), 0.0);
    QCOMPARE(doc->findBlockByNumber(1).blockFormat().bottomMargin(), 14.0);

    edit->undo();
    QCOMPARE(doc->toPlainText(), QStringLiteral("a\nb"));
    QCOMPARE(doc->findBlockByNumber(0).blockFormat().topMargin(), 12.0);
    QCOMPARE(doc->findBlockByNumber(1).blockFormat().bottomMargin(), 14.0);

    edit->redo();
    QCOMPARE(doc->toPlainText(), QStringLiteral("x\ny"));
    QCOMPARE(doc->findBlockByNumber(0).blockFormat().topMargin(), 12.0);
    QCOMPARE(doc->findBlockByNumber(1).blockFormat().bottomMargin(), 14.0);
  }

  // 7. Blocker 2: switching themes with different code-block margins and then calling Undo
  //    must NOT discard the Redo stack.
  {
    editor.setHtml(QStringLiteral("<pre class=\"language-cpp\">line0</pre>"));
    QTextCursor c(doc->firstBlock());
    c.movePosition(QTextCursor::EndOfBlock);
    edit->setTextCursor(c);
    editor.insertText(QStringLiteral("\nline1"));
    QVERIFY(doc->isUndoAvailable());

    const auto themeB = Theme::createThemeFromContent(QStringLiteral(R"({
      "metadata": {"type": "vtextedit", "name": "ThemeB"},
      "editor-styles": {"Text": {}},
      "richtext-styles": {
        "CodeBlock": {"margin-top": 25, "margin-bottom": 30}
      }
    })"));
    QVERIFY(themeB);
    auto cfgB = QSharedPointer<RichTextEditorConfig>::create(editor.getConfig());
    cfgB->m_theme = themeB;
    editor.setConfig(cfgB);

    edit->undo();
    QVERIFY(doc->isRedoAvailable());
    QCOMPARE(doc->blockCount(), 1);
    QCOMPARE(doc->firstBlock().blockFormat().topMargin(), 12.0);
    QCOMPARE(doc->firstBlock().blockFormat().bottomMargin(), 14.0);

    edit->redo();
    QCOMPARE(doc->blockCount(), 2);
  }

  // 8. Blockers 3 & 4: full Format font/size/color properties apply both via commands and HTML
  //    import (without overriding explicitly authored HTML properties).
  {
    const auto fullTheme = Theme::createThemeFromContent(QStringLiteral(R"({
      "metadata": {"type": "vtextedit", "name": "FullRT"},
      "editor-styles": {"Text": {}},
      "richtext-styles": {
        "CodeBlock": {
          "text-color": "#123456",
          "background-color": "#eef2f5",
          "font-size": 10,
          "margin": 9
        },
        "InlineCode": {
          "text-color": "#881122",
          "background-color": "#f0f0f0",
          "font-size": 10
        },
        "Blockquote": {
          "text-color": "#556677",
          "italic": true,
          "font-size": 13,
          "margin-left": 28,
          "margin-right": 28
        },
        "Link": {
          "text-color": "#224488",
          "background-color": "#ffffcc",
          "bold": true,
          "underline": false
        }
      }
    })"));
    QVERIFY(fullTheme);
    auto fullCfg = QSharedPointer<RichTextEditorConfig>::create();
    fullCfg->m_theme = fullTheme;
    VRichTextEditor ed(fullCfg);
    auto *d = ed.document();

    // Import unstyled HTML -> receives Theme::CodeBlock, Blockquote, InlineCode, Link properties.
    ed.setHtml(QStringLiteral("<pre class=\"language-cpp\">code</pre>"
                              "<blockquote><p>quote</p></blockquote>"
                              "<p><code>ic</code> <a href=\"https://vnote.fun\">lnk</a> "
                              "<code style=\"color:#00aa00;\">authored</code></p>"));

    // CodeBlock: text-color & font-size from theme.
    {
      QTextCursor c(d->findBlockByNumber(0));
      c.setPosition(d->findBlockByNumber(0).position() + 1);
      QCOMPARE(c.charFormat().foreground().color(), QColor(0x12, 0x34, 0x56));
      QCOMPARE(c.charFormat().fontPointSize(), 10.0);
    }
    // Blockquote: text-color, italic, font-size from theme.
    {
      QTextCursor c(d->findBlockByNumber(1));
      QCOMPARE(d->findBlockByNumber(1).blockFormat().leftMargin(), 28.0);
      QCOMPARE(d->findBlockByNumber(1).blockFormat().rightMargin(), 28.0);
      c.setPosition(d->findBlockByNumber(1).position() + 1);
      QCOMPARE(c.charFormat().foreground().color(), QColor(0x55, 0x66, 0x77));
      QVERIFY(c.charFormat().fontItalic());
      QCOMPARE(c.charFormat().fontPointSize(), 13.0);
    }
    // InlineCode & Link: theme colors/bg/bold override Qt's <a href> blue; authored color wins.
    {
      const int p2 = d->findBlockByNumber(2).position();
      QTextCursor c(d);
      c.setPosition(p2 + 1);
      QCOMPARE(c.charFormat().foreground().color(), QColor(0x88, 0x11, 0x22));
      QCOMPARE(c.charFormat().background().color(), QColor(0xf0, 0xf0, 0xf0));
      QCOMPARE(c.charFormat().fontPointSize(), 10.0);

      // Link: theme foreground (#224488), bold, background, and underline:false override Qt
      // default.
      const int lnkIdx = d->findBlockByNumber(2).text().indexOf(QStringLiteral("lnk"));
      c.setPosition(p2 + lnkIdx + 1);
      QCOMPARE(c.charFormat().foreground().color(), QColor(0x22, 0x44, 0x88));
      QCOMPARE(c.charFormat().background().color(), QColor(0xff, 0xff, 0xcc));
      QVERIFY(c.charFormat().fontWeight() >= QFont::Bold);
      QVERIFY(!c.charFormat().fontUnderline());

      // Explicitly authored inline-code color must not be overwritten by theme.
      const int authIdx = d->findBlockByNumber(2).text().indexOf(QStringLiteral("authored"));
      c.setPosition(p2 + authIdx + 1);
      QCOMPARE(c.charFormat().foreground().color(), QColor(0x00, 0xaa, 0x00));
    }

    // Explicitly authored <pre> outer margins (both longhand & shorthand, and single-quoted
    // style attributes) survive import without being overwritten by theme.
    ed.setHtml(QStringLiteral(
        "<pre class=\"language-cpp\" style=\"margin-top:40px; margin-bottom:50px;\">x\ny</pre>"));
    QCOMPARE(d->findBlockByNumber(0).blockFormat().topMargin(), 40.0);
    QCOMPARE(d->findBlockByNumber(0).blockFormat().bottomMargin(), 0.0);
    QCOMPARE(d->findBlockByNumber(1).blockFormat().topMargin(), 0.0);
    QCOMPARE(d->findBlockByNumber(1).blockFormat().bottomMargin(), 50.0);

    ed.setHtml(QStringLiteral(
        "<pre class=\"language-cpp\" style='margin:40px 0 50px; color:#00aa00;'>x\ny</pre>"));
    QCOMPARE(d->findBlockByNumber(0).blockFormat().topMargin(), 40.0);
    QCOMPARE(d->findBlockByNumber(0).blockFormat().bottomMargin(), 0.0);
    QCOMPARE(d->findBlockByNumber(1).blockFormat().topMargin(), 0.0);
    QCOMPARE(d->findBlockByNumber(1).blockFormat().bottomMargin(), 50.0);
    {
      QTextCursor c(d->findBlockByNumber(0));
      c.setPosition(1);
      QCOMPARE(c.charFormat().foreground().color(), QColor(0x00, 0xaa, 0x00));
    }

    // Author <style> rules take precedence over Theme defaultStyleSheet defaults,
    // including class-based overrides on <code> and mixed `code, span` selectors
    // (without misclassifying ordinary <span> as inline code).
    ed.setHtml(
        QStringLiteral("<html><head><style>"
                       "a { color:#00aa00; text-decoration:underline; }"
                       "code, span { font-family:serif; }"
                       ".custom { font-family:Georgia; }"
                       "</style></head>"
                       "<body><p><a href=\"https://vnote.fun\">styled</a> <code>ic</code> "
                       "<code class=\"custom\">cc</code> <span>plain</span></p></body></html>"));
    {
      QTextCursor c(d);
      c.setPosition(2);
      QCOMPARE(c.charFormat().foreground().color(), QColor(0x00, 0xaa, 0x00));
      QVERIFY(c.charFormat().fontUnderline());

      const QString txt = d->toPlainText();
      const int icPos = txt.indexOf(QStringLiteral("ic"));
      c.setPosition(icPos + 1);
      ed.getTextEdit()->setTextCursor(c);
      QVERIFY(ed.formatState().m_inlineCode);
      QCOMPARE(c.charFormat().fontFamilies().toStringList().first(), QStringLiteral("serif"));

      const int ccPos = txt.indexOf(QStringLiteral("cc"));
      c.setPosition(ccPos + 1);
      ed.getTextEdit()->setTextCursor(c);
      QVERIFY(ed.formatState().m_inlineCode);
      QCOMPARE(c.charFormat().fontFamilies().toStringList().first(), QStringLiteral("Georgia"));

      const int plainPos = txt.indexOf(QStringLiteral("plain"));
      c.setPosition(plainPos + 1);
      ed.getTextEdit()->setTextCursor(c);
      QVERIFY(!ed.formatState().m_inlineCode);
      QCOMPARE(c.charFormat().fontFamilies().toStringList().first(), QStringLiteral("serif"));
    }

    // Unquoted <pre style=margin:40px>, numeric HTML entity <pre style="margin:&#52;&#48;px">,
    // and single-quoted <code style='color:#00aa00;'> preserve identity & authored styles.
    ed.setHtml(
        QStringLiteral("<pre class=\"language-cpp\" style=margin:40px>a\nb</pre>"
                       "<pre class=\"language-python\" style=\"margin:&#52;&#48;px\">c\nd</pre>"
                       "<p><code style='color:#00aa00;'>sq</code></p>"));
    QCOMPARE(d->findBlockByNumber(0).blockFormat().topMargin(), 40.0);
    QCOMPARE(d->findBlockByNumber(0).blockFormat().bottomMargin(), 0.0);
    QCOMPARE(d->findBlockByNumber(1).blockFormat().topMargin(), 0.0);
    QCOMPARE(d->findBlockByNumber(1).blockFormat().bottomMargin(), 40.0);
    QCOMPARE(d->findBlockByNumber(2).blockFormat().topMargin(), 40.0);
    QCOMPARE(d->findBlockByNumber(2).blockFormat().bottomMargin(), 0.0);
    QCOMPARE(d->findBlockByNumber(3).blockFormat().topMargin(), 0.0);
    QCOMPARE(d->findBlockByNumber(3).blockFormat().bottomMargin(), 40.0);
    ed.getTextEdit()->setTextCursor(QTextCursor(d->findBlockByNumber(0)));
    QVERIFY(ed.formatState().m_inCodeBlock);
    QCOMPARE(ed.formatState().m_codeBlockLanguage, QStringLiteral("cpp"));
    {
      QTextCursor c(d->findBlockByNumber(4));
      c.setPosition(d->findBlockByNumber(4).position() + 1);
      ed.getTextEdit()->setTextCursor(c);
      QVERIFY(ed.formatState().m_inlineCode);
      QCOMPARE(c.charFormat().foreground().color(), QColor(0x00, 0xaa, 0x00));
    }
    // Command-created themed link + removeLink() clears theme bold/background/color on the link
    // while preserving surrounding non-link bold text in a mixed selection.
    ed.setHtml(QStringLiteral("<p><b>keep</b> click</p>"));
    QTextCursor ls(d);
    ls.setPosition(5);
    ls.setPosition(10, QTextCursor::KeepAnchor);
    ed.getTextEdit()->setTextCursor(ls);
    ed.insertOrUpdateLink(QStringLiteral("https://vnote.fun"));
    ls.setPosition(7);
    ed.getTextEdit()->setTextCursor(ls);
    QCOMPARE(ed.formatState().m_textColor, QColor(0x22, 0x44, 0x88));
    QCOMPARE(ed.formatState().m_backgroundColor, QColor(0xff, 0xff, 0xcc));
    QVERIFY(ed.formatState().m_bold);

    // Select across both "keep" (non-link bold) and "click" (themed link) and call removeLink().
    ls.setPosition(0);
    ls.setPosition(10, QTextCursor::KeepAnchor);
    ed.getTextEdit()->setTextCursor(ls);
    ed.removeLink();
    ls.setPosition(2);
    ed.getTextEdit()->setTextCursor(ls);
    QVERIFY(ed.formatState().m_bold);
    ls.setPosition(7);
    ed.getTextEdit()->setTextCursor(ls);
    QVERIFY(ed.linkAtCursor().isEmpty());
    QVERIFY(!ed.formatState().m_bold);
    QVERIFY(!ed.formatState().m_backgroundColor.isValid());
    QVERIFY(!ed.formatState().m_textColor.isValid());

    // Theme-underlined blockquote toggles underline off cleanly (TextUnderlineStyle).
    const auto ulTheme = Theme::createThemeFromContent(QStringLiteral(R"({
      "metadata": {"type": "vtextedit", "name": "UlTheme"},
      "editor-styles": {"Text": {}},
      "richtext-styles": {
        "Blockquote": {"underline": true}
      }
    })"));
    auto ulCfg = QSharedPointer<RichTextEditorConfig>::create();
    ulCfg->m_theme = ulTheme;
    VRichTextEditor ulEd(ulCfg);
    ulEd.setHtml(QStringLiteral("<p>quoted</p>"));
    ulEd.toggleBlockquote();
    QTextCursor uc(ulEd.document());
    uc.setPosition(2);
    QVERIFY(uc.charFormat().fontUnderline());
    ulEd.toggleBlockquote();
    uc.setPosition(2);
    QVERIFY(!uc.charFormat().fontUnderline());
  }
}

void TestRichTextEditor::testCodeBlockPaddingPaintingAndCollapsedMargins() {
  const auto padTheme = Theme::createThemeFromContent(QStringLiteral(R"({
    "metadata": {"type": "vtextedit", "name": "PadTheme"},
    "editor-styles": {
      "Text": {"background-color": "#ffffff", "text-color": "#222222"}
    },
    "richtext-styles": {
      "CodeBlock": {
        "background-color": "#d0e0f0",
        "margin-top": 10,
        "margin-bottom": 10,
        "margin-left": 10,
        "margin-right": 10,
        "padding-top": 8,
        "padding-bottom": 8,
        "padding-left": 12,
        "padding-right": 12
      }
    }
  })"));
  QVERIFY(padTheme);

  auto cfg = QSharedPointer<RichTextEditorConfig>::create();
  cfg->m_theme = padTheme;
  VRichTextEditor editor(cfg);
  editor.resize(400, 320);
  // Explicit body background tests that padding strips paint ABOVE native frame backgrounds,
  // and two adjacent different-language code groups test collapsed-margin gap reservation.
  editor.setHtml(QStringLiteral("<html><body style=\"background-color:#fff8e0;\">"
                                "<p>above</p>"
                                "<pre class=\"language-cpp\">int a = 1;\nint b = 2;</pre>"
                                "<pre class=\"language-python\">x = 3</pre>"
                                "<p>below</p>"
                                "</body></html>"));
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  QCoreApplication::processEvents();

  auto *doc = editor.document();
  auto *layout = doc->documentLayout();
  QVERIFY(layout != nullptr);

  // 1. Margin reservation: adjacent different-language groups reserve
  //    margin(10) + padTop(8) + padBottom(8) = 26px so both paddings + 10px gap fit.
  const QRectF cppFirst = layout->blockBoundingRect(doc->findBlockByNumber(1));
  const QRectF cppLast = layout->blockBoundingRect(doc->findBlockByNumber(2));
  const QRectF pyBlock = layout->blockBoundingRect(doc->findBlockByNumber(3));
  QVERIFY(pyBlock.top() - cppLast.bottom() >= 25.0);

  // 2. Full render: check shaded padding strips (top/bottom/left/right) have #d0e0f0,
  //    while the transparent outer margin gap between cpp and python keeps #fff8e0.
  QWidget *vp = editor.getTextEdit()->viewport();
  QImage fullImg(vp->size(), QImage::Format_ARGB32_Premultiplied);
  fullImg.fill(Qt::transparent);
  vp->render(&fullImg);

  const QColor codeBg(0xd0, 0xe0, 0xf0);
  const QColor bodyBg(0xff, 0xf8, 0xe0);
  const QTextBlock cppBlock0 = doc->findBlockByNumber(1);
  const qreal boxLeft = cppFirst.left() + cppBlock0.blockFormat().leftMargin() +
                        cppBlock0.blockFormat().indent() * doc->indentWidth();
  const qreal boxRight = boxLeft + cppFirst.width();
  const int midX = qRound((boxLeft + boxRight) * 0.5);
  const int midY = qRound(cppFirst.center().y());

  // Top padding strip (4px above cppFirst.top()).
  QCOMPARE(fullImg.pixelColor(midX, qRound(cppFirst.top()) - 4), codeBg);
  // Bottom padding strip (4px below cppLast.bottom()).
  QCOMPARE(fullImg.pixelColor(midX, qRound(cppLast.bottom()) + 4), codeBg);
  // Left padding strip (6px left of boxLeft) vs transparent left margin (boxLeft - 16px).
  QCOMPARE(fullImg.pixelColor(qRound(boxLeft) - 6, midY), codeBg);
  QCOMPARE(fullImg.pixelColor(qRound(boxLeft) - 16, midY), bodyBg);
  // Right padding strip (6px right of boxRight) vs transparent right margin (boxRight + 16px).
  QCOMPARE(fullImg.pixelColor(qRound(boxRight) + 6, midY), codeBg);
  QCOMPARE(fullImg.pixelColor(qRound(boxRight) + 16, midY), bodyBg);
  // Transparent outer margin midpoint between cppLast and pyBlock keeps bodyBg (#fff8e0).
  const int gapMidY = qRound((cppLast.bottom() + pyBlock.top()) * 0.5);
  QCOMPARE(fullImg.pixelColor(midX, gapMidY), bodyBg);

  // 3. Side-only partial repaint confined to the left padding strip still paints codeBg.
  const QRect leftStripClip(qRound(boxLeft) - 10, qRound(cppFirst.top()), 8,
                            qMax(4, qRound(cppFirst.height())));
  QImage partialImg(vp->size(), QImage::Format_ARGB32_Premultiplied);
  partialImg.fill(Qt::transparent);
  vp->render(&partialImg, leftStripClip.topLeft(), QRegion(leftStripClip));
  QCOMPARE(partialImg.pixelColor(leftStripClip.center()), codeBg);

  // 4. Same-language code blocks in separate table cells keep independent padding (not merged).
  editor.setHtml(QStringLiteral("<table><tr>"
                                "<td><pre class=\"language-cpp\">cell1</pre></td>"
                                "<td><pre class=\"language-cpp\">cell2a\ncell2b</pre></td>"
                                "</tr></table>"));
  QCoreApplication::processEvents();
  QTextBlock cell1Blk;
  for (QTextBlock tb = doc->firstBlock(); tb.isValid(); tb = tb.next()) {
    if (tb.text() == QStringLiteral("cell1")) {
      cell1Blk = tb;
      break;
    }
  }
  QVERIFY(cell1Blk.isValid());
  QVERIFY(cell1Blk.blockFormat().bottomMargin() >= 8.0);

  // 5. Authored <pre style="margin:0"> still reserves theme padding so padding renders.
  editor.setHtml(
      QStringLiteral("<p>top</p><pre class=\"language-cpp\" style=\"margin:0\">z</pre>"));
  QCoreApplication::processEvents();
  const QTextBlock zBlk = doc->findBlockByNumber(1);
  QVERIFY(zBlk.blockFormat().topMargin() >= 8.0);
  QVERIFY(zBlk.blockFormat().bottomMargin() >= 8.0);
  QVERIFY(zBlk.blockFormat().leftMargin() >= 12.0);
  QVERIFY(zBlk.blockFormat().rightMargin() >= 12.0);
}

void TestRichTextEditor::testBlockFloatingWidgetAndCodeBlockLanguageSelector() {
  VRichTextEditor editor;
  editor.resize(500, 320);
  editor.setHtml(QStringLiteral("<p>normal top</p>"
                                "<pre class=\"language-cpp\">int a = 1;\nint b = 2;</pre>"
                                "<p>middle</p>"
                                "<pre class=\"language-python\">x = 3</pre>"
                                "<p>bottom</p>"));
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  QCoreApplication::processEvents();

  auto *doc = editor.document();
  auto *edit = editor.getTextEdit();
  auto *vp = edit->viewport();
  auto *combo = vp->findChild<QComboBox *>(QStringLiteral("vteCodeBlockLanguageCombo"));
  QVERIFY(combo != nullptr);

  // 1. Hidden when cursor is in a normal paragraph and mouse is not hovering a code block.
  edit->setTextCursor(QTextCursor(doc->findBlockByNumber(0)));
  QCoreApplication::processEvents();
  QVERIFY(!combo->isVisible());

  // 2. Appears at top-right of the code block when cursor enters it, showing its language.
  edit->setTextCursor(QTextCursor(doc->findBlockByNumber(1)));
  QCoreApplication::processEvents();
  QVERIFY(combo->isVisible());
  QVERIFY(combo->count() > 10);
  QVERIFY(combo->currentText().contains(QStringLiteral("C++"), Qt::CaseInsensitive) ||
          combo->currentData().toString() == QStringLiteral("cpp"));

  // Positioned outside above the C++ code block (never covering its contents) near the right edge.
  auto *toolbar = vp->findChild<QWidget *>(QStringLiteral("vteCodeBlockToolbar"));
  QVERIFY(toolbar != nullptr);
  const QRectF cppTopRect = doc->documentLayout()->blockBoundingRect(doc->findBlockByNumber(1));
  const QRect tbGeom = toolbar->geometry();
  QVERIFY(tbGeom.bottom() < qRound(cppTopRect.top()));
  QVERIFY(tbGeom.right() > vp->width() / 2);
  // 3. Move cursor back to normal paragraph -> hidden; hover over Python code block -> appears
  //    and selecting a language updates ONLY that hovered Python block in one undoable step.
  edit->setTextCursor(QTextCursor(doc->findBlockByNumber(0)));
  QCoreApplication::processEvents();
  QVERIFY(!combo->isVisible());

  const QRectF pyRect = doc->documentLayout()->blockBoundingRect(doc->findBlockByNumber(4));
  const QPoint pyPt(qRound(pyRect.left() + 40), qRound(pyRect.center().y()));
  QMouseEvent hoverPy(QEvent::MouseMove, QPointF(pyPt), QPointF(vp->mapToGlobal(pyPt)),
                      Qt::NoButton, Qt::NoButton, Qt::NoModifier);
  QCoreApplication::sendEvent(vp, &hoverPy);
  QCoreApplication::processEvents();
  QVERIFY(combo->isVisible());

  // Hovering blank space well below the document must NOT keep the hovered code block active.
  const QPoint blankPt(20, vp->height() - 4);
  QMouseEvent hoverBlank(QEvent::MouseMove, QPointF(blankPt), QPointF(vp->mapToGlobal(blankPt)),
                         Qt::NoButton, Qt::NoButton, Qt::NoModifier);
  QCoreApplication::sendEvent(vp, &hoverBlank);
  QCoreApplication::processEvents();
  QVERIFY(!combo->isVisible());

  // Re-hover Python block and select Rust via combobox activated signal.
  QCoreApplication::sendEvent(vp, &hoverPy);
  QCoreApplication::processEvents();
  QVERIFY(combo->isVisible());
  const int rustIdx = combo->findText(QStringLiteral("Rust"), Qt::MatchFixedString);
  QVERIFY(rustIdx >= 0);
  const QString rustData = combo->itemData(rustIdx).toString();
  QMetaObject::invokeMethod(combo, "activated", Qt::DirectConnection, Q_ARG(int, rustIdx));
  QCoreApplication::processEvents();

  edit->setTextCursor(QTextCursor(doc->findBlockByNumber(4)));
  QCOMPARE(editor.formatState().m_codeBlockLanguage, rustData);
  // C++ block was untouched.
  edit->setTextCursor(QTextCursor(doc->findBlockByNumber(1)));
  QCOMPARE(editor.formatState().m_codeBlockLanguage, QStringLiteral("cpp"));

  // Single undo restores Python.
  edit->undo();
  edit->setTextCursor(QTextCursor(doc->findBlockByNumber(4)));
  QCOMPARE(editor.formatState().m_codeBlockLanguage, QStringLiteral("python"));

  // Re-selecting the canonical definition of an alias ("python" -> "Python")
  // must be a strict no-op: preserves existing spelling, doesn't dirty or push undo.
  editor.setModified(false);
  const int undoBefore = doc->availableUndoSteps();
  const int pyIdx = combo->findText(QStringLiteral("Python"), Qt::MatchFixedString);
  QVERIFY(pyIdx >= 0);
  QMetaObject::invokeMethod(combo, "activated", Qt::DirectConnection, Q_ARG(int, pyIdx));
  QCoreApplication::processEvents();
  QCOMPARE(editor.formatState().m_codeBlockLanguage, QStringLiteral("python"));
  QVERIFY(!editor.isModified());
  QCOMPARE(doc->availableUndoSteps(), undoBefore);

  // 3b. Real typed-language submission via QLineEdit::returnPressed + popup-aware focus.
  edit->setTextCursor(QTextCursor(doc->findBlockByNumber(4)));
  QCoreApplication::processEvents();
  QVERIFY(combo->isVisible());
  auto *le = combo->lineEdit();
  QVERIFY(le != nullptr);
  le->setFocus();
  QCoreApplication::processEvents();
  QVERIFY(edit->isViewportWidgetFocused());
  le->setText(QStringLiteral("my-custom-lang"));
  QTest::keyClick(le, Qt::Key_Return);
  QCoreApplication::processEvents();
  QCOMPARE(editor.formatState().m_codeBlockLanguage, QStringLiteral("my-custom-lang"));

  // Typed "Plain Text" clears language.
  le->setFocus();
  le->setText(QStringLiteral("Plain Text"));
  QTest::keyClick(le, Qt::Key_Return);
  QCoreApplication::processEvents();
  QCOMPARE(editor.formatState().m_codeBlockLanguage, QString());

  // 3c. Deleting a hovered/interacting target cancels pinned interaction rather than
  //     retargeting to another code block that inherits its block number.
  editor.setHtml(QStringLiteral("<p>top</p>"
                                "<pre class=\"language-cpp\">lineA</pre>"
                                "<pre class=\"language-python\">lineB</pre>"));
  QCoreApplication::processEvents();
  edit->setTextCursor(QTextCursor(doc->findBlockByNumber(0)));
  QCoreApplication::processEvents();
  const QRectF blk1Rect = doc->documentLayout()->blockBoundingRect(doc->findBlockByNumber(1));
  const QPoint blk1Pt(qRound(blk1Rect.left() + 20), qRound(blk1Rect.center().y()));
  QMouseEvent hoverBlk1(QEvent::MouseMove, QPointF(blk1Pt), QPointF(vp->mapToGlobal(blk1Pt)),
                        Qt::NoButton, Qt::NoButton, Qt::NoModifier);
  QCoreApplication::sendEvent(vp, &hoverBlk1);
  QCoreApplication::processEvents();
  QVERIFY(combo->isVisible());
  le->setFocus();
  QCoreApplication::processEvents();
  // Pointer leaves the viewport while combo still has focus, then block 1 is deleted:
  // combo must cancel and hide, NOT retarget to block 2 via stale m_hoveredCodeBlockNum.
  QEvent leaveEv(QEvent::Leave);
  QCoreApplication::sendEvent(vp, &leaveEv);
  {
    QTextCursor del(doc);
    del.setPosition(doc->findBlockByNumber(1).position() - 1);
    del.setPosition(doc->findBlockByNumber(1).position() + doc->findBlockByNumber(1).length() - 1,
                    QTextCursor::KeepAnchor);
    del.removeSelectedText();
  }
  QCoreApplication::processEvents();
  QVERIFY(!combo->isVisible());

  // 3d. Selector-driven language change respects table-cell boundaries (adjacent cells stay
  // isolated).
  editor.setHtml(QStringLiteral("<table><tr>"
                                "<td><pre class=\"language-cpp\">c1</pre></td>"
                                "<td><pre class=\"language-cpp\">c2</pre></td>"
                                "</tr></table>"));
  QCoreApplication::processEvents();
  QTextBlock cell1Blk;
  QTextBlock cell2Blk;
  for (QTextBlock b = doc->firstBlock(); b.isValid(); b = b.next()) {
    if (b.text() == QStringLiteral("c1")) {
      cell1Blk = b;
    } else if (b.text() == QStringLiteral("c2")) {
      cell2Blk = b;
    }
  }
  QVERIFY(cell1Blk.isValid() && cell2Blk.isValid());
  edit->setTextCursor(QTextCursor(cell1Blk));
  QCoreApplication::processEvents();
  QVERIFY(combo->isVisible());
  const int rustIdx2 = combo->findText(QStringLiteral("Rust"), Qt::MatchFixedString);
  QVERIFY(rustIdx2 >= 0);
  QMetaObject::invokeMethod(combo, "activated", Qt::DirectConnection, Q_ARG(int, rustIdx2));
  QCoreApplication::processEvents();
  edit->setTextCursor(QTextCursor(cell1Blk));
  QCOMPARE(editor.formatState().m_codeBlockLanguage, combo->itemData(rustIdx2).toString());
  edit->setTextCursor(QTextCursor(cell2Blk));
  QCOMPARE(editor.formatState().m_codeBlockLanguage, QStringLiteral("cpp"));

  // 3e. Theme replacement with an editor-only custom Theme (no external owner) AND a different
  //     font size so documentSizeChanged fires synchronously during setConfig() while anchored.
  {
    auto customCfg1 = QSharedPointer<RichTextEditorConfig>::create();
    customCfg1->m_theme = QSharedPointer<Theme>::create(*TextEditorConfig::defaultTheme());
    editor.setConfig(customCfg1);
    customCfg1.clear();
    edit->setTextCursor(QTextCursor(cell1Blk));
    QCoreApplication::processEvents();
    QVERIFY(combo->isVisible());

    auto customTheme2 = QSharedPointer<Theme>::create(*TextEditorConfig::defaultTheme());
    customTheme2->editorStyle(Theme::Text).m_fontPointSize = editor.baseEditorFontPointSize() + 6;
    auto customCfg2 = QSharedPointer<RichTextEditorConfig>::create();
    customCfg2->m_theme = customTheme2;
    QSignalSpy sizeSpy(doc->documentLayout(), &QAbstractTextDocumentLayout::documentSizeChanged);
    editor.setConfig(customCfg2);
    QCoreApplication::processEvents();
    QVERIFY(sizeSpy.count() > 0);
    QVERIFY(combo->isVisible());
  }

  // 4. Read-only mode disables the combobox.
  editor.setReadOnly(true);
  QCoreApplication::processEvents();
  QVERIFY(!combo->isEnabled());
  editor.setReadOnly(false);
  QCoreApplication::processEvents();
  QVERIFY(combo->isEnabled());

  // 5. Config flag disables the combobox completely.
  auto cfgOff = QSharedPointer<RichTextEditorConfig>::create(editor.getConfig());
  cfgOff->m_codeBlockLanguageSelectorEnabled = false;
  editor.setConfig(cfgOff);
  QCoreApplication::processEvents();
  QVERIFY(!combo->isVisible());

  // 6. Generic public setBlockFloatingWidget API:
  //    - Plain QWidget with explicit resize() (invalid sizeHint) works at TopRight & BottomRight.
  //    - Invalid / foreign-document block with the SAME widget hides & clears cleanly.
  //    - Deleting the anchored block (including paragraph separator) invalidates & hides the
  //    widget.
  //    - External deletion of host widget cleans up safely.
  editor.setHtml(QStringLiteral("<p>one</p><p>two</p><p>three</p>"));
  QCoreApplication::processEvents();
  auto *hostWidget = new QWidget();
  hostWidget->resize(48, 20);
  const QTextBlock targetBlk = doc->findBlockByNumber(1);
  editor.setBlockFloatingWidget(targetBlk, hostWidget,
                                VRichTextEditor::BlockWidgetAnchor::TopRight);
  QCoreApplication::processEvents();
  QCOMPARE(editor.blockFloatingWidget(), hostWidget);
  QVERIFY(hostWidget->isVisible());
  QCOMPARE(hostWidget->size(), QSize(48, 20));
  const int topY = hostWidget->geometry().top();

  editor.setBlockFloatingWidget(targetBlk, hostWidget,
                                VRichTextEditor::BlockWidgetAnchor::BottomRight);
  QCoreApplication::processEvents();
  QVERIFY(hostWidget->isVisible());
  QVERIFY(hostWidget->geometry().bottom() >= topY + 10);

  // AboveRight places widget above targetBlk without covering it.
  const QRectF targetRect = doc->documentLayout()->blockBoundingRect(targetBlk);
  editor.setBlockFloatingWidget(targetBlk, hostWidget,
                                VRichTextEditor::BlockWidgetAnchor::AboveRight, QPoint(0, 2));
  QCoreApplication::processEvents();
  QVERIFY(hostWidget->isVisible());
  QVERIFY(hostWidget->geometry().bottom() < qRound(targetRect.top()));

  // BelowRight places widget below targetBlk without covering it.
  editor.setBlockFloatingWidget(targetBlk, hostWidget,
                                VRichTextEditor::BlockWidgetAnchor::BelowRight, QPoint(0, 2));
  QCoreApplication::processEvents();
  QVERIFY(hostWidget->isVisible());
  QVERIFY(hostWidget->geometry().top() > qRound(targetRect.bottom()));

  // AboveRight at the very top of the viewport auto-flips below the first block.
  const QTextBlock firstBlk = doc->firstBlock();
  const QRectF firstRect = doc->documentLayout()->blockBoundingRect(firstBlk);
  editor.setBlockFloatingWidget(firstBlk, hostWidget,
                                VRichTextEditor::BlockWidgetAnchor::AboveRight, QPoint(0, 2));
  QCoreApplication::processEvents();
  QVERIFY(hostWidget->isVisible());
  QVERIFY(hostWidget->geometry().top() >= qRound(firstRect.bottom()));

  // BelowRight near the bottom of the viewport auto-flips above the block.
  {
    VRichTextEditor bottomEd;
    bottomEd.resize(400, 120);
    QString manyLines;
    for (int i = 0; i < 20; ++i) {
      manyLines += QStringLiteral("<p>line %1</p>").arg(i);
    }
    bottomEd.setHtml(manyLines);
    bottomEd.show();
    QVERIFY(QTest::qWaitForWindowExposed(&bottomEd));
    QCoreApplication::processEvents();
    QTextCursor endCur(bottomEd.document());
    endCur.movePosition(QTextCursor::End);
    bottomEd.getTextEdit()->setTextCursor(endCur);
    bottomEd.getTextEdit()->ensureCursorVisible();
    QCoreApplication::processEvents();
    auto *vsb = bottomEd.getTextEdit()->verticalScrollBar();
    const QTextBlock lastBlk = bottomEd.document()->lastBlock();
    const QRectF lastRect =
        bottomEd.document()->documentLayout()->blockBoundingRect(lastBlk).translated(0,
                                                                                     -vsb->value());
    auto *flipWidget = new QWidget();
    flipWidget->resize(48, 20);
    bottomEd.setBlockFloatingWidget(lastBlk, flipWidget,
                                    VRichTextEditor::BlockWidgetAnchor::BelowRight, QPoint(0, 2));
    QCoreApplication::processEvents();
    QVERIFY(flipWidget->isVisible());
    QVERIFY(flipWidget->geometry().bottom() <= qRound(lastRect.top()));
  }

  // No-space policy: when neither AboveRight nor BelowRight fits in the viewport,
  // the widget hides without clearing its anchor, and reappears once scrolled/resized.
  {
    VRichTextEditor tallEd;
    tallEd.resize(300, 48);
    tallEd.setHtml(QStringLiteral("<p>l1</p>"));
    tallEd.show();
    QVERIFY(QTest::qWaitForWindowExposed(&tallEd));
    QCoreApplication::processEvents();
    auto *tallWidget = new QWidget();
    tallWidget->resize(48, tallEd.getTextEdit()->viewport()->height());
    const QTextBlock blk = tallEd.document()->firstBlock();
    tallEd.setBlockFloatingWidget(blk, tallWidget, VRichTextEditor::BlockWidgetAnchor::AboveRight,
                                  QPoint(0, 2));
    QCoreApplication::processEvents();
    // Anchor is retained while hidden because neither outside edge fits in the viewport.
    QVERIFY(!tallWidget->isVisible());
    QCOMPARE(tallEd.blockFloatingWidget(), tallWidget);
    // Enlarging the viewport gives room below the block so the widget becomes visible.
    tallEd.resize(300, 260);
    QCoreApplication::processEvents();
    QVERIFY(tallWidget->isVisible());
  }

  // 7. Gap-safe hover bridge (both AboveRight and flipped-BelowRight) and themed toolbar surface.
  {
    const auto lightTheme = Theme::createThemeFromContent(QStringLiteral(R"({
      "metadata": {"type": "vtextedit", "name": "LightTB"},
      "editor-styles": {"Text": {"text-color": "#222222", "background-color": "#ffffff"}},
      "richtext-styles": {"CodeBlock": {"background-color": "#f1f2f3"}}
    })"));
    const auto darkTheme = Theme::createThemeFromContent(QStringLiteral(R"({
      "metadata": {"type": "vtextedit", "name": "DarkTB"},
      "editor-styles": {"Text": {"text-color": "#dddddd", "background-color": "#1e1e1e"}},
      "richtext-styles": {"CodeBlock": {"background-color": "#26282a"}}
    })"));
    QVERIFY(lightTheme && darkTheme);

    auto lightCfg = QSharedPointer<RichTextEditorConfig>::create();
    lightCfg->m_theme = lightTheme;
    VRichTextEditor hoverEd(lightCfg);
    hoverEd.resize(460, 260);
    hoverEd.setHtml(QStringLiteral("<pre class=\"language-cpp\">top_code();</pre>"
                                   "<p>spacer line 1</p><p>spacer line 2</p>"
                                   "<pre class=\"language-python\">mid_code()</pre>"
                                   "<p>footer</p>"));
    hoverEd.show();
    QVERIFY(QTest::qWaitForWindowExposed(&hoverEd));
    QCoreApplication::processEvents();

    auto *hVp = hoverEd.getTextEdit()->viewport();
    auto *hTb = hVp->findChild<QWidget *>(QStringLiteral("vteCodeBlockToolbar"));
    QVERIFY(hTb != nullptr);
    // Toolbar has theme-derived background on init and updates on theme switch.
    QVERIFY(hTb->styleSheet().contains(QStringLiteral("#f1f2f3"), Qt::CaseInsensitive));
    auto darkCfg = QSharedPointer<RichTextEditorConfig>::create(*lightCfg);
    darkCfg->m_theme = darkTheme;
    hoverEd.setConfig(darkCfg);
    QCoreApplication::processEvents();
    QVERIFY(hTb->styleSheet().contains(QStringLiteral("#26282a"), Qt::CaseInsensitive));

    // Keep cursor in footer so toolbar is driven purely by hover.
    hoverEd.getTextEdit()->setTextCursor(QTextCursor(hoverEd.document()->lastBlock()));
    QCoreApplication::processEvents();
    QVERIFY(!hTb->isVisible());

    // Hover top code block -> toolbar flips BELOW it; crossing the below gap keeps it visible.
    const QRectF topCodeRect =
        hoverEd.document()->documentLayout()->blockBoundingRect(hoverEd.document()->firstBlock());
    const QPoint topPt(qRound(topCodeRect.left() + 20), qRound(topCodeRect.center().y()));
    QMouseEvent hoverTop(QEvent::MouseMove, QPointF(topPt), QPointF(hVp->mapToGlobal(topPt)),
                         Qt::NoButton, Qt::NoButton, Qt::NoModifier);
    QCoreApplication::sendEvent(hVp, &hoverTop);
    QCoreApplication::processEvents();
    QVERIFY(hTb->isVisible());
    const QRect belowTbGeom = hTb->geometry();
    QVERIFY(belowTbGeom.top() >= qRound(topCodeRect.bottom()));
    const QPoint belowGapPt(belowTbGeom.center().x(), belowTbGeom.top() - 1);
    QMouseEvent hoverBelowGap(QEvent::MouseMove, QPointF(belowGapPt),
                              QPointF(hVp->mapToGlobal(belowGapPt)), Qt::NoButton, Qt::NoButton,
                              Qt::NoModifier);
    QCoreApplication::sendEvent(hVp, &hoverBelowGap);
    QCoreApplication::processEvents();
    QVERIFY(hTb->isVisible());
    // Moving outside the bridge dismisses it.
    const QPoint offPt(10, belowTbGeom.bottom() + 20);
    QMouseEvent hoverOff(QEvent::MouseMove, QPointF(offPt), QPointF(hVp->mapToGlobal(offPt)),
                         Qt::NoButton, Qt::NoButton, Qt::NoModifier);
    QCoreApplication::sendEvent(hVp, &hoverOff);
    QCoreApplication::processEvents();
    QVERIFY(!hTb->isVisible());

    // Hover middle code block -> toolbar sits ABOVE it; crossing the above gap keeps it visible.
    const QRectF midCodeRect = hoverEd.document()->documentLayout()->blockBoundingRect(
        hoverEd.document()->findBlockByNumber(3));
    const QPoint midPt(qRound(midCodeRect.left() + 20), qRound(midCodeRect.center().y()));
    QMouseEvent hoverMid(QEvent::MouseMove, QPointF(midPt), QPointF(hVp->mapToGlobal(midPt)),
                         Qt::NoButton, Qt::NoButton, Qt::NoModifier);
    QCoreApplication::sendEvent(hVp, &hoverMid);
    QCoreApplication::processEvents();
    QVERIFY(hTb->isVisible());
    const QRect aboveTbGeom = hTb->geometry();
    QVERIFY(aboveTbGeom.bottom() < qRound(midCodeRect.top()));
    const QPoint aboveGapPt(aboveTbGeom.center().x(), aboveTbGeom.bottom() + 1);
    QMouseEvent hoverAboveGap(QEvent::MouseMove, QPointF(aboveGapPt),
                              QPointF(hVp->mapToGlobal(aboveGapPt)), Qt::NoButton, Qt::NoButton,
                              Qt::NoModifier);
    QCoreApplication::sendEvent(hVp, &hoverAboveGap);
    QCoreApplication::processEvents();
    QVERIFY(hTb->isVisible());
  }
  // Invalid block with the SAME currently mounted widget must hide and clear it.
  editor.setBlockFloatingWidget(QTextBlock(), hostWidget);
  QVERIFY(!hostWidget->isVisible());
  QVERIFY(editor.blockFloatingWidget() == nullptr);

  // Foreign-document block with the SAME currently mounted widget must hide and clear it.
  editor.setBlockFloatingWidget(targetBlk, hostWidget);
  QVERIFY(hostWidget->isVisible());
  QTextDocument foreignDoc;
  foreignDoc.setPlainText(QStringLiteral("foreign"));
  editor.setBlockFloatingWidget(foreignDoc.firstBlock(), hostWidget);
  QVERIFY(!hostWidget->isVisible());
  QVERIFY(editor.blockFloatingWidget() == nullptr);

  // Delete block 1 (including its paragraph separator) -> hostWidget must hide & clear,
  // NOT silently reattach to a surviving paragraph!
  editor.setBlockFloatingWidget(doc->findBlockByNumber(1), hostWidget);
  QVERIFY(hostWidget->isVisible());
  {
    QTextCursor del(doc);
    del.setPosition(doc->findBlockByNumber(1).position() - 1);
    del.setPosition(doc->findBlockByNumber(1).position() + doc->findBlockByNumber(1).length() - 1,
                    QTextCursor::KeepAnchor);
    del.removeSelectedText();
  }
  QCoreApplication::processEvents();
  QVERIFY(!hostWidget->isVisible());
  QVERIFY(editor.blockFloatingWidget() == nullptr);

  // setHtml() replacement also clears host floating widget.
  editor.setBlockFloatingWidget(doc->firstBlock(), hostWidget);
  QVERIFY(editor.blockFloatingWidget() == hostWidget);
  editor.setHtml(QStringLiteral("<p>fresh</p>"));
  QVERIFY(!hostWidget->isVisible());
  QVERIFY(editor.blockFloatingWidget() == nullptr);

  // External widget deletion cleans up safely.
  editor.setBlockFloatingWidget(doc->firstBlock(), hostWidget);
  QCOMPARE(editor.blockFloatingWidget(), hostWidget);
  delete hostWidget;
  QCoreApplication::processEvents();
  QVERIFY(editor.blockFloatingWidget() == nullptr);
}

void TestRichTextEditor::testCodeBlockCopyAndExpandCollapse() {
  VRichTextEditor editor(configWithMode(InputMode::ViMode));
  editor.resize(600, 360);
  // Blocks:
  // 0: "before"
  // 1..5: 5-line C++ code block (collapsible: >3 blocks, hides blocks 4..5 when collapsed)
  // 6: "after"
  // 7..9: 3-line Python code block (NOT collapsible: <=3 blocks)
  editor.setHtml(
      QStringLiteral("<p>before</p>"
                     "<pre class=\"language-cpp\">int a = 1;\nint b = 2;\nint c = 3;\nint d = "
                     "4;\nint hiddenNeedle = 5;</pre>"
                     "<p>after</p>"
                     "<pre class=\"language-python\">line1 = 1\nline2 = 2\nline3 = 3</pre>"));
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  QCoreApplication::processEvents();

  auto *doc = editor.document();
  auto *edit = editor.getTextEdit();
  auto *vp = edit->viewport();
  auto *toolbar = vp->findChild<QWidget *>(QStringLiteral("vteCodeBlockToolbar"));
  auto *copyBtn = vp->findChild<QToolButton *>(QStringLiteral("vteCodeBlockCopyButton"));
  auto *collapseBtn = vp->findChild<QToolButton *>(QStringLiteral("vteCodeBlockCollapseButton"));
  QVERIFY(toolbar != nullptr);
  QVERIFY(copyBtn != nullptr);
  QVERIFY(collapseBtn != nullptr);

  const QString initialHtml = editor.toHtml();
  editor.setModified(false);
  const int initialUndo = doc->availableUndoSteps();

  // 1. 3-line code block shows Copy button, hides Collapse button (only >3 blocks are collapsible).
  edit->setTextCursor(QTextCursor(doc->findBlockByNumber(7)));
  QCoreApplication::processEvents();
  QVERIFY(toolbar->isVisible());
  QVERIFY(copyBtn->isVisible());
  QVERIFY(!collapseBtn->isVisible());

  // Copy 3-line code block.
  QApplication::clipboard()->clear();
  copyBtn->click();
  QCoreApplication::processEvents();
  QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("line1 = 1\nline2 = 2\nline3 = 3"));
  QVERIFY(!editor.isModified());
  QCOMPARE(doc->availableUndoSteps(), initialUndo);

  // 2. 5-line code block (blocks 1..5) shows both Copy and Collapse icon-only buttons.
  edit->setTextCursor(QTextCursor(doc->findBlockByNumber(4)));
  QCoreApplication::processEvents();
  QVERIFY(toolbar->isVisible());
  QVERIFY(copyBtn->isVisible());
  QVERIFY(collapseBtn->isVisible());
  QCOMPARE(copyBtn->toolButtonStyle(), Qt::ToolButtonIconOnly);
  QCOMPARE(collapseBtn->toolButtonStyle(), Qt::ToolButtonIconOnly);
  QVERIFY(!copyBtn->icon().isNull());
  QVERIFY(!collapseBtn->icon().isNull());
  QCOMPARE(collapseBtn->toolTip(), QStringLiteral("Collapse"));

  // Measure expanded vs collapsed height (top of block 6 "after" shifts up).
  const qreal afterTopExpanded =
      doc->documentLayout()->blockBoundingRect(doc->findBlockByNumber(6)).top();

  // Collapse while cursor is on block 4 (a hidden line) -> keeps blocks 1..3 visible,
  // hides blocks 4..5, relocates cursor to block 3, HTML/modified/undo remain untouched.
  collapseBtn->click();
  QCoreApplication::processEvents();
  QVERIFY(doc->findBlockByNumber(1).isVisible());
  QVERIFY(doc->findBlockByNumber(2).isVisible());
  QVERIFY(doc->findBlockByNumber(3).isVisible());
  QVERIFY(!doc->findBlockByNumber(4).isVisible());
  QVERIFY(!doc->findBlockByNumber(5).isVisible());
  QCOMPARE(edit->textCursor().blockNumber(), 3);
  QCOMPARE(collapseBtn->toolTip(), QStringLiteral("Expand"));
  QCOMPARE(editor.toHtml(), initialHtml);
  QVERIFY(!editor.isModified());
  QCOMPARE(doc->availableUndoSteps(), initialUndo);

  // Theme-aware icon recoloring: switching CodeBlock foreground color recolors the rendered icons.
  {
    const QImage beforeImg = copyBtn->icon().pixmap(24, 24).toImage();
    auto tintedTheme = QSharedPointer<Theme>::create(*TextEditorConfig::defaultTheme());
    tintedTheme->richTextStyle(Theme::CodeBlock).m_textColor =
        QColor(QStringLiteral("#ff2244")).rgb();
    auto tintedCfg = QSharedPointer<RichTextEditorConfig>::create(editor.getConfig());
    tintedCfg->m_theme = tintedTheme;
    editor.setConfig(tintedCfg);
    QCoreApplication::processEvents();
    const QImage afterImg = copyBtn->icon().pixmap(24, 24).toImage();
    QVERIFY(afterImg != beforeImg);
    bool foundRedStroke = false;
    for (int y = 0; y < afterImg.height() && !foundRedStroke; ++y) {
      for (int x = 0; x < afterImg.width(); ++x) {
        const QColor c = afterImg.pixelColor(x, y);
        if (c.alpha() > 200 && c.red() > 220 && c.green() < 60) {
          foundRedStroke = true;
          break;
        }
      }
    }
    QVERIFY(foundRedStroke);
  }

  // Regression: Enter on combo popup view followed by Hide (without Leave) must NOT stick
  // m_pointerInsideLangCombo=true and block hovering/clicking another code block.
  {
    auto *combo = vp->findChild<QComboBox *>(QStringLiteral("vteCodeBlockLanguageCombo"));
    QVERIFY(combo != nullptr && combo->view() != nullptr);
    QEvent enterPopup(QEvent::Enter);
    QCoreApplication::sendEvent(combo->view(), &enterPopup);
    QHideEvent hidePopup;
    QCoreApplication::sendEvent(combo->view(), &hidePopup);
    QCoreApplication::processEvents();

    // Now move cursor to the Python code block (block 7) -> toolbar MUST move to block 7.
    edit->setTextCursor(QTextCursor(doc->findBlockByNumber(7)));
    QCoreApplication::processEvents();
    QVERIFY(toolbar->isVisible());
    QVERIFY(!collapseBtn->isVisible()); // 3-line Python block hides Collapse button.

    // Move back to C++ code block (block 3) so subsequent assertions continue on C++ block.
    edit->setTextCursor(QTextCursor(doc->findBlockByNumber(3)));
    QCoreApplication::processEvents();
    QVERIFY(collapseBtn->isVisible());
  }

  const qreal afterTopCollapsed =
      doc->documentLayout()->blockBoundingRect(doc->findBlockByNumber(6)).top();
  QVERIFY(afterTopCollapsed < afterTopExpanded - 10.0);

  // 3. Copy while collapsed still copies ALL 5 lines of the code block!
  QApplication::clipboard()->clear();
  copyBtn->click();
  QCoreApplication::processEvents();
  QCOMPARE(QApplication::clipboard()->text(),
           QStringLiteral("int a = 1;\nint b = 2;\nint c = 3;\nint d = 4;\nint hiddenNeedle = 5;"));

  // 4. Vi navigation: 'j' from last kept visible block 3 skips hidden blocks 4..5 and lands on
  // block 6.
  edit->setFocus();
  edit->setTextCursor(QTextCursor(doc->findBlockByNumber(3)));
  QCoreApplication::processEvents();
  QTest::keyClick(edit, Qt::Key_J);
  QCoreApplication::processEvents();
  QCOMPARE(edit->textCursor().blockNumber(), 6);
  // 'k' from block 6 returns to block 3 without crashing or landing on hidden blocks.
  QTest::keyClick(edit, Qt::Key_K);
  QCoreApplication::processEvents();
  QCOMPARE(edit->textCursor().blockNumber(), 3);

  // 5. Search landing on hidden text inside collapsed code block auto-expands the group.
  const auto findRes =
      editor.findText(QStringList{QStringLiteral("hiddenNeedle")}, FindFlag::None, 0, -1, -1);
  QCoreApplication::processEvents();
  QVERIFY(findRes.m_totalMatches >= 1);
  QVERIFY(doc->findBlockByNumber(4).isVisible());
  QVERIFY(doc->findBlockByNumber(5).isVisible());
  QCOMPARE(edit->textCursor().blockNumber(), 5);

  // 6. Collapse and Copy both work in ReadOnly mode (language combo disabled, buttons enabled).
  editor.setReadOnly(true);
  edit->setTextCursor(QTextCursor(doc->findBlockByNumber(1)));
  QCoreApplication::processEvents();
  QVERIFY(copyBtn->isEnabled());
  QVERIFY(collapseBtn->isEnabled());
  collapseBtn->click();
  QCoreApplication::processEvents();
  QVERIFY(doc->findBlockByNumber(3).isVisible());
  QVERIFY(!doc->findBlockByNumber(4).isVisible());
  QVERIFY(!doc->findBlockByNumber(5).isVisible());
  editor.setReadOnly(false);

  // 7. scrollToLine() into a collapsed block expands its code group and lands on that line.
  editor.scrollToLine(4, true);
  QCoreApplication::processEvents();
  QVERIFY(doc->findBlockByNumber(4).isVisible());
  QVERIFY(doc->findBlockByNumber(5).isVisible());
  QCOMPARE(edit->textCursor().blockNumber(), 4);

  // 8. replaceAll() whose final match is inside a collapsed block reveals that block.
  edit->setTextCursor(QTextCursor(doc->findBlockByNumber(1)));
  QCoreApplication::processEvents();
  collapseBtn->click();
  QCoreApplication::processEvents();
  QVERIFY(!doc->findBlockByNumber(5).isVisible());
  const auto repRes = editor.replaceAll(QStringLiteral("hiddenNeedle"), FindFlag::None,
                                        QStringLiteral("revealedNeedle"), 0, -1);
  QCoreApplication::processEvents();
  QCOMPARE(repRes.m_totalMatches, 1);
  QVERIFY(doc->findBlockByNumber(5).isVisible());
  QCOMPARE(edit->textCursor().blockNumber(), 5);
  edit->undo();
  QCoreApplication::processEvents();
  editor.setModified(false);

  // 9. Disabling m_codeBlockLanguageSelectorEnabled auto-expands collapsed blocks so content
  //    is never stranded invisible, without mutating HTML/dirty/undo.
  edit->setTextCursor(QTextCursor(doc->findBlockByNumber(1)));
  QCoreApplication::processEvents();
  collapseBtn->click();
  QCoreApplication::processEvents();
  QVERIFY(!doc->findBlockByNumber(4).isVisible());
  const int undoBeforeDisable = doc->availableUndoSteps();
  auto cfgOff = QSharedPointer<RichTextEditorConfig>::create(editor.getConfig());
  cfgOff->m_codeBlockLanguageSelectorEnabled = false;
  editor.setConfig(cfgOff);
  QCoreApplication::processEvents();
  QVERIFY(!toolbar->isVisible());
  QVERIFY(doc->findBlockByNumber(1).isVisible());
  QVERIFY(doc->findBlockByNumber(4).isVisible());
  QVERIFY(doc->findBlockByNumber(5).isVisible());
  QCOMPARE(editor.toHtml(), initialHtml);
  QVERIFY(!editor.isModified());
  QCOMPARE(doc->availableUndoSteps(), undoBeforeDisable);

  // 10. Toggling a plain paragraph into/out of a code block updates the floating toolbar
  // immediately.
  auto cfgOn = QSharedPointer<RichTextEditorConfig>::create(editor.getConfig());
  cfgOn->m_codeBlockLanguageSelectorEnabled = true;
  editor.setConfig(cfgOn);
  edit->setTextCursor(QTextCursor(doc->findBlockByNumber(0)));
  QCoreApplication::processEvents();
  QVERIFY(!toolbar->isVisible());
  editor.toggleCodeBlock();
  QCoreApplication::processEvents();
  QVERIFY(toolbar->isVisible());
  QVERIFY(copyBtn->isVisible());
  editor.toggleCodeBlock();
  QCoreApplication::processEvents();
  QVERIFY(!toolbar->isVisible());
}

void TestRichTextEditor::testTableContextMenuActions() {
  class TestableRichTextEditor : public VRichTextEditor {
  public:
    using VRichTextEditor::VRichTextEditor;
    std::unique_ptr<QMenu>
    buildContextMenuAt(const QPoint &p_viewportPos,
                       QContextMenuEvent::Reason p_reason = QContextMenuEvent::Mouse) {
      QContextMenuEvent ev(p_reason, p_viewportPos,
                           getTextEdit()->viewport()->mapToGlobal(p_viewportPos));
      prepareTableContextMenuCursor(&ev);
      std::unique_ptr<QMenu> menu(getTextEdit()->createStandardContextMenu(ev.pos()));
      prependTableMenu(&ev, menu.get());
      return menu;
    }
  };

  TestableRichTextEditor editor;
  editor.resize(640, 420);
  editor.setHtml(QStringLiteral("<p>before table</p>"
                                "<table>"
                                "<tr><th>H1</th><th>H2|Pipe</th></tr>"
                                "<tr><td>R1C1</td><td>R1C2</td></tr>"
                                "</table>"
                                "<p>after table</p>"));
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  QCoreApplication::processEvents();

  auto *doc = editor.document();
  auto *edit = editor.getTextEdit();
  auto *layout = doc->documentLayout();

  QTextTable *table = nullptr;
  for (QTextBlock b = doc->firstBlock(); b.isValid(); b = b.next()) {
    QTextCursor c(b);
    if (c.currentTable()) {
      table = c.currentTable();
      break;
    }
  }
  QVERIFY(table != nullptr);
  QCOMPARE(table->rows(), 2);
  QCOMPARE(table->columns(), 2);

  auto cellCenter = [&](int p_row, int p_col) {
    const QTextBlock blk = table->cellAt(p_row, p_col).firstCursorPosition().block();
    const QRectF r = layout->blockBoundingRect(blk);
    return QPoint(qRound(r.left() + 8), qRound(r.center().y()));
  };

  // 1. Right-click outside the table does NOT prepend a Table submenu.
  {
    const QRectF pRect = layout->blockBoundingRect(doc->firstBlock());
    auto menu =
        editor.buildContextMenuAt(QPoint(qRound(pRect.left() + 8), qRound(pRect.center().y())));
    QVERIFY(menu->findChild<QMenu *>(QStringLiteral("vteRichTextTableMenu")) == nullptr);
  }

  // 2. Right-click inside cell (1, 1) prepends Table submenu at top + separator with exact order.
  {
    auto menu = editor.buildContextMenuAt(cellCenter(1, 1));
    const QList<QAction *> topActions = menu->actions();
    QVERIFY(topActions.size() >= 3);
    QMenu *tableMenu = topActions[0]->menu();
    QVERIFY(tableMenu != nullptr);
    QCOMPARE(tableMenu->objectName(), QStringLiteral("vteRichTextTableMenu"));
    QCOMPARE(tableMenu->title(), QStringLiteral("Table"));
    QVERIFY(topActions[1]->isSeparator());

    QStringList names;
    for (QAction *a : tableMenu->actions()) {
      if (a->isSeparator()) {
        names.append(QStringLiteral("---"));
      } else if (a->menu()) {
        names.append(a->menu()->objectName());
      } else {
        names.append(a->objectName());
      }
    }
    const QStringList expected = {
        QStringLiteral("MergeCells"),
        QStringLiteral("SplitCell"),
        QStringLiteral("---"),
        QStringLiteral("InsertRowAbove"),
        QStringLiteral("InsertRowBelow"),
        QStringLiteral("MoveRowUp"),
        QStringLiteral("MoveRowDown"),
        QStringLiteral("CopyRows"),
        QStringLiteral("CutRows"),
        QStringLiteral("PasteRowsAbove"),
        QStringLiteral("PasteRowsBelow"),
        QStringLiteral("DeleteRow"),
        QStringLiteral("---"),
        QStringLiteral("InsertColumnLeft"),
        QStringLiteral("InsertColumnRight"),
        QStringLiteral("MoveColumnLeft"),
        QStringLiteral("MoveColumnRight"),
        QStringLiteral("CopyColumns"),
        QStringLiteral("CutColumns"),
        QStringLiteral("PasteColumnsLeft"),
        QStringLiteral("PasteColumnsRight"),
        QStringLiteral("DeleteColumn"),
        QStringLiteral("---"),
        QStringLiteral("TableAlignmentMenu"),
        QStringLiteral("---"),
        QStringLiteral("ResizeTable"),
        QStringLiteral("---"),
        QStringLiteral("CopyTable"),
        QStringLiteral("---"),
        QStringLiteral("DeleteTable"),
    };
    QCOMPARE(names, expected);

    // Merge/Split disabled on single unmerged cell; Delete Row/Col enabled (2x2).
    QVERIFY(!tableMenu->findChild<QAction *>(QStringLiteral("MergeCells"))->isEnabled());
    QVERIFY(!tableMenu->findChild<QAction *>(QStringLiteral("SplitCell"))->isEnabled());
    QVERIFY(tableMenu->findChild<QAction *>(QStringLiteral("DeleteRow"))->isEnabled());
    QVERIFY(tableMenu->findChild<QAction *>(QStringLiteral("DeleteColumn"))->isEnabled());

    // Alignment submenu: Default checked, exclusive.
    QMenu *alignMenu = tableMenu->findChild<QMenu *>(QStringLiteral("TableAlignmentMenu"));
    QVERIFY(alignMenu != nullptr);
    QVERIFY(alignMenu->findChild<QAction *>(QStringLiteral("AlignmentDefault"))->isChecked());
    QVERIFY(!alignMenu->findChild<QAction *>(QStringLiteral("AlignmentCenter"))->isChecked());

    // Trigger Center alignment on column 1.
    alignMenu->findChild<QAction *>(QStringLiteral("AlignmentCenter"))->trigger();
    QCoreApplication::processEvents();
    QCOMPARE(table->cellAt(0, 1).firstCursorPosition().blockFormat().alignment() &
                 Qt::AlignHorizontal_Mask,
             Qt::AlignHCenter);
    QCOMPARE(table->cellAt(1, 1).firstCursorPosition().blockFormat().alignment() &
                 Qt::AlignHorizontal_Mask,
             Qt::AlignHCenter);
  }

  // 3. Copy Table (both MIME types) and Alignment > Default clearing.
  {
    auto menu = editor.buildContextMenuAt(cellCenter(0, 1));
    QMenu *tableMenu = menu->findChild<QMenu *>(QStringLiteral("vteRichTextTableMenu"));
    QVERIFY(tableMenu != nullptr);
    QMenu *alignMenu = tableMenu->findChild<QMenu *>(QStringLiteral("TableAlignmentMenu"));
    QVERIFY(alignMenu->findChild<QAction *>(QStringLiteral("AlignmentCenter"))->isChecked());

    QApplication::clipboard()->clear();
    tableMenu->findChild<QAction *>(QStringLiteral("CopyTable"))->trigger();
    const QMimeData *mime = QApplication::clipboard()->mimeData();
    QVERIFY(mime != nullptr);
    QVERIFY(mime->hasHtml());
    QVERIFY(mime->hasText());
    QVERIFY(mime->html().contains(QStringLiteral("<table>")));
    QVERIFY(mime->html().contains(QStringLiteral("align=\"center\"")));
    QCOMPARE(mime->text(), mime->html());

    // Reset alignment back to Default clears BlockAlignment property.
    alignMenu->findChild<QAction *>(QStringLiteral("AlignmentDefault"))->trigger();
    QVERIFY(!table->cellAt(1, 1).firstCursorPosition().blockFormat().hasProperty(
        QTextFormat::BlockAlignment));
  }

  // 4. Preserved multi-cell selection + clicked-cell targeting:
  //    Select (0,0)-(1,0), right-click inside (0,0) (active cursor is in (1,0)):
  //    - MergeCells is enabled (preserved selection).
  //    - Triggering InsertRowAbove targets clicked row 0 (NOT active row 1).
  {
    QTextCursor sel = table->cellAt(0, 0).firstCursorPosition();
    sel.setPosition(table->cellAt(1, 0).lastCursorPosition().position(), QTextCursor::KeepAnchor);
    edit->setTextCursor(sel);
    auto menu = editor.buildContextMenuAt(cellCenter(0, 0));
    QMenu *tableMenu = menu->findChild<QMenu *>(QStringLiteral("vteRichTextTableMenu"));
    QVERIFY(tableMenu->findChild<QAction *>(QStringLiteral("MergeCells"))->isEnabled());
    QVERIFY(edit->textCursor().hasSelection());

    tableMenu->findChild<QAction *>(QStringLiteral("InsertRowAbove"))->trigger();
    QCoreApplication::processEvents();
    QCOMPARE(table->rows(), 3);
    // Row 0 is the newly inserted empty row; original "H1" shifted to row 1.
    QCOMPARE(table->cellAt(0, 0).firstCursorPosition().block().text(), QString());
    QCOMPARE(table->cellAt(1, 0).firstCursorPosition().block().text(), QStringLiteral("H1"));
    edit->undo();
    QCOMPARE(table->rows(), 2);
  }

  // 5. Merge cells -> Alignment disabled on spanned column,
  //    CopyTable emits colspan="2", SplitCell enabled & works.
  {
    QTextCursor sel = table->cellAt(1, 0).firstCursorPosition();
    sel.setPosition(table->cellAt(1, 1).lastCursorPosition().position(), QTextCursor::KeepAnchor);
    edit->setTextCursor(sel);
    auto menu = editor.buildContextMenuAt(cellCenter(1, 0));
    QMenu *tableMenu = menu->findChild<QMenu *>(QStringLiteral("vteRichTextTableMenu"));
    tableMenu->findChild<QAction *>(QStringLiteral("MergeCells"))->trigger();
    QCoreApplication::processEvents();
    QCOMPARE(table->cellAt(1, 0).columnSpan(), 2);

    auto menu2 = editor.buildContextMenuAt(cellCenter(1, 0));
    QMenu *tm2 = menu2->findChild<QMenu *>(QStringLiteral("vteRichTextTableMenu"));
    QVERIFY(tm2->findChild<QAction *>(QStringLiteral("SplitCell"))->isEnabled());
    QVERIFY(tm2->findChild<QAction *>(QStringLiteral("CopyTable"))->isEnabled());
    QMenu *align2 = tm2->findChild<QMenu *>(QStringLiteral("TableAlignmentMenu"));
    QVERIFY(!align2->findChild<QAction *>(QStringLiteral("AlignmentLeft"))->isEnabled());

    tm2->findChild<QAction *>(QStringLiteral("CopyTable"))->trigger();
    QVERIFY(
        QApplication::clipboard()->mimeData()->html().contains(QStringLiteral("colspan=\"2\"")));

    tm2->findChild<QAction *>(QStringLiteral("SplitCell"))->trigger();
    QCoreApplication::processEvents();
    QCOMPARE(table->cellAt(1, 0).columnSpan(), 1);
  }

  // 6. Read-only mode: all mutations disabled, Copy Table stays enabled.
  {
    editor.setReadOnly(true);
    auto menu = editor.buildContextMenuAt(cellCenter(0, 0));
    QMenu *tm = menu->findChild<QMenu *>(QStringLiteral("vteRichTextTableMenu"));
    QVERIFY(!tm->findChild<QAction *>(QStringLiteral("InsertRowAbove"))->isEnabled());
    QVERIFY(!tm->findChild<QAction *>(QStringLiteral("DeleteTable"))->isEnabled());
    QVERIFY(tm->findChild<QAction *>(QStringLiteral("CopyTable"))->isEnabled());
    editor.setReadOnly(false);
  }

  // 7. Delete Row / Delete Column disabled when only 1 row / 1 column remains;
  //    Delete Table removes the table while preserving surrounding paragraphs, undoable in 1 step.
  {
    auto menu = editor.buildContextMenuAt(cellCenter(1, 1));
    QMenu *tm = menu->findChild<QMenu *>(QStringLiteral("vteRichTextTableMenu"));
    tm->findChild<QAction *>(QStringLiteral("DeleteRow"))->trigger();
    QCOMPARE(table->rows(), 1);
    auto menu1Row = editor.buildContextMenuAt(cellCenter(0, 0));
    QMenu *tm1Row = menu1Row->findChild<QMenu *>(QStringLiteral("vteRichTextTableMenu"));
    QVERIFY(!tm1Row->findChild<QAction *>(QStringLiteral("DeleteRow"))->isEnabled());
    tm1Row->findChild<QAction *>(QStringLiteral("DeleteColumn"))->trigger();
    QCOMPARE(table->columns(), 1);
    auto menu1x1 = editor.buildContextMenuAt(cellCenter(0, 0));
    QMenu *tm1x1 = menu1x1->findChild<QMenu *>(QStringLiteral("vteRichTextTableMenu"));
    QVERIFY(!tm1x1->findChild<QAction *>(QStringLiteral("DeleteColumn"))->isEnabled());

    // Delete Table.
    tm1x1->findChild<QAction *>(QStringLiteral("DeleteTable"))->trigger();
    QCoreApplication::processEvents();
    bool hasAnyTable = false;
    for (QTextBlock b = doc->firstBlock(); b.isValid(); b = b.next()) {
      if (QTextCursor(b).currentTable()) {
        hasAnyTable = true;
        break;
      }
    }
    QVERIFY(!hasAnyTable);
    QVERIFY(doc->toPlainText().contains(QStringLiteral("before table")));
    QVERIFY(doc->toPlainText().contains(QStringLiteral("after table")));

    // Single undo restores the table.
    edit->undo();
    QCoreApplication::processEvents();
    bool restoredTable = false;
    for (QTextBlock b = doc->firstBlock(); b.isValid(); b = b.next()) {
      if (QTextCursor(b).currentTable()) {
        restoredTable = true;
        break;
      }
    }
    QVERIFY(restoredTable);
  }

  // 8. Keyboard context menu (QContextMenuEvent::Keyboard) targets the live caret even when
  //    event pos is outside the table (e.g. (0,0) in "before table").
  {
    QTextTable *restored = nullptr;
    for (QTextBlock b = doc->firstBlock(); b.isValid(); b = b.next()) {
      if (QTextCursor(b).currentTable()) {
        restored = QTextCursor(b).currentTable();
        break;
      }
    }
    QVERIFY(restored != nullptr);
    edit->setTextCursor(restored->cellAt(0, 0).firstCursorPosition());
    auto kbMenu = editor.buildContextMenuAt(QPoint(0, 0), QContextMenuEvent::Keyboard);
    QVERIFY(kbMenu->findChild<QMenu *>(QStringLiteral("vteRichTextTableMenu")) != nullptr);
  }

  // 9. Mixed-alignment column: Alignment > Default clears BlockAlignment on all blocks,
  //    and Copy as HTML omits cell-level align when a multi-block cell has mixed alignment.
  {
    editor.setHtml(QStringLiteral("<table>"
                                  "<tr><td><p align=\"center\">P1</p><p>P2</p></td><td>B</td></tr>"
                                  "<tr><td>C</td><td>D</td></tr>"
                                  "</table>"));
    QCoreApplication::processEvents();
    QTextTable *t = nullptr;
    for (QTextBlock b = doc->firstBlock(); b.isValid(); b = b.next()) {
      if (QTextCursor(b).currentTable()) {
        t = QTextCursor(b).currentTable();
        break;
      }
    }
    QVERIFY(t != nullptr);
    const QTextBlock p1 = t->cellAt(0, 0).firstCursorPosition().block();
    QVERIFY(p1.blockFormat().hasProperty(QTextFormat::BlockAlignment));
    edit->setTextCursor(t->cellAt(0, 0).firstCursorPosition());
    auto menu = editor.buildContextMenuAt(QPoint(0, 0), QContextMenuEvent::Keyboard);
    QMenu *tm = menu->findChild<QMenu *>(QStringLiteral("vteRichTextTableMenu"));
    QVERIFY(tm != nullptr);

    // Multi-block cell with mixed alignment (center + default) must NOT export align="center".
    QApplication::clipboard()->clear();
    tm->findChild<QAction *>(QStringLiteral("CopyTable"))->trigger();
    const QString exportedHtml = QApplication::clipboard()->mimeData()->html();
    QVERIFY(!exportedHtml.contains(QStringLiteral("align=\"center\"")));

    // Triggering Alignment > Default clears BlockAlignment on P1 despite mixed column state.
    QMenu *alignMenu = tm->findChild<QMenu *>(QStringLiteral("TableAlignmentMenu"));
    alignMenu->findChild<QAction *>(QStringLiteral("AlignmentDefault"))->trigger();
    QCoreApplication::processEvents();
    QVERIFY(!t->cellAt(0, 0).firstCursorPosition().blockFormat().hasProperty(
        QTextFormat::BlockAlignment));
  }

  // Verify default theme paints blockquote left thick border without mutating document text.
  {
    editor.setHtml(QStringLiteral("<blockquote><p>Line 1</p><p>Line 2</p></blockquote>"));
    QCoreApplication::processEvents();
    QWidget *vp = edit->viewport();
    QImage img(vp->size(), QImage::Format_ARGB32_Premultiplied);
    img.fill(Qt::white);
    vp->render(&img);

    const QColor expected = editor.theme()->richTextStyle(Theme::Blockquote).m_borderLeft.color();
    QVERIFY(expected.isValid());
    const QRectF b1 = layout->blockBoundingRect(doc->findBlockByNumber(0));
    const int sampleY = qRound(b1.center().y());
    bool foundBorderPixel = false;
    for (int x = 0; x < qRound(b1.left() + 30); ++x) {
      if (x >= 0 && x < img.width() && sampleY >= 0 && sampleY < img.height() &&
          img.pixelColor(x, sampleY) == expected) {
        foundBorderPixel = true;
        break;
      }
    }
    QVERIFY(foundBorderPixel);
  }

  // Tab / Shift+Tab navigation between table cells (including merged cells, last-cell row append,
  // and read-only mode).
  {
    editor.setHtml(QStringLiteral("<table>"
                                  "<tr><td>A</td><td>B</td></tr>"
                                  "<tr><td colspan=\"2\">C</td></tr>"
                                  "</table>"));
    QCoreApplication::processEvents();
    QTextTable *t = nullptr;
    for (QTextBlock b = doc->firstBlock(); b.isValid(); b = b.next()) {
      if (QTextCursor(b).currentTable()) {
        t = QTextCursor(b).currentTable();
        break;
      }
    }
    QVERIFY(t != nullptr);
    QCOMPARE(t->rows(), 2);

    edit->setFocus();
    edit->setTextCursor(t->cellAt(0, 0).firstCursorPosition());
    QTest::keyClick(edit, Qt::Key_Tab);
    QCOMPARE(t->cellAt(edit->textCursor()).row(), 0);
    QCOMPARE(t->cellAt(edit->textCursor()).column(), 1);

    // Tab into merged cell (1, 0).
    QTest::keyClick(edit, Qt::Key_Tab);
    QCOMPARE(t->cellAt(edit->textCursor()).row(), 1);
    QCOMPARE(t->cellAt(edit->textCursor()).column(), 0);

    // Tab at last cell appends a new row and moves to (2, 0).
    QTest::keyClick(edit, Qt::Key_Tab);
    QCOMPARE(t->rows(), 3);
    QCOMPARE(t->cellAt(edit->textCursor()).row(), 2);
    QCOMPARE(t->cellAt(edit->textCursor()).column(), 0);

    // Shift+Tab walks backward through merged cell and into row 0.
    QTest::keyClick(edit, Qt::Key_Backtab, Qt::ShiftModifier);
    QCOMPARE(t->cellAt(edit->textCursor()).row(), 1);
    QCOMPARE(t->cellAt(edit->textCursor()).column(), 0);
    QTest::keyClick(edit, Qt::Key_Backtab, Qt::ShiftModifier);
    QCOMPARE(t->cellAt(edit->textCursor()).row(), 0);
    QCOMPARE(t->cellAt(edit->textCursor()).column(), 1);
    QTest::keyClick(edit, Qt::Key_Backtab, Qt::ShiftModifier);
    QCOMPARE(t->cellAt(edit->textCursor()).row(), 0);
    QCOMPARE(t->cellAt(edit->textCursor()).column(), 0);
    // Shift+Tab at first cell stays in (0, 0) without inserting a tab character.
    QTest::keyClick(edit, Qt::Key_Backtab, Qt::ShiftModifier);
    QCOMPARE(t->cellAt(edit->textCursor()).row(), 0);
    QCOMPARE(t->cellAt(edit->textCursor()).column(), 0);
    QCOMPARE(t->cellAt(0, 0).firstCursorPosition().block().text(), QStringLiteral("A"));

    // Read-only mode: Tab navigates cells, and at last cell does NOT append a row.
    editor.setReadOnly(true);
    edit->setTextCursor(t->cellAt(2, 1).firstCursorPosition());
    QTest::keyClick(edit, Qt::Key_Tab);
    QCOMPARE(t->rows(), 3);
    editor.setReadOnly(false);
  }

  // 10. Move Row Up/Down & Move Column Left/Right: enablement, rich content (lists,
  //     task markers, alignment, cell background, nested tables, merges), clicked-cell
  //     targeting with preserved multi-cell selection, column width constraints, and single-step
  //     undo/redo.
  {
    editor.setHtml(QStringLiteral("<table border=\"1\">"
                                  "<tr><td style=\"background:#ffeeee;\"><b>R0C0</b></td>"
                                  "<td><ol><li>one</li><li>two</li></ol></td><td>R0C2</td></tr>"
                                  "<tr><td><ul><li>single</li></ul></td>"
                                  "<td><p>lead</p><ul><li>mixed</li></ul></td>"
                                  "<td><table><tr><td>n1</td><td>n2</td></tr></table></td></tr>"
                                  "<tr><td colspan=\"2\">wide</td><td>R2C2</td></tr>"
                                  "</table>"));
    QCoreApplication::processEvents();
    QTextTable *t = qobject_cast<QTextTable *>(doc->rootFrame()->childFrames().first());
    QVERIFY(t != nullptr);
    QCOMPARE(t->rows(), 3);
    QCOMPARE(t->columns(), 3);

    auto cellText = [](const QTextTableCell &p_cell) {
      QStringList lines;
      const QTextBlock last = p_cell.lastCursorPosition().block();
      for (QTextBlock b = p_cell.firstCursorPosition().block(); b.isValid(); b = b.next()) {
        lines.append(b.text());
        if (b == last) {
          break;
        }
      }
      return lines;
    };
    auto cellCenterOf = [&](QTextTable *p_t, int p_r, int p_c) {
      const QTextBlock blk = p_t->cellAt(p_r, p_c).firstCursorPosition().block();
      const QRectF r = layout->blockBoundingRect(blk);
      return QPoint(qRound(r.left() + 4), qRound(r.center().y()));
    };

    // Mark single-item list in (1, 0) as Checked task marker.
    {
      QTextCursor mc(t->cellAt(1, 0).firstCursorPosition());
      QTextBlockFormat bf = mc.blockFormat();
      bf.setMarker(QTextBlockFormat::MarkerType::Checked);
      mc.setBlockFormat(bf);
    }

    // Row 0: MoveRowUp disabled, MoveRowDown enabled.
    {
      auto menu = editor.buildContextMenuAt(cellCenterOf(t, 0, 0));
      QMenu *tm = menu->findChild<QMenu *>(QStringLiteral("vteRichTextTableMenu"));
      QVERIFY(!tm->findChild<QAction *>(QStringLiteral("MoveRowUp"))->isEnabled());
      QVERIFY(tm->findChild<QAction *>(QStringLiteral("MoveRowDown"))->isEnabled());
      QVERIFY(!tm->findChild<QAction *>(QStringLiteral("MoveColumnLeft"))->isEnabled());
      // Col 0 and Col 1 have a colspan=2 in row 2 -> MoveColumnRight disabled on col 0!
      QVERIFY(!tm->findChild<QAction *>(QStringLiteral("MoveColumnRight"))->isEnabled());
    }

    // Move Row 0 Down (swaps with Row 1: numbered list, single checked task list, mixed list,
    // nested table, cell background).
    {
      auto menu = editor.buildContextMenuAt(cellCenterOf(t, 0, 0));
      QMenu *tm = menu->findChild<QMenu *>(QStringLiteral("vteRichTextTableMenu"));
      tm->findChild<QAction *>(QStringLiteral("MoveRowDown"))->trigger();
      QCoreApplication::processEvents();
    }
    // Caret followed moved row to (1, 0).
    QCOMPARE(t->cellAt(edit->textCursor()).row(), 1);
    QCOMPARE(t->cellAt(edit->textCursor()).column(), 0);
    // Row 0 now has single-item checked task list, mixed paragraph+list, and nested table.
    QCOMPARE(cellText(t->cellAt(0, 0)), QStringList({QStringLiteral("single")}));
    QVERIFY(t->cellAt(0, 0).firstCursorPosition().block().textList() != nullptr);
    QCOMPARE(t->cellAt(0, 0).firstCursorPosition().blockFormat().marker(),
             QTextBlockFormat::MarkerType::Checked);
    QCOMPARE(cellText(t->cellAt(0, 1)),
             QStringList({QStringLiteral("lead"), QStringLiteral("mixed")}));
    QVERIFY(t->cellAt(0, 1).firstCursorPosition().block().textList() == nullptr);
    QVERIFY(t->cellAt(0, 1).lastCursorPosition().block().textList() != nullptr);
    QVERIFY(!t->childFrames().isEmpty());
    auto *nested = qobject_cast<QTextTable *>(t->childFrames().first());
    QVERIFY(nested != nullptr);
    QCOMPARE(nested->cellAt(0, 0).firstCursorPosition().block().text(), QStringLiteral("n1"));
    QCOMPARE(nested->cellAt(0, 1).firstCursorPosition().block().text(), QStringLiteral("n2"));
    // Row 1 now has bold R0C0 with #ffeeee bg, and 2-item numbered list with exact block count 2.
    QCOMPARE(cellText(t->cellAt(1, 0)), QStringList({QStringLiteral("R0C0")}));
    QCOMPARE(t->cellAt(1, 0).format().background().color(), QColor(0xff, 0xee, 0xee));
    QCOMPARE(cellText(t->cellAt(1, 1)),
             QStringList({QStringLiteral("one"), QStringLiteral("two")}));
    {
      const QTextBlock item0 = t->cellAt(1, 1).firstCursorPosition().block();
      const QTextBlock item1 = item0.next();
      QVERIFY(item0.textList() != nullptr);
      QCOMPARE(item0.textList()->format().style(), QTextListFormat::ListDecimal);
      QCOMPARE(item1.textList(), item0.textList());
      QCOMPARE(item0.textList()->itemNumber(item0), 0);
      QCOMPARE(item1.textList()->itemNumber(item1), 1);
    }

    // Move Row 2 (with colspan=2) Up (swaps with Row 1).
    edit->setTextCursor(t->cellAt(2, 0).firstCursorPosition());
    editor.moveTableRow(-1);
    QCOMPARE(t->cellAt(1, 0).columnSpan(), 2);
    QCOMPARE(cellText(t->cellAt(1, 0)), QStringList({QStringLiteral("wide")}));
    QCOMPARE(t->cellAt(2, 0).columnSpan(), 1);
    QCOMPARE(cellText(t->cellAt(2, 0)), QStringList({QStringLiteral("R0C0")}));
    QCOMPARE(cellText(t->cellAt(2, 1)),
             QStringList({QStringLiteral("one"), QStringLiteral("two")}));

    // Single-step undo/redo restores previous state cleanly, including list continuity.
    edit->undo();
    QCOMPARE(t->cellAt(2, 0).columnSpan(), 2);
    QCOMPARE(cellText(t->cellAt(1, 0)), QStringList({QStringLiteral("R0C0")}));
    {
      const QTextBlock item0 = t->cellAt(1, 1).firstCursorPosition().block();
      const QTextBlock item1 = item0.next();
      QVERIFY(item0.textList() != nullptr);
      QCOMPARE(item1.textList(), item0.textList());
      QCOMPARE(item0.textList()->itemNumber(item0), 0);
      QCOMPARE(item1.textList()->itemNumber(item1), 1);
    }
    edit->redo();
    QCOMPARE(t->cellAt(1, 0).columnSpan(), 2);
    QCOMPARE(cellText(t->cellAt(2, 0)), QStringList({QStringLiteral("R0C0")}));
    {
      const QTextBlock item0 = t->cellAt(2, 1).firstCursorPosition().block();
      const QTextBlock item1 = item0.next();
      QVERIFY(item0.textList() != nullptr);
      QCOMPARE(item1.textList(), item0.textList());
      QCOMPARE(item0.textList()->itemNumber(item0), 0);
      QCOMPARE(item1.textList()->itemNumber(item1), 1);
    }

    // Move Column Left/Right with rowspan=2 in a column, column width constraints,
    // and clicked-cell targeting under a preserved multi-cell selection.
    editor.setHtml(QStringLiteral("<table border=\"1\">"
                                  "<tr><td rowspan=\"2\">spanCol0</td><td>B0</td><td>C0</td></tr>"
                                  "<tr><td>B1</td><td>C1</td></tr>"
                                  "</table>"));
    QCoreApplication::processEvents();
    t = qobject_cast<QTextTable *>(doc->rootFrame()->childFrames().first());
    QVERIFY(t != nullptr);
    {
      QTextTableFormat tf = t->format();
      tf.setColumnWidthConstraints({QTextLength(QTextLength::PercentageLength, 20),
                                    QTextLength(QTextLength::PercentageLength, 30),
                                    QTextLength(QTextLength::PercentageLength, 50)});
      t->setFormat(tf);
    }
    // Row 0/1 have rowspan=2 -> MoveRowDown on row 0 MUST be disabled.
    {
      auto menu = editor.buildContextMenuAt(cellCenterOf(t, 0, 1));
      QMenu *tm = menu->findChild<QMenu *>(QStringLiteral("vteRichTextTableMenu"));
      QVERIFY(!tm->findChild<QAction *>(QStringLiteral("MoveRowDown"))->isEnabled());
      QVERIFY(tm->findChild<QAction *>(QStringLiteral("MoveColumnLeft"))->isEnabled());
      QVERIFY(tm->findChild<QAction *>(QStringLiteral("MoveColumnRight"))->isEnabled());
    }
    // Select cells (0,1)..(0,2) so active caret endpoint is in col 2, then right-click col 1
    // and trigger MoveColumnLeft: must move clicked col 1 (not active col 2!).
    {
      QTextCursor sel(t->cellAt(0, 1).firstCursorPosition());
      sel.setPosition(t->cellAt(0, 2).lastCursorPosition().position(), QTextCursor::KeepAnchor);
      edit->setTextCursor(sel);
      auto menu = editor.buildContextMenuAt(cellCenterOf(t, 0, 1));
      QMenu *tm = menu->findChild<QMenu *>(QStringLiteral("vteRichTextTableMenu"));
      tm->findChild<QAction *>(QStringLiteral("MoveColumnLeft"))->trigger();
      QCoreApplication::processEvents();
    }
    QCOMPARE(t->cellAt(0, 0).rowSpan(), 1);
    QCOMPARE(cellText(t->cellAt(0, 0)), QStringList({QStringLiteral("B0")}));
    QCOMPARE(cellText(t->cellAt(1, 0)), QStringList({QStringLiteral("B1")}));
    QCOMPARE(t->cellAt(0, 1).rowSpan(), 2);
    QCOMPARE(cellText(t->cellAt(0, 1)), QStringList({QStringLiteral("spanCol0")}));
    QCOMPARE(cellText(t->cellAt(0, 2)), QStringList({QStringLiteral("C0")}));
    QCOMPARE(t->format().columnWidthConstraints()[0].rawValue(), 30.0);
    QCOMPARE(t->format().columnWidthConstraints()[1].rawValue(), 20.0);
    QCOMPARE(t->cellAt(edit->textCursor()).column(), 0);

    edit->undo();
    QCOMPARE(t->cellAt(0, 0).rowSpan(), 2);
    QCOMPARE(t->format().columnWidthConstraints()[0].rawValue(), 20.0);
  }

  // 10b. Cross-cell numbered list created via toggleNumberedList() across 3 rows:
  //      moving the middle row up preserves shared QTextList identity and sequential
  //      itemNumber() 0, 1, 2 across moved and untouched cells, including after undo/redo.
  {
    editor.setHtml(QStringLiteral("<table border=\"1\">"
                                  "<tr><td>first</td><td>x0</td></tr>"
                                  "<tr><td>second</td><td>x1</td></tr>"
                                  "<tr><td>third</td><td>x2</td></tr>"
                                  "</table>"));
    QCoreApplication::processEvents();
    QTextTable *t = qobject_cast<QTextTable *>(doc->rootFrame()->childFrames().first());
    QVERIFY(t != nullptr);
    {
      QTextCursor sel(t->cellAt(0, 0).firstCursorPosition());
      sel.setPosition(t->cellAt(2, 0).lastCursorPosition().position(), QTextCursor::KeepAnchor);
      edit->setTextCursor(sel);
      editor.toggleNumberedList();
    }
    QTextList *sharedList = t->cellAt(0, 0).firstCursorPosition().block().textList();
    QVERIFY(sharedList != nullptr);
    QCOMPARE(t->cellAt(1, 0).firstCursorPosition().block().textList(), sharedList);
    QCOMPARE(t->cellAt(2, 0).firstCursorPosition().block().textList(), sharedList);

    edit->setTextCursor(t->cellAt(1, 0).firstCursorPosition());
    editor.moveTableRow(-1);
    auto verifyCrossCellList = [&](const QStringList &p_expected) {
      const QTextBlock b0 = t->cellAt(0, 0).firstCursorPosition().block();
      const QTextBlock b1 = t->cellAt(1, 0).firstCursorPosition().block();
      const QTextBlock b2 = t->cellAt(2, 0).firstCursorPosition().block();
      QCOMPARE(b0.text(), p_expected[0]);
      QCOMPARE(b1.text(), p_expected[1]);
      QCOMPARE(b2.text(), p_expected[2]);
      QTextList *l0 = b0.textList();
      QVERIFY(l0 != nullptr);
      QCOMPARE(b1.textList(), l0);
      QCOMPARE(b2.textList(), l0);
      QCOMPARE(l0->itemNumber(b0), 0);
      QCOMPARE(l0->itemNumber(b1), 1);
      QCOMPARE(l0->itemNumber(b2), 2);
    };
    verifyCrossCellList(
        {QStringLiteral("second"), QStringLiteral("first"), QStringLiteral("third")});
    edit->undo();
    verifyCrossCellList(
        {QStringLiteral("first"), QStringLiteral("second"), QStringLiteral("third")});
    edit->redo();
    verifyCrossCellList(
        {QStringLiteral("second"), QStringLiteral("first"), QStringLiteral("third")});
  }

  // 11. Resize Table: grow, shrink across 1D & 2D merged cells (partially retained and
  //     completely removed), no-op unchanged dimensions, single-step undo/redo, and modal dialog.
  {
    editor.setHtml(QStringLiteral(
        "<table border=\"1\">"
        "<tr><td rowspan=\"3\" colspan=\"2\">big2d</td><td>r0c2</td><td>r0c3</td></tr>"
        "<tr><td rowspan=\"2\" colspan=\"2\">discarded2d</td></tr>"
        "<tr></tr>"
        "</table>"));
    QCoreApplication::processEvents();
    QTextTable *t = qobject_cast<QTextTable *>(doc->rootFrame()->childFrames().first());
    QVERIFY(t != nullptr);
    QCOMPARE(t->rows(), 3);
    QCOMPARE(t->columns(), 4);

    // Unchanged resize is a no-op (no dirty flag / undo step).
    edit->setTextCursor(t->cellAt(0, 0).firstCursorPosition());
    const int revBefore = doc->revision();
    editor.resizeTable(3, 4);
    QCOMPARE(doc->revision(), revBefore);

    // Shrink to 2x2: big2d survives as 2x2 with anchor content; discarded2d is cleanly removed.
    editor.resizeTable(2, 2);
    QCOMPARE(t->rows(), 2);
    QCOMPARE(t->columns(), 2);
    QCOMPARE(t->cellAt(0, 0).rowSpan(), 2);
    QCOMPARE(t->cellAt(0, 0).columnSpan(), 2);
    QCOMPARE(t->cellAt(0, 0).firstCursorPosition().block().text(), QStringLiteral("big2d"));

    // Single-step undo restores full 3x4 table with both 2D merges.
    edit->undo();
    QCOMPARE(t->rows(), 3);
    QCOMPARE(t->columns(), 4);
    QCOMPARE(t->cellAt(0, 0).rowSpan(), 3);
    QCOMPARE(t->cellAt(0, 0).columnSpan(), 2);
    QCOMPARE(t->cellAt(1, 2).rowSpan(), 2);
    QCOMPARE(t->cellAt(1, 2).columnSpan(), 2);

    // Shrink to 1x1: big2d becomes 1x1 with anchor content.
    editor.resizeTable(1, 1);
    QCOMPARE(t->rows(), 1);
    QCOMPARE(t->columns(), 1);
    QCOMPARE(t->cellAt(0, 0).rowSpan(), 1);
    QCOMPARE(t->cellAt(0, 0).columnSpan(), 1);
    QCOMPARE(t->cellAt(0, 0).firstCursorPosition().block().text(), QStringLiteral("big2d"));

    // Modal Resize Table dialog from context menu: grow from 1x1 to 4x3.
    QTimer::singleShot(0, &editor, []() {
      auto *dlg = qobject_cast<QDialog *>(QApplication::activeModalWidget());
      QVERIFY(dlg != nullptr);
      QCOMPARE(dlg->objectName(), QStringLiteral("RichTextResizeTableDialog"));
      auto *rowSpin = dlg->findChild<QSpinBox *>(QStringLiteral("RowCountSpinBox"));
      auto *colSpin = dlg->findChild<QSpinBox *>(QStringLiteral("ColumnCountSpinBox"));
      QVERIFY(rowSpin && colSpin);
      QCOMPARE(rowSpin->value(), 1);
      QCOMPARE(colSpin->value(), 1);
      rowSpin->setValue(4);
      colSpin->setValue(3);
      dlg->accept();
    });
    const QTextBlock blk0 = t->cellAt(0, 0).firstCursorPosition().block();
    const QRectF r0 = layout->blockBoundingRect(blk0);
    auto menu = editor.buildContextMenuAt(QPoint(qRound(r0.left() + 4), qRound(r0.center().y())));
    QMenu *tm = menu->findChild<QMenu *>(QStringLiteral("vteRichTextTableMenu"));
    tm->findChild<QAction *>(QStringLiteral("ResizeTable"))->trigger();
    QCoreApplication::processEvents();
    QCOMPARE(t->rows(), 4);
    QCOMPARE(t->columns(), 3);

    // Growing columns beside a full-width vertical merge (2x1 with rowspan=2 -> 2x2):
    // anchor content must stay at (0,0) with rowspan=2 and the new right column must be empty.
    editor.setHtml(QStringLiteral(
        "<table border=\"1\"><tr><td rowspan=\"2\">keepLeft</td></tr><tr></tr></table>"));
    QCoreApplication::processEvents();
    t = qobject_cast<QTextTable *>(doc->rootFrame()->childFrames().first());
    QVERIFY(t != nullptr);
    QCOMPARE(t->rows(), 2);
    QCOMPARE(t->columns(), 1);
    QCOMPARE(t->cellAt(0, 0).rowSpan(), 2);
    edit->setTextCursor(t->cellAt(0, 0).firstCursorPosition());
    editor.resizeTable(2, 2);
    QCOMPARE(t->rows(), 2);
    QCOMPARE(t->columns(), 2);
    QCOMPARE(t->cellAt(0, 0).rowSpan(), 2);
    QCOMPARE(t->cellAt(0, 0).firstCursorPosition().block().text(), QStringLiteral("keepLeft"));
    QCOMPARE(t->cellAt(0, 1).firstCursorPosition().block().text(), QString());
    QCOMPARE(t->cellAt(1, 1).firstCursorPosition().block().text(), QString());
  }
}

void TestRichTextEditor::testImageMaxWidthClampingAndContextMenu() {
  class TestableRichTextEditor : public VRichTextEditor {
  public:
    using VRichTextEditor::VRichTextEditor;
    std::unique_ptr<QMenu>
    buildContextMenuAt(const QPoint &p_viewportPos,
                       QContextMenuEvent::Reason p_reason = QContextMenuEvent::Mouse) {
      QContextMenuEvent ev(p_reason, p_viewportPos,
                           getTextEdit()->viewport()->mapToGlobal(p_viewportPos));
      prepareTableContextMenuCursor(&ev);
      std::unique_ptr<QMenu> menu(getTextEdit()->createStandardContextMenu(ev.pos()));
      prependTableMenu(&ev, menu.get());
      prependImageMenu(&ev, menu.get());
      return menu;
    }
  };

  TestableRichTextEditor editor;
  editor.resize(400, 340);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  QCoreApplication::processEvents();

  auto *doc = editor.document();
  auto *edit = editor.getTextEdit();
  auto *layout = doc->documentLayout();

  // Prepare test images:
  // 1) Wide 1200x600 image (2:1 aspect) via addResource(QImage)
  QImage wideImg(1200, 600, QImage::Format_ARGB32);
  wideImg.fill(QColor(0x22, 0x88, 0xcc));
  // 2) HiDPI 200x100 @2x image -> 100x50 logical px via addResource(QImage)
  QImage hidpiImg(200, 100, QImage::Format_ARGB32);
  hidpiImg.setDevicePixelRatio(2.0);
  hidpiImg.fill(QColor(0xee, 0x44, 0x22));
  // 3) Relative file image in QTemporaryDir via setBasePath()
  QTemporaryDir tmpDir;
  QVERIFY(tmpDir.isValid());
  QImage diskImg(80, 40, QImage::Format_ARGB32);
  diskImg.fill(QColor(0x33, 0xaa, 0x55));
  QVERIFY(diskImg.save(tmpDir.filePath(QStringLiteral("rel.png"))));
  editor.setBasePath(tmpDir.path());

  auto registerImgs = [&]() {
    const QUrl base = doc->baseUrl();
    doc->addResource(QTextDocument::ImageResource, QUrl(QStringLiteral("wide.png")), wideImg);
    doc->addResource(QTextDocument::ImageResource, QUrl(QStringLiteral("hidpi.png")), hidpiImg);
    if (!base.isEmpty()) {
      doc->addResource(QTextDocument::ImageResource,
                       base.resolved(QUrl(QStringLiteral("wide.png"))), wideImg);
      doc->addResource(QTextDocument::ImageResource,
                       base.resolved(QUrl(QStringLiteral("hidpi.png"))), hidpiImg);
    }
  };

  auto imageRenderedRect = [&](int p_pos) -> QRectF {
    // Ensure layout is up-to-date before querying QTextLayout line geometry.
    const QTextBlock blk = doc->findBlock(p_pos);
    const QRectF br = layout->blockBoundingRect(blk);
    const QTextLayout *bl = blk.layout();
    if (!bl) {
      return QRectF();
    }
    const int rel = p_pos - blk.position();
    const QTextLine line = bl->lineForTextPosition(rel);
    if (!line.isValid()) {
      return QRectF();
    }
    const qreal x1 = br.left() + line.cursorToX(rel);
    const qreal x2 = br.left() + line.cursorToX(rel + 1);
    return QRectF(QPointF(qMin(x1, x2), br.top() + line.y()), QSizeF(qAbs(x2 - x1), line.height()));
  };

  // 1. Wide image clamped proportionally to viewport without mutating toHtml/dirty/undo.
  registerImgs();
  editor.setHtml(QStringLiteral("<p><img src=\"wide.png\" /></p>"));
  QCoreApplication::processEvents();

  const QString initialHtml = editor.toHtml();
  editor.setModified(false);
  const int initialUndo = doc->availableUndoSteps();

  const QRectF r1 = imageRenderedRect(0);
  QVERIFY2(r1.width() > 50.0, qPrintable(QStringLiteral("r1=(%1,%2 %3x%4) vpW=%5")
                                             .arg(r1.x())
                                             .arg(r1.y())
                                             .arg(r1.width())
                                             .arg(r1.height())
                                             .arg(edit->viewport()->width())));
  QVERIFY(r1.width() <= edit->viewport()->width());
  QVERIFY(qAbs(r1.height() - r1.width() / 2.0) < 8.0);
  QCOMPARE(editor.toHtml(), initialHtml);
  QVERIFY(!editor.isModified());
  QCOMPARE(doc->availableUndoSteps(), initialUndo);

  // 2. Viewport resize dynamically updates clamped width.
  editor.resize(620, 340);
  QCoreApplication::processEvents();
  const QRectF r2 = imageRenderedRect(0);
  QVERIFY(r2.width() > r1.width() + 80.0);
  QVERIFY(r2.width() <= edit->viewport()->width());

  // 3. Explicit m_maxImageWidth caps width; disabling both restores natural 1200px width.
  {
    auto cfgCap = QSharedPointer<RichTextEditorConfig>::create(editor.getConfig());
    cfgCap->m_maxImageWidth = 200;
    editor.setConfig(cfgCap);
    QCoreApplication::processEvents();
    const QRectF rCap = imageRenderedRect(0);
    QVERIFY(qAbs(rCap.width() - 200.0) <= 2.0);

    auto cfgOff = QSharedPointer<RichTextEditorConfig>::create(editor.getConfig());
    cfgOff->m_constrainImageWidthToViewport = false;
    cfgOff->m_maxImageWidth = 0;
    editor.setConfig(cfgOff);
    QCoreApplication::processEvents();
    const QRectF rFull = imageRenderedRect(0);
    QVERIFY(qAbs(rFull.width() - 1200.0) <= 2.0);

    auto cfgOn = QSharedPointer<RichTextEditorConfig>::create(editor.getConfig());
    cfgOn->m_constrainImageWidthToViewport = true;
    editor.setConfig(cfgOn);
    QCoreApplication::processEvents();
  }

  // 4. Loader compatibility: HiDPI @2x logical size, relative file path via setBasePath,
  //    and width-only / height-only authored dimensions preserve aspect ratio.
  {
    editor.setHtml(QStringLiteral("<p><img src=\"hidpi.png\" /></p>"
                                  "<p><img src=\"rel.png\" /></p>"
                                  "<p><img src=\"wide.png\" width=\"160\" /></p>"
                                  "<p><img src=\"wide.png\" height=\"50\" /></p>"));
    registerImgs();
    doc->markContentsDirty(0, doc->characterCount());
    QCoreApplication::processEvents();

    const QRectF rHidpi = imageRenderedRect(doc->findBlockByNumber(0).position());
    QVERIFY(qAbs(rHidpi.width() - 100.0) <= 2.0);

    const QRectF rRel = imageRenderedRect(doc->findBlockByNumber(1).position());
    QVERIFY(qAbs(rRel.width() - 80.0) <= 2.0);

    const QRectF rWidthOnly = imageRenderedRect(doc->findBlockByNumber(2).position());
    QVERIFY(qAbs(rWidthOnly.width() - 160.0) <= 2.0);
    QVERIFY(qAbs(rWidthOnly.height() - 80.0) <= 8.0);

    const QRectF rHeightOnly = imageRenderedRect(doc->findBlockByNumber(3).position());
    QVERIFY(qAbs(rHeightOnly.width() - 100.0) <= 2.0);
  }

  // 5. Clamping inside an indented list and a 2-column table cell respects container width.
  {
    editor.setHtml(
        QStringLiteral("<ul><li><ul><li><img src=\"wide.png\" /></li></ul></li></ul>"
                       "<table><tr><td>A</td><td><img src=\"wide.png\" /></td></tr></table>"));
    registerImgs();
    doc->markContentsDirty(0, doc->characterCount());
    QCoreApplication::processEvents();

    int listImgPos = -1;
    int tableImgPos = -1;
    for (QTextBlock b = doc->firstBlock(); b.isValid(); b = b.next()) {
      const int idx = b.text().indexOf(QChar::ObjectReplacementCharacter);
      if (idx >= 0) {
        QTextCursor c(b);
        if (c.currentTable()) {
          tableImgPos = b.position() + idx;
        } else if (c.currentList()) {
          listImgPos = b.position() + idx;
        }
      }
    }
    QVERIFY(listImgPos >= 0 && tableImgPos >= 0);
    const QRectF rList = imageRenderedRect(listImgPos);
    const QRectF rTable = imageRenderedRect(tableImgPos);
    QVERIFY(rList.width() < edit->viewport()->width() - 40.0);
    QVERIFY(rTable.width() < edit->viewport()->width() / 2.0);
  }

  // 6. Image context menu: exact hit-test, action order, Copy Image, Copy Image Address,
  //    read-only gating, Resize Image... dialog (locked aspect + OK + single undo),
  //    Reset Image Size, Delete Image + undo, and keyboard context menu.
  {
    editor.setHtml(QStringLiteral("<p><img src=\"rel.png\" width=\"120\" height=\"60\" /></p>"));
    QCoreApplication::processEvents();

    const QRectF imgR = imageRenderedRect(0);
    QVERIFY(imgR.width() >= 118.0);

    // Click in blank space well to the right of the image -> NO Image actions.
    auto blankMenu =
        editor.buildContextMenuAt(QPoint(qRound(imgR.right() + 60), qRound(imgR.center().y())));
    QVERIFY(blankMenu->findChild<QMenu *>(QStringLiteral("vteRichTextImageMenu")) == nullptr);
    QVERIFY(blankMenu->findChild<QAction *>(QStringLiteral("ResizeImage")) == nullptr);

    // Click inside the image -> top-level image actions (no submenu) + separator in exact order.
    auto menu = editor.buildContextMenuAt(imgR.center().toPoint());
    QVERIFY(menu->findChild<QMenu *>(QStringLiteral("vteRichTextImageMenu")) == nullptr);
    const QList<QAction *> topActs = menu->actions();
    QVERIFY(topActs.size() >= 6);
    QStringList names;
    for (int i = 0; i < 6; ++i) {
      names.append(topActs[i]->isSeparator() ? QStringLiteral("---") : topActs[i]->objectName());
    }
    const QStringList expected = {
        QStringLiteral("CopyImage"),   QStringLiteral("CopyImageAddress"),
        QStringLiteral("ResizeImage"), QStringLiteral("ResetImageSize"),
        QStringLiteral("DeleteImage"), QStringLiteral("---"),
    };
    QCOMPARE(names, expected);

    // Copy Image & Copy Image Address.
    QApplication::clipboard()->clear();
    menu->findChild<QAction *>(QStringLiteral("CopyImage"))->trigger();
    QVERIFY(!QApplication::clipboard()->image().isNull());
    QCOMPARE(QApplication::clipboard()->image().size(), QSize(80, 40));

    QApplication::clipboard()->clear();
    menu->findChild<QAction *>(QStringLiteral("CopyImageAddress"))->trigger();
    QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("rel.png"));

    // Ctrl+Click on image emits imageActivated.
    QSignalSpy imgActivated(&editor, &VRichTextEditor::imageActivated);
    QTest::mouseClick(edit->viewport(), Qt::LeftButton, Qt::ControlModifier,
                      imgR.center().toPoint());
    QCOMPARE(imgActivated.count(), 1);
    QCOMPARE(imgActivated.first().at(0).value<QImage>().size(), QSize(80, 40));
    QCOMPARE(imgActivated.first().at(1).toString(), QStringLiteral("rel.png"));

    // Read-only mode: Copy actions enabled, Resize/Reset/Delete disabled.
    editor.setReadOnly(true);
    auto roMenu = editor.buildContextMenuAt(imgR.center().toPoint());
    QVERIFY(roMenu->findChild<QAction *>(QStringLiteral("CopyImage"))->isEnabled());
    QVERIFY(roMenu->findChild<QAction *>(QStringLiteral("CopyImageAddress"))->isEnabled());
    QVERIFY(!roMenu->findChild<QAction *>(QStringLiteral("ResizeImage"))->isEnabled());
    QVERIFY(!roMenu->findChild<QAction *>(QStringLiteral("ResetImageSize"))->isEnabled());
    QVERIFY(!roMenu->findChild<QAction *>(QStringLiteral("DeleteImage"))->isEnabled());
    editor.setReadOnly(false);
    // Resize Image... modal dialog: locked aspect ratio (120x60 -> set width 200 -> height 100)
    // and OK applies in one undoable step.
    QTimer::singleShot(0, &editor, [&]() {
      auto *dlg = editor.findChild<QDialog *>(QStringLiteral("vteRichTextResizeImageDialog"));
      QVERIFY(dlg != nullptr);
      auto *wSpin = dlg->findChild<QSpinBox *>(QStringLiteral("WidthSpinBox"));
      auto *hSpin = dlg->findChild<QSpinBox *>(QStringLiteral("HeightSpinBox"));
      QVERIFY(wSpin != nullptr && hSpin != nullptr);
      QCOMPARE(wSpin->value(), 120);
      QCOMPARE(hSpin->value(), 60);
      wSpin->setValue(200);
      QCOMPARE(hSpin->value(), 100);
      dlg->accept();
    });
    menu->findChild<QAction *>(QStringLiteral("ResizeImage"))->trigger();
    QCoreApplication::processEvents();
    edit->setTextCursor(QTextCursor(doc->firstBlock()));
    QCOMPARE(editor.imageAtCursor().m_width, 200);
    QCOMPARE(editor.imageAtCursor().m_height, 100);

    // Single undo restores 120x60.
    edit->undo();
    QCOMPARE(editor.imageAtCursor().m_width, 120);
    QCOMPARE(editor.imageAtCursor().m_height, 60);

    // Keyboard context menu with caret at image + Reset Image Size clears explicit dimensions.
    auto kbMenu = editor.buildContextMenuAt(QPoint(350, 300), QContextMenuEvent::Keyboard);
    QVERIFY(kbMenu->findChild<QAction *>(QStringLiteral("ResetImageSize")) != nullptr);
    QVERIFY(kbMenu->findChild<QAction *>(QStringLiteral("ResetImageSize"))->isEnabled());
    kbMenu->findChild<QAction *>(QStringLiteral("ResetImageSize"))->trigger();
    QCOMPARE(editor.imageAtCursor().m_width, 0);
    QCOMPARE(editor.imageAtCursor().m_height, 0);

    // Delete Image removes image; single undo restores it.
    kbMenu->findChild<QAction *>(QStringLiteral("DeleteImage"))->trigger();
    QVERIFY(editor.imageAtCursor().m_src.isEmpty());
    edit->undo();
    QCOMPARE(editor.imageAtCursor().m_src, QStringLiteral("rel.png"));
  }

  // 7. Narrow fixed-width table with percentage columns and cell spacing clamps image inside
  // budget.
  {
    editor.setHtml(QStringLiteral(
        "<table width=\"180\" cellspacing=\"20\" cellpadding=\"0\" border=\"0\">"
        "<tr><td width=\"50%\">A</td><td width=\"50%\"><img src=\"wide.png\" /></td></tr>"
        "</table>"));
    registerImgs();
    doc->markContentsDirty(0, doc->characterCount());
    QCoreApplication::processEvents();
    int pos = -1;
    for (QTextBlock b = doc->firstBlock(); b.isValid(); b = b.next()) {
      const int idx = b.text().indexOf(QChar::ObjectReplacementCharacter);
      if (idx >= 0) {
        pos = b.position() + idx;
        break;
      }
    }
    QVERIFY(pos >= 0);
    const QRectF rNarrow = imageRenderedRect(pos);
    // 180 - 3*20 spacing = 120 usable -> 50% = 60px per column (minus safety margin).
    QVERIFY(rNarrow.width() > 10.0);
    QVERIFY(rNarrow.width() <= 60.0);
  }

  // 8. Width-only authored image (1200x600 with width=160) initializes Resize dialog to 160x80
  //    (NOT 160x600), and deleting image A while its dialog is open must NOT mutate adjacent B.
  {
    editor.setHtml(QStringLiteral("<p><img src=\"wide.png\" width=\"160\" /><img src=\"rel.png\" "
                                  "width=\"80\" height=\"40\" /></p>"));
    registerImgs();
    doc->markContentsDirty(0, doc->characterCount());
    QCoreApplication::processEvents();

    const QRectF rA = imageRenderedRect(0);
    auto menuA = editor.buildContextMenuAt(rA.center().toPoint());
    QVERIFY(menuA->findChild<QAction *>(QStringLiteral("ResizeImage")) != nullptr);

    // Verify initial dimensions are 160x80, then Cancel leaves document/dirty/undo unchanged.
    editor.setModified(false);
    const QString htmlBeforeCancel = editor.toHtml();
    const int undoBeforeCancel = doc->availableUndoSteps();
    QTimer::singleShot(0, &editor, [&]() {
      auto *dlg = editor.findChild<QDialog *>(QStringLiteral("vteRichTextResizeImageDialog"));
      QVERIFY(dlg != nullptr);
      QCOMPARE(dlg->findChild<QSpinBox *>(QStringLiteral("WidthSpinBox"))->value(), 160);
      QCOMPARE(dlg->findChild<QSpinBox *>(QStringLiteral("HeightSpinBox"))->value(), 80);
      dlg->reject();
    });
    menuA->findChild<QAction *>(QStringLiteral("ResizeImage"))->trigger();
    QCoreApplication::processEvents();
    QCOMPARE(editor.toHtml(), htmlBeforeCancel);
    QVERIFY(!editor.isModified());
    QCOMPARE(doc->availableUndoSteps(), undoBeforeCancel);

    // Now delete image A while its Resize dialog is open and accept -> image B must be untouched!
    QTimer::singleShot(0, &editor, [&]() {
      auto *dlg = editor.findChild<QDialog *>(QStringLiteral("vteRichTextResizeImageDialog"));
      QVERIFY(dlg != nullptr);
      QTextCursor del(doc);
      del.setPosition(0);
      del.setPosition(1, QTextCursor::KeepAnchor);
      del.removeSelectedText();
      dlg->findChild<QSpinBox *>(QStringLiteral("WidthSpinBox"))->setValue(300);
      dlg->accept();
    });
    menuA->findChild<QAction *>(QStringLiteral("ResizeImage"))->trigger();
    QCoreApplication::processEvents();

    // Only image B remains at position 0 with its original 80x40 dimensions.
    edit->setTextCursor(QTextCursor(doc->firstBlock()));
    QCOMPARE(editor.imageAtCursor().m_src, QStringLiteral("rel.png"));
    QCOMPARE(editor.imageAtCursor().m_width, 80);
    QCOMPARE(editor.imageAtCursor().m_height, 40);
  }

  // 9. Mixed-height inline images on the same line: clicking blank space above a small image
  //    beside a taller image must NOT trigger the Image context menu.
  {
    editor.setHtml(QStringLiteral("<p><img src=\"rel.png\" width=\"20\" height=\"20\" /><img "
                                  "src=\"wide.png\" width=\"120\" height=\"120\" /></p>"));
    registerImgs();
    doc->markContentsDirty(0, doc->characterCount());
    QCoreApplication::processEvents();

    const QTextBlock blk = doc->firstBlock();
    const QRectF br = layout->blockBoundingRect(blk);
    // Line height is ~120px; small 20x20 image sits at the baseline near the bottom.
    // Point (br.left() + 10, br.top() + 10) is blank space well above the 20x20 image.
    auto aboveSmallMenu =
        editor.buildContextMenuAt(QPoint(qRound(br.left() + 10), qRound(br.top() + 10)));
    QVERIFY(aboveSmallMenu->findChild<QAction *>(QStringLiteral("ResizeImage")) == nullptr);
  }

  // 10. Editor destruction while Resize dialog is open inside real contextMenuEvent must not crash.
  {
    QPointer<VRichTextEditor> tempEditor(new VRichTextEditor());
    tempEditor->enableInternalContextMenu();
    tempEditor->resize(360, 260);
    tempEditor->setBasePath(tmpDir.path());
    tempEditor->setHtml(
        QStringLiteral("<p><img src=\"rel.png\" width=\"80\" height=\"40\" /></p>"));
    tempEditor->show();
    QVERIFY(QTest::qWaitForWindowExposed(tempEditor));
    QCoreApplication::processEvents();

    // Schedule triggering ResizeImage once the context menu opens, then destroy tempEditor
    // while the Resize dialog's nested event loop is running.
    QTimer::singleShot(50, tempEditor, [tempEditor]() {
      if (!tempEditor) {
        return;
      }
      auto *popup = qobject_cast<QMenu *>(QApplication::activePopupWidget());
      if (!popup) {
        return;
      }
      QAction *resizeAct = popup->findChild<QAction *>(QStringLiteral("ResizeImage"));
      QTimer::singleShot(50, [tempEditor]() {
        if (tempEditor) {
          delete tempEditor.data();
        }
      });
      popup->close();
      if (resizeAct) {
        resizeAct->trigger();
      }
    });
    const QRectF br = tempEditor->document()->documentLayout()->blockBoundingRect(
        tempEditor->document()->firstBlock());
    const QPoint hitPt(qRound(br.left() + 20), qRound(br.center().y()));
    QContextMenuEvent ev(QContextMenuEvent::Mouse, hitPt,
                         tempEditor->getTextEdit()->viewport()->mapToGlobal(hitPt));
    QCoreApplication::sendEvent(tempEditor->getTextEdit()->viewport(), &ev);
    QTRY_VERIFY(tempEditor.isNull());
  }

  // 11. Hover-activated image drag-to-resize handle:
  //     hover cursor, proportional drag + single undo, lower-bound aspect preservation,
  //     Shift-unlocked drag, Escape cancel in Vi mode without breaking shortcut bookkeeping,
  //     0-delta click no-op, mid-drag deletion safety, and read-only gating.
  {
    editor.setInputMode(InputMode::ViMode);
    editor.setHtml(QStringLiteral("<p><img src=\"rel.png\" width=\"120\" height=\"60\" /><img "
                                  "src=\"wide.png\" width=\"80\" height=\"40\" /></p>"));
    registerImgs();
    doc->markContentsDirty(0, doc->characterCount());
    QCoreApplication::processEvents();

    QWidget *vp = edit->viewport();
    const QRectF r = imageRenderedRect(0);
    const QPoint handlePt(qRound(r.right() - 4), qRound(r.bottom() - 4));

    auto sendMouse = [&](QEvent::Type p_type, const QPoint &p_pt, Qt::MouseButton p_btn,
                         Qt::MouseButtons p_btns, Qt::KeyboardModifiers p_mods = Qt::NoModifier) {
      QMouseEvent ev(p_type, QPointF(p_pt), QPointF(vp->mapToGlobal(p_pt)), p_btn, p_btns, p_mods);
      QCoreApplication::sendEvent(vp, &ev);
      QCoreApplication::processEvents();
    };

    // Hover onto image handle -> cursor becomes SizeFDiagCursor.
    sendMouse(QEvent::MouseMove, handlePt, Qt::NoButton, Qt::NoButton);
    QCOMPARE(vp->cursor().shape(), Qt::SizeFDiagCursor);

    // 0-delta click on handle is a strict no-op (no dirty flag, no undo step).
    editor.setModified(false);
    const int undoBeforeClick = doc->availableUndoSteps();
    sendMouse(QEvent::MouseButtonPress, handlePt, Qt::LeftButton, Qt::LeftButton);
    sendMouse(QEvent::MouseButtonRelease, handlePt, Qt::LeftButton, Qt::NoButton);
    QVERIFY(!editor.isModified());
    QCOMPARE(doc->availableUndoSteps(), undoBeforeClick);

    // Proportional drag +80px right -> 120x60 becomes 200x100 in one undoable step.
    sendMouse(QEvent::MouseMove, handlePt, Qt::NoButton, Qt::NoButton);
    sendMouse(QEvent::MouseButtonPress, handlePt, Qt::LeftButton, Qt::LeftButton);
    sendMouse(QEvent::MouseMove, handlePt + QPoint(80, 10), Qt::NoButton, Qt::LeftButton);
    sendMouse(QEvent::MouseButtonRelease, handlePt + QPoint(80, 10), Qt::LeftButton, Qt::NoButton);
    edit->setTextCursor(QTextCursor(doc->firstBlock()));
    QCOMPARE(editor.imageAtCursor().m_width, 200);
    QCOMPARE(editor.imageAtCursor().m_height, 100);

    // Single undo restores 120x60.
    edit->undo();
    edit->setTextCursor(QTextCursor(doc->firstBlock()));
    QCOMPARE(editor.imageAtCursor().m_width, 120);
    QCOMPARE(editor.imageAtCursor().m_height, 60);

    // Lower-bound clamp preserves 2:1 aspect ratio: dragging -110px left must clamp to 32x16, NOT
    // 16x16.
    const QRectF rReset = imageRenderedRect(0);
    const QPoint hReset(qRound(rReset.right() - 4), qRound(rReset.bottom() - 4));
    sendMouse(QEvent::MouseMove, hReset, Qt::NoButton, Qt::NoButton);
    sendMouse(QEvent::MouseButtonPress, hReset, Qt::LeftButton, Qt::LeftButton);
    sendMouse(QEvent::MouseMove, hReset + QPoint(-110, 0), Qt::NoButton, Qt::LeftButton);
    sendMouse(QEvent::MouseButtonRelease, hReset + QPoint(-110, 0), Qt::LeftButton, Qt::NoButton);
    edit->setTextCursor(QTextCursor(doc->firstBlock()));
    QCOMPARE(editor.imageAtCursor().m_width, 32);
    QCOMPARE(editor.imageAtCursor().m_height, 16);
    edit->undo();
    edit->setTextCursor(QTextCursor(doc->firstBlock()));
    QCOMPARE(editor.imageAtCursor().m_width, 120);
    QCOMPARE(editor.imageAtCursor().m_height, 60);

    // Upper-bound clamp also preserves aspect ratio (dragging +20000px clamps 120x60 to
    // 10000x5000).
    sendMouse(QEvent::MouseMove, hReset, Qt::NoButton, Qt::NoButton);
    sendMouse(QEvent::MouseButtonPress, hReset, Qt::LeftButton, Qt::LeftButton);
    sendMouse(QEvent::MouseMove, hReset + QPoint(20000, 0), Qt::NoButton, Qt::LeftButton);
    sendMouse(QEvent::MouseButtonRelease, hReset + QPoint(20000, 0), Qt::LeftButton, Qt::NoButton);
    edit->setTextCursor(QTextCursor(doc->firstBlock()));
    QCOMPARE(editor.imageAtCursor().m_width, 10000);
    QCOMPARE(editor.imageAtCursor().m_height, 5000);
    edit->undo();
    edit->setTextCursor(QTextCursor(doc->firstBlock()));
    QCOMPARE(editor.imageAtCursor().m_width, 120);
    QCOMPARE(editor.imageAtCursor().m_height, 60);

    // Shift-unlocked drag resizes width and height independently (120+40=160, 60+50=110).
    sendMouse(QEvent::MouseMove, hReset, Qt::NoButton, Qt::NoButton);
    sendMouse(QEvent::MouseButtonPress, hReset, Qt::LeftButton, Qt::LeftButton);
    sendMouse(QEvent::MouseMove, hReset + QPoint(40, 50), Qt::NoButton, Qt::LeftButton,
              Qt::ShiftModifier);
    sendMouse(QEvent::MouseButtonRelease, hReset + QPoint(40, 50), Qt::LeftButton, Qt::NoButton,
              Qt::ShiftModifier);
    edit->setTextCursor(QTextCursor(doc->firstBlock()));
    QCOMPARE(editor.imageAtCursor().m_width, 160);
    QCOMPARE(editor.imageAtCursor().m_height, 110);
    edit->undo();
    edit->setTextCursor(QTextCursor(doc->firstBlock()));
    QCOMPARE(editor.imageAtCursor().m_width, 120);
    QCOMPARE(editor.imageAtCursor().m_height, 60);

    // Escape mid-drag in Vi mode (with ShortcutOverride) cancels cleanly without dirtying
    // or breaking subsequent Vi key handling ('l' still moves cursor right).
    editor.setModified(false);
    const int undoBeforeEsc = doc->availableUndoSteps();
    edit->setFocus();
    edit->setTextCursor(QTextCursor(doc->firstBlock()));
    sendMouse(QEvent::MouseMove, hReset, Qt::NoButton, Qt::NoButton);
    sendMouse(QEvent::MouseButtonPress, hReset, Qt::LeftButton, Qt::LeftButton);
    sendMouse(QEvent::MouseMove, hReset + QPoint(60, 30), Qt::NoButton, Qt::LeftButton);
    QKeyEvent escOverride(QEvent::ShortcutOverride, Qt::Key_Escape, Qt::NoModifier);
    QCoreApplication::sendEvent(edit, &escOverride);
    QVERIFY(escOverride.isAccepted());
    QKeyEvent escPress(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
    QCoreApplication::sendEvent(edit, &escPress);
    sendMouse(QEvent::MouseButtonRelease, hReset + QPoint(60, 30), Qt::LeftButton, Qt::NoButton);
    QCOMPARE(editor.imageAtCursor().m_width, 120);
    QCOMPARE(editor.imageAtCursor().m_height, 60);
    QVERIFY(!editor.isModified());
    QCOMPARE(doc->availableUndoSteps(), undoBeforeEsc);
    // Next Vi key 'l' is NOT swallowed.
    QTest::keyClick(edit, Qt::Key_L);
    QCoreApplication::processEvents();
    QCOMPARE(edit->textCursor().position(), 1);

    // Read-only mode suppresses handle cursor and drag-resize.
    editor.setReadOnly(true);
    sendMouse(QEvent::MouseMove, hReset, Qt::NoButton, Qt::NoButton);
    QVERIFY(vp->cursor().shape() != Qt::SizeFDiagCursor);
    sendMouse(QEvent::MouseButtonPress, hReset, Qt::LeftButton, Qt::LeftButton);
    sendMouse(QEvent::MouseMove, hReset + QPoint(50, 25), Qt::NoButton, Qt::LeftButton);
    sendMouse(QEvent::MouseButtonRelease, hReset + QPoint(50, 25), Qt::LeftButton, Qt::NoButton);
    edit->setTextCursor(QTextCursor(doc->firstBlock()));
    QCOMPARE(editor.imageAtCursor().m_width, 120);
    editor.setReadOnly(false);

    // Deleting image A mid-drag invalidates target so adjacent image B (80x40) stays untouched.
    sendMouse(QEvent::MouseMove, hReset, Qt::NoButton, Qt::NoButton);
    sendMouse(QEvent::MouseButtonPress, hReset, Qt::LeftButton, Qt::LeftButton);
    sendMouse(QEvent::MouseMove, hReset + QPoint(60, 30), Qt::NoButton, Qt::LeftButton);
    {
      QTextCursor del(doc);
      del.setPosition(0);
      del.setPosition(1, QTextCursor::KeepAnchor);
      del.removeSelectedText();
    }
    sendMouse(QEvent::MouseButtonRelease, hReset + QPoint(60, 30), Qt::LeftButton, Qt::NoButton);
    edit->setTextCursor(QTextCursor(doc->firstBlock()));
    QCOMPARE(editor.imageAtCursor().m_src, QStringLiteral("wide.png"));
    QCOMPARE(editor.imageAtCursor().m_width, 80);
    QCOMPARE(editor.imageAtCursor().m_height, 40);
  }
}

void TestRichTextEditor::testCheckedTaskListTransitionsAndSelections() {
  VRichTextEditor editor;
  auto *edit = editor.getTextEdit();
  editor.setHtml(QStringLiteral("<p>one</p><p>two</p><p>three</p>"));

  QTextCursor c = edit->textCursor();
  c.select(QTextCursor::Document);
  edit->setTextCursor(c);
  editor.toggleTaskList();

  QTextBlock b0 = editor.document()->findBlockByNumber(0);
  QTextBlock b1 = editor.document()->findBlockByNumber(1);
  QTextBlock b2 = editor.document()->findBlockByNumber(2);
  QTextList *origList = b0.textList();
  QVERIFY(origList != nullptr);
  QCOMPARE(b1.textList(), origList);
  QCOMPARE(b2.textList(), origList);
  QCOMPARE(b0.blockFormat().marker(), QTextBlockFormat::MarkerType::Unchecked);
  QCOMPARE(b1.blockFormat().marker(), QTextBlockFormat::MarkerType::Unchecked);
  QCOMPARE(b2.blockFormat().marker(), QTextBlockFormat::MarkerType::Unchecked);

  // Check only the middle item: preserves QTextList and leaves neighbors unchecked.
  edit->setTextCursor(QTextCursor(b1));
  editor.toggleCheckedTaskList();
  QVERIFY(editor.formatState().m_checkedTaskList);
  QVERIFY(!editor.formatState().m_taskList);
  QCOMPARE(editor.document()->findBlockByNumber(0).textList(), origList);
  QCOMPARE(editor.document()->findBlockByNumber(1).textList(), origList);
  QCOMPARE(editor.document()->findBlockByNumber(2).textList(), origList);
  QCOMPARE(editor.document()->findBlockByNumber(0).blockFormat().marker(),
           QTextBlockFormat::MarkerType::Unchecked);
  QCOMPARE(editor.document()->findBlockByNumber(1).blockFormat().marker(),
           QTextBlockFormat::MarkerType::Checked);
  QCOMPARE(editor.document()->findBlockByNumber(2).blockFormat().marker(),
           QTextBlockFormat::MarkerType::Unchecked);

  // Mixed selection (unchecked b0 + checked b1), both directions.
  auto selectRange = [&](int p_anchor, int p_pos) {
    QTextCursor sc(editor.document());
    sc.setPosition(p_anchor);
    sc.setPosition(p_pos, QTextCursor::KeepAnchor);
    edit->setTextCursor(sc);
  };
  selectRange(editor.document()->findBlockByNumber(0).position(),
              editor.document()->findBlockByNumber(1).position() + 1);
  editor.toggleCheckedTaskList();
  QCOMPARE(editor.document()->findBlockByNumber(0).blockFormat().marker(),
           QTextBlockFormat::MarkerType::Checked);
  QCOMPARE(editor.document()->findBlockByNumber(1).blockFormat().marker(),
           QTextBlockFormat::MarkerType::Checked);

  // One undo restores b0 to Unchecked.
  edit->undo();
  QCOMPARE(editor.document()->findBlockByNumber(0).blockFormat().marker(),
           QTextBlockFormat::MarkerType::Unchecked);
  QCOMPARE(editor.document()->findBlockByNumber(1).blockFormat().marker(),
           QTextBlockFormat::MarkerType::Checked);

  // Reverse selection direction.
  selectRange(editor.document()->findBlockByNumber(1).position() + 1,
              editor.document()->findBlockByNumber(0).position());
  editor.toggleCheckedTaskList();
  QCOMPARE(editor.document()->findBlockByNumber(0).blockFormat().marker(),
           QTextBlockFormat::MarkerType::Checked);
  QCOMPARE(editor.document()->findBlockByNumber(1).blockFormat().marker(),
           QTextBlockFormat::MarkerType::Checked);

  // Selection on plain paragraphs ending at next paragraph start does not include trailing block.
  VRichTextEditor plainEditor;
  plainEditor.setHtml(QStringLiteral("<p>alpha</p><p>beta</p><p>gamma</p>"));
  QTextCursor plainSel(plainEditor.document());
  plainSel.setPosition(plainEditor.document()->findBlockByNumber(0).position());
  plainSel.setPosition(plainEditor.document()->findBlockByNumber(2).position(),
                       QTextCursor::KeepAnchor);
  plainEditor.getTextEdit()->setTextCursor(plainSel);
  plainEditor.toggleCheckedTaskList();
  QVERIFY(plainEditor.document()->findBlockByNumber(0).textList() != nullptr);
  QCOMPARE(plainEditor.document()->findBlockByNumber(0).blockFormat().marker(),
           QTextBlockFormat::MarkerType::Checked);
  QVERIFY(plainEditor.document()->findBlockByNumber(1).textList() != nullptr);
  QCOMPARE(plainEditor.document()->findBlockByNumber(1).blockFormat().marker(),
           QTextBlockFormat::MarkerType::Checked);
  QVERIFY(plainEditor.document()->findBlockByNumber(2).textList() == nullptr);
  QCOMPARE(plainEditor.document()->findBlockByNumber(2).blockFormat().marker(),
           QTextBlockFormat::MarkerType::NoMarker);

  // Rectangular table selection with trailing empty paragraph inside cell.
  VRichTextEditor cellEditor;
  cellEditor.insertTable(2, 2);
  auto *cellTable = cellEditor.getTextEdit()->textCursor().currentTable();
  QVERIFY(cellTable != nullptr);
  {
    QTextCursor cellCur = cellTable->cellAt(0, 0).firstCursorPosition();
    cellCur.insertText(QStringLiteral("line1"));
    cellCur.insertBlock();
    QTextCursor r1c0 = cellTable->cellAt(1, 0).firstCursorPosition();
    r1c0.insertText(QStringLiteral("row2"));
  }
  QTextCursor rectSel = cellTable->cellAt(0, 0).firstCursorPosition();
  rectSel.setPosition(cellTable->cellAt(1, 0).firstPosition(), QTextCursor::KeepAnchor);
  cellEditor.getTextEdit()->setTextCursor(rectSel);
  QVERIFY(rectSel.hasComplexSelection());
  cellEditor.toggleCheckedTaskList();
  QCOMPARE(cellTable->cellAt(0, 0).firstCursorPosition().block().blockFormat().marker(),
           QTextBlockFormat::MarkerType::Checked);
  QCOMPARE(cellTable->cellAt(0, 0).firstCursorPosition().block().next().blockFormat().marker(),
           QTextBlockFormat::MarkerType::Checked);
  cellEditor.toggleCheckedTaskList();
  QVERIFY(cellTable->cellAt(0, 0).firstCursorPosition().block().textList() == nullptr);
  QVERIFY(cellTable->cellAt(0, 0).firstCursorPosition().block().next().textList() == nullptr);
  cellEditor.getTextEdit()->undo();
  QCOMPARE(cellTable->cellAt(0, 0).firstCursorPosition().block().blockFormat().marker(),
           QTextBlockFormat::MarkerType::Checked);
  QCOMPARE(cellTable->cellAt(0, 0).firstCursorPosition().block().next().blockFormat().marker(),
           QTextBlockFormat::MarkerType::Checked);
}

void TestRichTextEditor::testTaskMarkerPainting() {
  VRichTextEditor editor;
  editor.resize(520, 260);
  auto *edit = editor.getTextEdit();
  auto *doc = editor.document();
  editor.setHtml(QStringLiteral("<p>Unchecked</p><p>Checked</p><p>Bullet</p>"));
  auto cursor = edit->textCursor();
  cursor.select(QTextCursor::Document);
  edit->setTextCursor(cursor);
  editor.toggleBulletList();
  edit->setTextCursor(QTextCursor(doc->firstBlock()));
  editor.toggleTaskList();
  edit->setTextCursor(QTextCursor(doc->firstBlock().next()));
  editor.toggleCheckedTaskList();
  editor.show();
  QCoreApplication::processEvents();

  const QColor accent = edit->palette().color(QPalette::Active, QPalette::Accent);
  const auto accentBounds = [&](const QImage &p_image, const QTextBlock &p_block) {
    const auto caret = edit->cursorRect(QTextCursor(p_block));
    const QRect gutter =
        QRect(0, caret.top(), caret.left() - 1, caret.height()).intersected(p_image.rect());
    QRect result;
    for (int y = gutter.top(); y <= gutter.bottom(); ++y) {
      for (int x = gutter.left(); x <= gutter.right(); ++x) {
        if (p_image.pixelColor(x, y) == accent) {
          result |= QRect(x, y, 1, 1);
        }
      }
    }
    return result;
  };
  const auto render = [&] {
    QImage image(edit->viewport()->size(), QImage::Format_ARGB32_Premultiplied);
    edit->viewport()->render(&image);
    return image;
  };
  const auto html = editor.toHtml();
  const int revision = doc->revision();
  const auto image = render();
  const auto first = doc->firstBlock();
  const auto second = first.next();
  const auto checked = accentBounds(image, second);
  QVERIFY(checked.width() >= 6);
  QVERIFY(accentBounds(image, first).isEmpty());
  QVERIFY(accentBounds(image, second.next()).isEmpty());
  const auto unchecked = checked.translated(0, edit->cursorRect(QTextCursor(first)).top() -
                                                   edit->cursorRect(QTextCursor(second)).top());
  QVERIFY(image.pixelColor(unchecked.center()) !=
          image.pixelColor(unchecked.left(), unchecked.center().y()));
  QCOMPARE(editor.toHtml(), html);
  QCOMPARE(doc->revision(), revision);

  QTest::mouseClick(edit->viewport(), Qt::LeftButton, Qt::NoModifier, unchecked.center());
  QCOMPARE(first.blockFormat().marker(), QTextBlockFormat::MarkerType::Checked);
  QVERIFY(!accentBounds(render(), first).isEmpty());
  edit->undo();
  QCOMPARE(first.blockFormat().marker(), QTextBlockFormat::MarkerType::Unchecked);
  editor.setReadOnly(true);
  QTest::mouseClick(edit->viewport(), Qt::LeftButton, Qt::NoModifier, checked.center());
  QCOMPARE(second.blockFormat().marker(), QTextBlockFormat::MarkerType::Checked);
  editor.zoom(6);
  QVERIFY(accentBounds(render(), second).width() > checked.width());

  // A wrapped task's gutter must not acquire a patch of cursor-line color
  // when the caret moves from a continuation line to the first visual line.
  auto config = QSharedPointer<RichTextEditorConfig>::create();
  config->m_highlightCursorLine = true;
  config->m_lineSpacing = 1.5;
  editor.setConfig(config);
  editor.setReadOnly(false);
  editor.setHtml(QStringLiteral("<ul><li class=\"unchecked\">") +
                 QStringLiteral("wrapped text ").repeated(12) + QStringLiteral("</li></ul>"));
  edit->moveCursor(QTextCursor::Start);
  QCoreApplication::processEvents();
  const auto startRect = edit->cursorRect();
  const QRect gutter(0, startRect.top(), startRect.left() - 2, startRect.height());
  const auto active = render().copy(gutter);
  edit->moveCursor(QTextCursor::Down);
  QCoreApplication::processEvents();
  QVERIFY(edit->cursorRect().top() > startRect.top());
  QCOMPARE(render().copy(gutter), active);
}

void TestRichTextEditor::testFailClosedResourceLoadingAndPrinting() {
  QTemporaryDir tempDir;
  QVERIFY(tempDir.isValid());
  const QString forbiddenPath = tempDir.filePath(QStringLiteral("secret.png"));
  QImage secretImg(16, 16, QImage::Format_ARGB32);
  secretImg.fill(Qt::red);
  QVERIFY(secretImg.save(forbiddenPath, "PNG"));

  QImage imgA(12, 12, QImage::Format_ARGB32);
  imgA.fill(Qt::green);
  QImage imgB(20, 20, QImage::Format_ARGB32);
  imgB.fill(Qt::blue);

  VRichTextEditor editor;
  QSignalSpy contentsSpy(editor.getTextEdit(), &VTextEdit::contentsChanged);
  editor.setResourceLoader([&](int p_type, const QUrl &p_url) -> QVariant {
    if (p_type == QTextDocument::ImageResource &&
        p_url == QUrl(QStringLiteral("vxnote://note/pic.png"))) {
      return QVariant::fromValue(imgA);
    }
    return QVariant();
  });

  const QString svgDataUri = QStringLiteral(
      "data:image/svg+xml;base64,PHN2ZyB4bWxucz0iaHR0cDovL3d3dy53My5vcmcvMjAwMC9zdmciLz4=");
  editor.setHtml(QStringLiteral("<p><img src=\"pic.png\"/><img src=\"%1\"/><img src=\"%2\"/></p>")
                     .arg(forbiddenPath, svgDataUri));

  // Allowed asset resolves to imgA (12x12); forbidden local path and SVG data URI are denied.
  const QVariant rA =
      editor.document()->resource(QTextDocument::ImageResource, QUrl(QStringLiteral("pic.png")));
  QVERIFY(rA.isValid());
  QCOMPARE(qvariant_cast<QImage>(rA).size(), QSize(12, 12));
  QVERIFY(
      !editor.document()->resource(QTextDocument::ImageResource, QUrl(forbiddenPath)).isValid());
  QVERIFY(!editor.document()->resource(QTextDocument::ImageResource, QUrl(svgDataUri)).isValid());

  // Rebinding loader without setHtml() invalidates cache and preserves content/undo.
  {
    QTextCursor c = editor.getTextEdit()->textCursor();
    c.movePosition(QTextCursor::End);
    c.insertText(QStringLiteral("edited"));
  }
  QVERIFY(contentsSpy.count() > 0);
  QVERIFY(editor.document()->isUndoAvailable());
  editor.setResourceLoader([&](int p_type, const QUrl &p_url) -> QVariant {
    if (p_type == QTextDocument::ImageResource &&
        p_url == QUrl(QStringLiteral("vxnote://note/pic.png"))) {
      return QVariant::fromValue(imgB);
    }
    return QVariant();
  });
  QVERIFY(editor.document()->isUndoAvailable());
  const QVariant rB =
      editor.document()->resource(QTextDocument::ImageResource, QUrl(QStringLiteral("pic.png")));
  QVERIFY(rB.isValid());
  QCOMPARE(qvariant_cast<QImage>(rB).size(), QSize(20, 20));

  // Pre-loader native resource (both file:// and relative path) is revoked when a denying
  // ResourceLoader is installed.
  {
    VRichTextEditor preEditor;
    const QUrl localUrl = QUrl::fromLocalFile(forbiddenPath);
    preEditor.setHtml(QStringLiteral("<p><img src=\"%1\"/></p>").arg(localUrl.toString()));
    QVERIFY(preEditor.document()->resource(QTextDocument::ImageResource, localUrl).isValid());
    preEditor.setResourceLoader([](int, const QUrl &) -> QVariant { return QVariant(); });
    QVERIFY(!preEditor.document()->resource(QTextDocument::ImageResource, localUrl).isValid());
  }
  {
    const QString prevCwd = QDir::currentPath();
    QVERIFY(QDir::setCurrent(tempDir.path()));
    auto restoreCwd = qScopeGuard([&]() { QDir::setCurrent(prevCwd); });
    VRichTextEditor relEditor;
    const QUrl relUrl(QStringLiteral("secret.png"));
    relEditor.setHtml(QStringLiteral("<p><img src=\"secret.png\"/></p>"));
    QVERIFY(relEditor.document()->resource(QTextDocument::ImageResource, relUrl).isValid());
    relEditor.setResourceLoader([](int, const QUrl &) -> QVariant { return QVariant(); });
    QVERIFY(!relEditor.document()->resource(QTextDocument::ImageResource, relUrl).isValid());
  }

  // Fail-closed printing: verify defaultResourceProvider is never called, allowed image is
  // loaded during each print, and printer DPI scales image geometry to constant physical size.
  const auto prevProvider = QTextDocument::defaultResourceProvider();
  bool defaultProviderCalled = false;
  QTextDocument::setDefaultResourceProvider([&](const QUrl &) -> QVariant {
    defaultProviderCalled = true;
    return QVariant();
  });
  auto restoreProvider =
      qScopeGuard([&]() { QTextDocument::setDefaultResourceProvider(prevProvider); });

  int allowedPrintLoads = 0;
  editor.setResourceLoader([&](int p_type, const QUrl &p_url) -> QVariant {
    if (p_type == QTextDocument::ImageResource &&
        p_url == QUrl(QStringLiteral("vxnote://note/pic.png"))) {
      ++allowedPrintLoads;
      return QVariant::fromValue(imgB);
    }
    return QVariant();
  });
  QCoreApplication::processEvents();

  allowedPrintLoads = 0;
  const QString pdfLowPath = tempDir.filePath(QStringLiteral("out_150.pdf"));
  QPdfWriter pdfLow(pdfLowPath);
  pdfLow.setResolution(150);
  editor.print(&pdfLow);
  QVERIFY(QFileInfo(pdfLowPath).exists() && QFileInfo(pdfLowPath).size() > 0);
  QVERIFY(!defaultProviderCalled);
  QVERIFY(allowedPrintLoads > 0);

  allowedPrintLoads = 0;
  const QString pdfHighPath = tempDir.filePath(QStringLiteral("out_300.pdf"));
  QPdfWriter pdfHigh(pdfHighPath);
  pdfHigh.setResolution(300);
  editor.print(&pdfHigh);
  QVERIFY(QFileInfo(pdfHighPath).exists() && QFileInfo(pdfHighPath).size() > 0);
  QVERIFY(!defaultProviderCalled);
  QVERIFY(allowedPrintLoads > 0);
}

void TestRichTextEditor::testLiveThemeSwitchUpdatesAllRichTextElements() {
  const auto lightTheme = Theme::createThemeFromContent(QStringLiteral(R"({
    "metadata": {"type": "vtextedit", "name": "LightRT"},
    "editor-styles": {"Text": {"text-color": "#222222", "background-color": "#ffffff"}},
    "richtext-styles": {
      "CodeBlock": {"background-color": "#f5f5f5", "padding-top": 8, "padding-bottom": 8, "padding-left": 12, "padding-right": 12},
      "InlineCode": {"text-color": "#881122", "background-color": "#f5f5f5"},
      "Blockquote": {"text-color": "#555555", "margin-left": 24, "margin-right": 24, "border-left": "4px solid #cccccc"},
      "Link": {"text-color": "#0066cc", "underline": true}
    }
  })"));
  const auto darkTheme = Theme::createThemeFromContent(QStringLiteral(R"({
    "metadata": {"type": "vtextedit", "name": "DarkRT"},
    "editor-styles": {"Text": {"text-color": "#dddddd", "background-color": "#1e1e1e"}},
    "richtext-styles": {
      "CodeBlock": {"background-color": "#161616", "padding-top": 8, "padding-bottom": 8, "padding-left": 12, "padding-right": 12},
      "InlineCode": {"background-color": "#2d323b"},
      "Blockquote": {"text-color": "#aaaaaa", "margin-left": 24, "margin-right": 24, "border-left": "4px solid #7a7a7a"},
      "Link": {"text-color": "#77c9ff", "underline": true}
    }
  })"));
  QVERIFY(lightTheme && darkTheme);

  auto lightCfg = QSharedPointer<RichTextEditorConfig>::create();
  lightCfg->m_theme = lightTheme;
  VRichTextEditor editor(lightCfg);
  editor.resize(480, 320);
  editor.setHtml(
      QStringLiteral("<p>text <code>ic</code> <code style=\"color:#00aa00;\">auth</code> "
                     "<a href=\"https://vnote.fun\">lnk</a></p>"
                     "<blockquote><p>quoted</p></blockquote>"
                     "<pre class=\"language-cpp\">int x = 1;</pre>"
                     "<pre class=\"language-python\">"
                     "very_long_unwrapped_python_identifier_that_forces_horizontal_scrollbar_past_"
                     "viewport_width_0123456789_0123456789_0123456789 = 42</pre>"));
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  QCoreApplication::processEvents();

  // Add an edit so undo stack is populated, then mark clean to verify savepoint preservation.
  {
    QTextCursor c = editor.getTextEdit()->textCursor();
    c.movePosition(QTextCursor::End);
    c.insertText(QStringLiteral("\nint y = 2;"));
  }
  editor.setModified(false);
  const QString htmlBefore = editor.toHtml();
  const int undoBefore = editor.document()->availableUndoSteps();
  QVERIFY(undoBefore > 0);

  auto darkCfg = QSharedPointer<RichTextEditorConfig>::create(*lightCfg);
  darkCfg->m_theme = darkTheme;
  editor.setConfig(darkCfg);
  QCoreApplication::processEvents();

  // Undo stack, clean modified state, and serialized HTML are untouched across theme switch.
  QCOMPARE(editor.document()->availableUndoSteps(), undoBefore);
  QVERIFY(!editor.isModified());
  QCOMPARE(editor.toHtml(), htmlBefore);

  // Inline code (bg updated, omitted fg falls back to dark base fg #dddddd), authored inline-code
  // fg (#00aa00) NOT overridden, link fg updated, and blockquote fg updated.
  const QTextBlock p0 = editor.document()->findBlockByNumber(0);
  QVERIFY(p0.layout() != nullptr);
  const auto fmts = p0.layout()->formats();
  const int icPos = p0.text().indexOf(QStringLiteral("ic"));
  const int authPos = p0.text().indexOf(QStringLiteral("auth"));
  const int lnkPos = p0.text().indexOf(QStringLiteral("lnk"));
  bool sawDarkIcBg = false;
  bool sawDarkIcFg = false;
  bool authoredOverridden = false;
  bool sawDarkLinkFg = false;
  for (const auto &r : fmts) {
    if (r.start <= icPos && icPos < r.start + r.length) {
      if (r.format.background().color() == QColor(0x2d, 0x32, 0x3b)) {
        sawDarkIcBg = true;
      }
      if (r.format.foreground().color() == QColor(0xdd, 0xdd, 0xdd)) {
        sawDarkIcFg = true;
      }
    }
    if (r.start <= authPos && authPos < r.start + r.length &&
        r.format.hasProperty(QTextFormat::ForegroundBrush)) {
      authoredOverridden = true;
    }
    if (r.start <= lnkPos && lnkPos < r.start + r.length &&
        r.format.foreground().color() == QColor(0x77, 0xc9, 0xff)) {
      sawDarkLinkFg = true;
    }
  }
  QVERIFY(sawDarkIcBg);
  QVERIFY(sawDarkIcFg);
  QVERIFY(!authoredOverridden);
  QVERIFY(sawDarkLinkFg);

  // Blockquote foreground updates to dark theme #aaaaaa.
  const QTextBlock bq = editor.document()->findBlockByNumber(1);
  bool sawDarkBqFg = false;
  for (const auto &r : bq.layout()->formats()) {
    if (r.format.foreground().color() == QColor(0xaa, 0xaa, 0xaa)) {
      sawDarkBqFg = true;
    }
  }
  QVERIFY(sawDarkBqFg);

  // Code block paints with the new dark theme background and clips FullWidthSelection
  // cleanly at the code-block group's right padding edge (both unscrolled and scrolled right).
  auto *hsb = editor.getTextEdit()->horizontalScrollBar();
  QVERIFY(hsb != nullptr && hsb->maximum() > 0);
  const QTextBlock cb = editor.document()->findBlockByNumber(2);
  const QRectF cbRect = editor.document()->documentLayout()->blockBoundingRect(cb);
  const auto cbFmt = cb.blockFormat();
  const qreal cbPadRight = cbRect.left() + cbFmt.leftMargin() + cbRect.width() + 12.0;
  // Check unscrolled outer margin first, then scrolled right.
  const QImage grabUnscrolled = editor.getTextEdit()->viewport()->grab().toImage();
  const int unscrolledOutX = qRound(cbPadRight + 4.0);
  if (unscrolledOutX < grabUnscrolled.width()) {
    QCOMPARE(grabUnscrolled.pixelColor(unscrolledOutX, qRound(cbRect.center().y())),
             QColor(0x1e, 0x1e, 0x1e));
  }
  const int scrollStep = qMin(hsb->maximum(), 60);
  hsb->setValue(scrollStep);
  QCoreApplication::processEvents();
  const QImage grab = editor.getTextEdit()->viewport()->grab().toImage();
  const int insideX = qRound(cbPadRight - scrollStep - 16.0);
  const int outsideX = qRound(cbPadRight - scrollStep + 10.0);
  const int bodyY = qRound(cbRect.center().y());
  const int topPadY = qRound(cbRect.top() - 4.0);
  QVERIFY(insideX >= 0 && insideX < grab.width());
  QVERIFY(outsideX >= 0 && outsideX < grab.width());
  QVERIFY(topPadY >= 0 && bodyY < grab.height());
  QCOMPARE(grab.pixelColor(insideX, bodyY), QColor(0x16, 0x16, 0x16));
  QCOMPARE(grab.pixelColor(insideX, topPadY), QColor(0x16, 0x16, 0x16));
  QCOMPARE(grab.pixelColor(outsideX, bodyY), QColor(0x1e, 0x1e, 0x1e));
  QCOMPARE(grab.pixelColor(outsideX, topPadY), QColor(0x1e, 0x1e, 0x1e));

  // Switch back to light theme: code block background returns to #f5f5f5 and outer area to #ffffff.
  editor.setConfig(lightCfg);
  QCoreApplication::processEvents();
  QCOMPARE(editor.document()->availableUndoSteps(), undoBefore);
  QVERIFY(!editor.isModified());
  const QImage grabLight = editor.getTextEdit()->viewport()->grab().toImage();
  QCOMPARE(grabLight.pixelColor(insideX, bodyY), QColor(0xf5, 0xf5, 0xf5));
  QCOMPARE(grabLight.pixelColor(outsideX, bodyY), QColor(0xff, 0xff, 0xff));

  editor.getTextEdit()->undo();

  // Transparent authored body background still erases FullWidthSelection bleed to palette Base.
  {
    VRichTextEditor transEd(lightCfg);
    transEd.resize(480, 200);
    transEd.setHtml(QStringLiteral(
        "<body style=\"background-color:transparent;\">"
        "<pre class=\"language-cpp\">int a = 1;</pre>"
        "<pre class=\"language-python\">"
        "very_long_unwrapped_python_identifier_that_forces_horizontal_scrollbar_past_"
        "viewport_width_0123456789_0123456789 = 1</pre></body>"));
    transEd.show();
    QVERIFY(QTest::qWaitForWindowExposed(&transEd));
    QCoreApplication::processEvents();
    transEd.setConfig(darkCfg);
    QCoreApplication::processEvents();
    auto *thsb = transEd.getTextEdit()->horizontalScrollBar();
    QVERIFY(thsb != nullptr && thsb->maximum() > 0);
    const int tStep = qMin(thsb->maximum(), 60);
    thsb->setValue(tStep);
    QCoreApplication::processEvents();
    const QTextBlock tcb = transEd.document()->findBlockByNumber(0);
    const QRectF tRect = transEd.document()->documentLayout()->blockBoundingRect(tcb);
    const qreal tPadR = tRect.left() + tcb.blockFormat().leftMargin() + tRect.width() + 12.0;
    const QImage tGrab = transEd.getTextEdit()->viewport()->grab().toImage();
    const int tOutX = qRound(tPadR - tStep + 10.0);
    QVERIFY(tOutX >= 0 && tOutX < tGrab.width());
    QCOMPARE(tGrab.pixelColor(tOutX, qRound(tRect.center().y())), QColor(0x1e, 0x1e, 0x1e));
  }
  QVERIFY(editor.isModified());
  QVERIFY(editor.document()->isRedoAvailable());
  editor.getTextEdit()->redo();
  QVERIFY(!editor.isModified());
}

void TestRichTextEditor::testContentsChangedEmitsForKeystrokesCodeBlocksAndFormatting() {
  VRichTextEditor editor;
  auto *edit = editor.getTextEdit();
  auto *doc = editor.document();
  editor.setHtml(QStringLiteral("<p>hello</p><pre class=\"language-cpp\">line0</pre><p></p>"));
  doc->clearUndoRedoStacks();
  editor.setModified(false);
  editor.resize(400, 300);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  edit->setFocus();

  QSignalSpy spy(edit, &VTextEdit::contentsChanged);

  // 1. Single keystroke in plain prose emits contentsChanged exactly once and marks modified.
  edit->setTextCursor(QTextCursor(doc->findBlockByNumber(0)));
  QTest::keyClicks(edit, QStringLiteral("x"));
  QCOMPARE(spy.count(), 1);
  QVERIFY(editor.isModified());

  // 2. Empty begin/endEditBlock and joinPreviousEditBlock/endEditBlock emit zero signals.
  spy.clear();
  {
    QTextCursor c(doc);
    c.beginEditBlock();
    c.endEditBlock();
    c.joinPreviousEditBlock();
    c.endEditBlock();
  }
  QCOMPARE(spy.count(), 0);

  // 3. Pressing Return inside a code block (which normalizes outer margins) emits exactly once,
  //    joins the undo step, and preserves redo.
  spy.clear();
  {
    QTextCursor c(doc->findBlockByNumber(1));
    c.movePosition(QTextCursor::EndOfBlock);
    edit->setTextCursor(c);
  }
  QTest::keyClick(edit, Qt::Key_Return);
  QCOMPARE(spy.count(), 1);
  QCOMPARE(doc->findBlockByNumber(1).blockFormat().bottomMargin(), 0.0);
  QVERIFY(doc->findBlockByNumber(2).blockFormat().bottomMargin() > 0.0);
  spy.clear();
  edit->undo();
  QCOMPARE(spy.count(), 1);
  QVERIFY(doc->isRedoAvailable());
  spy.clear();
  edit->redo();
  QCOMPARE(spy.count(), 1);

  // 4. Formatting on empty paragraph (task list) and selected text (bold) emit contentsChanged.
  spy.clear();
  edit->setTextCursor(QTextCursor(doc->lastBlock()));
  editor.toggleTaskList();
  QCOMPARE(spy.count(), 1);
  spy.clear();
  {
    QTextCursor c(doc->findBlockByNumber(0));
    c.movePosition(QTextCursor::EndOfBlock, QTextCursor::KeepAnchor);
    edit->setTextCursor(c);
  }
  editor.toggleBold();
  QCOMPARE(spy.count(), 1);
}

void TestRichTextEditor::testThemePortableHtmlSerializationAndProvenance() {
  const QString lightThemeJson = QStringLiteral(R"({
    "metadata": { "type": "vtextedit", "name": "LightPortable" },
    "editor-styles": { "Text": { "text-color": "#222222", "background-color": "#ffffff" } },
    "richtext-styles": {
      "CodeBlock": {
        "text-color": "#333333",
        "background-color": "#f5f5f5",
        "margin-top": 8, "margin-bottom": 8, "margin-left": 8, "margin-right": 8
      },
      "InlineCode": { "text-color": "#881122", "background-color": "#eeeeee" },
      "Blockquote": {
        "text-color": "#666666",
        "background-color": "#f8f8f8",
        "border-left": "4px solid #999999"
      },
      "Link": { "text-color": "#0066cc", "underline": true }
    }
  })");
  const QString darkThemeJson = QStringLiteral(R"({
    "metadata": { "type": "vtextedit", "name": "DarkPortable" },
    "editor-styles": { "Text": { "text-color": "#e0e0e0", "background-color": "#1e1e1e" } },
    "richtext-styles": {
      "CodeBlock": {
        "text-color": "#cccccc",
        "background-color": "#161616",
        "margin-top": 8, "margin-bottom": 8, "margin-left": 8, "margin-right": 8
      },
      "InlineCode": { "text-color": "#ff8899", "background-color": "#2d323b" },
      "Blockquote": {
        "text-color": "#aaaaaa",
        "background-color": "#252525",
        "border-left": "4px solid #44aaff"
      },
      "Link": { "text-color": "#77c9ff", "underline": true }
    }
  })");

  auto lightCfg = QSharedPointer<RichTextEditorConfig>::create();
  lightCfg->m_theme = Theme::createThemeFromContent(lightThemeJson);
  QVERIFY(lightCfg->m_theme != nullptr);

  auto darkCfg = QSharedPointer<RichTextEditorConfig>::create();
  darkCfg->m_theme = Theme::createThemeFromContent(darkThemeJson);
  QVERIFY(darkCfg->m_theme != nullptr);

  // 1. Light-to-dark save/reopen portability + authored-equal-to-theme preservation +
  //    inherited author vs element theme + empty <pre>/<blockquote> + rgb() collision immunity.
  const QString inputHtml = QStringLiteral(
      "<html><head><style>"
      "code.samebg { background-color: #eeeeee; }"
      "</style></head><body>"
      "<p><code>themeCode</code> "
      "<code style=\"color:#881122; background-color:#eeeeee;\">authoredSame</code> "
      "<code class=\"samebg\">sheetSame</code> "
      "<a href=\"https://vnote.fun\">themeLink</a> "
      "<a href=\"https://vnote.fun\" style=\"color:rgb(17,34,51)\">rgbLink</a> "
      "<a href=\"https://vnote.fun\" style=\"color:#0000ff\">blueLink</a></p>"
      "<p style=\"color:#c62828;\"><code>inheritedParent</code></p>"
      "<blockquote><p>themeQuote</p></blockquote>"
      "<blockquote><p><br /></p></blockquote>"
      "<pre class=\"language-cpp\">int x = 1;</pre>"
      "<pre class=\"language-cpp\"><br /></pre>"
      "<pre class=\"language-cpp\"><span style=\"background-color:#fff3a0;\">hi</span></pre>"
      "<pre class=\"language-python\"><br /></pre>"
      "</body></html>");

  VRichTextEditor lightEd(lightCfg);
  lightEd.setHtml(inputHtml);
  const QString exported1 = lightEd.toHtml();

  // Reload exported HTML under darkTheme (cycle 1), then export and reload again (cycle 2).
  VRichTextEditor darkEd1(darkCfg);
  darkEd1.setHtml(exported1);
  const QString exported2 = darkEd1.toHtml();
  VRichTextEditor darkEd2(darkCfg);
  darkEd2.setHtml(exported2);

  auto findFrag = [](QTextDocument *p_doc, const QString &p_needle) -> QTextCharFormat {
    for (QTextBlock b = p_doc->firstBlock(); b.isValid(); b = b.next()) {
      for (auto it = b.begin(); !it.atEnd(); ++it) {
        if (it.fragment().text().contains(p_needle)) {
          return it.fragment().charFormat();
        }
      }
    }
    return QTextCharFormat();
  };

  for (VRichTextEditor *ed : {&darkEd1, &darkEd2}) {
    QTextDocument *d = ed->document();
    // Theme-owned elements adopt darkTheme colors after save/reopen.
    const auto tc = findFrag(d, QStringLiteral("themeCode"));
    QCOMPARE(tc.foreground().color(), QColor(0xff, 0x88, 0x99));
    QCOMPARE(tc.background().color(), QColor(0x2d, 0x32, 0x3b));

    const auto tl = findFrag(d, QStringLiteral("themeLink"));
    QCOMPARE(tl.foreground().color(), QColor(0x77, 0xc9, 0xff));

    // Authored colors equal to lightTheme (inline & <style>) and rgb(17,34,51) survive both cycles.
    const auto as = findFrag(d, QStringLiteral("authoredSame"));
    QCOMPARE(as.foreground().color(), QColor(0x88, 0x11, 0x22));
    QCOMPARE(as.background().color(), QColor(0xee, 0xee, 0xee));

    const auto ss = findFrag(d, QStringLiteral("sheetSame"));
    QCOMPARE(ss.background().color(), QColor(0xee, 0xee, 0xee));

    const auto rl = findFrag(d, QStringLiteral("rgbLink"));
    QCOMPARE(rl.foreground().color(), QColor(17, 34, 51));

    const auto bl = findFrag(d, QStringLiteral("blueLink"));
    QCOMPARE(bl.foreground().color(), QColor(0x00, 0x00, 0xff));

    // <code> inside <p style="color:#c62828;"> had theme fg (#881122) winning on load ->
    // must track darkTheme fg (#ff8899), NOT freeze lightTheme's #881122.
    const auto inh = findFrag(d, QStringLiteral("inheritedParent"));
    QCOMPARE(inh.foreground().color(), QColor(0xff, 0x88, 0x99));
    QCOMPARE(inh.background().color(), QColor(0x2d, 0x32, 0x3b));

    // Blockquote (populated and empty) adopts darkTheme bg & fg.
    const auto tq = findFrag(d, QStringLiteral("themeQuote"));
    QCOMPARE(tq.foreground().color(), QColor(0xaa, 0xaa, 0xaa));
    QTextBlock bqBlock = d->findBlockByNumber(2);
    QCOMPARE(bqBlock.blockFormat().background().color(), QColor(0x25, 0x25, 0x25));
    QTextBlock emptyBq = d->findBlockByNumber(3);
    QCOMPARE(emptyBq.blockFormat().background().color(), QColor(0x25, 0x25, 0x25));
    QCOMPARE(emptyBq.charFormat().foreground().color(), QColor(0xaa, 0xaa, 0xaa));

    // Code block (populated, internal blank line, authored highlight span, empty pre).
    QTextBlock cb0 = d->findBlockByNumber(4);
    QTextBlock cbBlank = d->findBlockByNumber(5);
    QTextBlock cbHi = d->findBlockByNumber(6);
    QTextBlock cbEmpty = d->findBlockByNumber(7);
    QCOMPARE(cb0.blockFormat().background().color(), QColor(0x16, 0x16, 0x16));
    QCOMPARE(cbBlank.blockFormat().background().color(), QColor(0x16, 0x16, 0x16));
    QCOMPARE(cbBlank.charFormat().foreground().color(), QColor(0xcc, 0xcc, 0xcc));
    QCOMPARE(cbHi.blockFormat().background().color(), QColor(0x16, 0x16, 0x16));
    QCOMPARE(findFrag(d, QStringLiteral("hi")).background().color(), QColor(0xff, 0xf3, 0xa0));
    QCOMPARE(cbEmpty.blockFormat().background().color(), QColor(0x16, 0x16, 0x16));
    QCOMPARE(cbEmpty.charFormat().foreground().color(), QColor(0xcc, 0xcc, 0xcc));
  }

  // 2. Command-created formatting (inline code, code block, blockquote, link, overlapping
  //    inline-code + link, setTextColor/setBackgroundColor, toggle-off, and 1-step undo/redo).
  VRichTextEditor cmdEd(lightCfg);
  cmdEd.setHtml(
      QStringLiteral("<p>codeLink customBg</p><p>cmdCode</p><p><br /></p><p>cmdQuote</p>"));
  auto selectWord = [&](int p_blockNum, const QString &p_word) {
    QTextBlock b = cmdEd.document()->findBlockByNumber(p_blockNum);
    const int idx = b.text().indexOf(p_word);
    QVERIFY(idx >= 0);
    QTextCursor c(b);
    c.setPosition(b.position() + idx);
    c.setPosition(b.position() + idx + p_word.length(), QTextCursor::KeepAnchor);
    cmdEd.getTextEdit()->setTextCursor(c);
  };

  selectWord(0, QStringLiteral("codeLink"));
  cmdEd.toggleInlineCode();
  selectWord(0, QStringLiteral("codeLink"));
  cmdEd.insertOrUpdateLink(QStringLiteral("https://vnote.fun"), QString());

  selectWord(0, QStringLiteral("customBg"));
  cmdEd.toggleInlineCode();
  selectWord(0, QStringLiteral("customBg"));
  cmdEd.setBackgroundColor(QColor(0xaa, 0xbb, 0xcc));
  // Undo once must restore both theme background and theme-owned provenance.
  cmdEd.getTextEdit()->undo();
  QVERIFY(!cmdEd.toHtml().contains(QStringLiteral("#aabbcc"), Qt::CaseInsensitive));
  cmdEd.getTextEdit()->redo();
  // Toggling inline code OFF must preserve the user-authored #aabbcc highlight.
  selectWord(0, QStringLiteral("customBg"));
  cmdEd.toggleInlineCode();
  QCOMPARE(findFrag(cmdEd.document(), QStringLiteral("customBg")).background().color(),
           QColor(0xaa, 0xbb, 0xcc));

  // Code block (populated + empty) and blockquote via commands.
  cmdEd.getTextEdit()->setTextCursor(QTextCursor(cmdEd.document()->findBlockByNumber(1)));
  cmdEd.toggleCodeBlock(QStringLiteral("cpp"));
  cmdEd.getTextEdit()->setTextCursor(QTextCursor(cmdEd.document()->findBlockByNumber(2)));
  cmdEd.toggleCodeBlock(QStringLiteral("python"));
  cmdEd.getTextEdit()->setTextCursor(QTextCursor(cmdEd.document()->findBlockByNumber(3)));
  cmdEd.toggleBlockquote();

  const QString cmdExported = cmdEd.toHtml();
  VRichTextEditor cmdDark(darkCfg);
  cmdDark.setHtml(cmdExported);
  const auto cl = findFrag(cmdDark.document(), QStringLiteral("codeLink"));
  QCOMPARE(cl.foreground().color(), QColor(0xff, 0x88, 0x99));
  QCOMPARE(cl.background().color(), QColor(0x2d, 0x32, 0x3b));
  QCOMPARE(findFrag(cmdDark.document(), QStringLiteral("customBg")).background().color(),
           QColor(0xaa, 0xbb, 0xcc));
  QCOMPARE(cmdDark.document()->findBlockByNumber(1).blockFormat().background().color(),
           QColor(0x16, 0x16, 0x16));
  QCOMPARE(cmdDark.document()->findBlockByNumber(2).blockFormat().background().color(),
           QColor(0x16, 0x16, 0x16));
  QCOMPARE(cmdDark.document()->findBlockByNumber(2).charFormat().foreground().color(),
           QColor(0xcc, 0xcc, 0xcc));
  QCOMPARE(cmdDark.document()->findBlockByNumber(3).blockFormat().background().color(),
           QColor(0x25, 0x25, 0x25));

  auto charFmtAtText = [](QTextDocument *p_doc, const QString &p_needle) -> QTextCharFormat {
    for (QTextBlock b = p_doc->firstBlock(); b.isValid(); b = b.next()) {
      const int idx = b.text().indexOf(p_needle);
      if (idx >= 0) {
        QTextCursor c(b);
        c.setPosition(b.position() + idx + 1);
        return c.charFormat();
      }
    }
    return QTextCharFormat();
  };

  // 3. True null-theme import (m_theme == nullptr): unstyled <a href> loses Qt's built-in blue
  //    on export, while explicit #0000ff and authored colors on bookmarked text survive.
  {
    auto nullCfg = QSharedPointer<RichTextEditorConfig>::create();
    nullCfg->m_theme.reset();
    VRichTextEditor nullThemeEd(nullCfg);
    nullThemeEd.setHtml(
        QStringLiteral("<p><a href=\"https://vnote.fun\">plainHref</a> "
                       "<a href=\"https://vnote.fun\" style=\"color:#0000ff;\">explicitBlue</a> "
                       "<span style=\"color:#c62828;\"><a name=\"bm\"></a>authoredBm</span></p>"));
    const QString nullExported = nullThemeEd.toHtml();
    VRichTextEditor nullToDark(darkCfg);
    nullToDark.setHtml(nullExported);
    QCOMPARE(charFmtAtText(nullToDark.document(), QStringLiteral("plainHref")).foreground().color(),
             QColor(0x77, 0xc9, 0xff));
    QCOMPARE(
        charFmtAtText(nullToDark.document(), QStringLiteral("explicitBlue")).foreground().color(),
        QColor(0x00, 0x00, 0xff));
    QCOMPARE(
        charFmtAtText(nullToDark.document(), QStringLiteral("authoredBm")).foreground().color(),
        QColor(0xc6, 0x28, 0x28));
  }

  // 4. Non-null theme WITHOUT Link foreground: named bookmark inside themed <code> must still
  //    classify its inline-code foreground as theme-owned across two round trips, while an
  //    authored foreground on bookmarked text survives.
  {
    const auto noLinkFgTheme = Theme::createThemeFromContent(QStringLiteral(R"({
      "metadata": { "type": "vtextedit", "name": "NoLinkFgLight" },
      "editor-styles": { "Text": { "text-color": "#222222", "background-color": "#ffffff" } },
      "richtext-styles": {
        "InlineCode": { "text-color": "#881122", "background-color": "#eeeeee" },
        "Link": { "underline": true }
      }
    })"));
    QVERIFY(noLinkFgTheme != nullptr);
    auto noLinkCfg = QSharedPointer<RichTextEditorConfig>::create();
    noLinkCfg->m_theme = noLinkFgTheme;

    VRichTextEditor ed(noLinkCfg);
    ed.setHtml(
        QStringLiteral("<p><code><a name=\"bm1\"></a>bmThemedCode</code> "
                       "<code style=\"color:#881122;\"><a name=\"bm2\"></a>bmAuthoredCode</code> "
                       "<a href=\"https://vnote.fun\">noThemeLink</a></p>"));
    const QString exp1 = ed.toHtml();
    VRichTextEditor d1(darkCfg);
    d1.setHtml(exp1);
    const QString exp2 = d1.toHtml();
    VRichTextEditor d2(darkCfg);
    d2.setHtml(exp2);
    for (VRichTextEditor *de : {&d1, &d2}) {
      const auto bmTc = charFmtAtText(de->document(), QStringLiteral("bmThemedCode"));
      QCOMPARE(bmTc.foreground().color(), QColor(0xff, 0x88, 0x99));
      QCOMPARE(bmTc.background().color(), QColor(0x2d, 0x32, 0x3b));
      QCOMPARE(charFmtAtText(de->document(), QStringLiteral("bmAuthoredCode")).foreground().color(),
               QColor(0x88, 0x11, 0x22));
      QCOMPARE(charFmtAtText(de->document(), QStringLiteral("noThemeLink")).foreground().color(),
               QColor(0x77, 0xc9, 0xff));
    }
  }
  //    must NEVER hit the global defaultResourceProvider, and block/text alignment stays intact.
  {
    int globalProviderCalls = 0;
    const auto prevGlobal = QTextDocument::defaultResourceProvider();
    QTextDocument::setDefaultResourceProvider([&](const QUrl &) -> QVariant {
      ++globalProviderCalls;
      return QStringLiteral("pre { white-space: normal; }");
    });

    VRichTextEditor isoEd(lightCfg);
    isoEd.setResourceLoader(
        [](int, const QUrl &) -> QVariant { return QVariant(); }); // Fail-closed deny all.
    isoEd.setHtml(
        QStringLiteral("<html><head><link rel=\"stylesheet\" href=\"secret.css\" /></head>"
                       "<body style=\"background-image:url(secret.png);\">"
                       "<pre class=\"language-cpp\">int isolated = 1;</pre>"
                       "<p><code>isoCode</code></p>"
                       "</body></html>"));
    QTextDocument::setDefaultResourceProvider(prevGlobal);

    QCOMPARE(globalProviderCalls, 0);
    const QString isoExported = isoEd.toHtml();
    VRichTextEditor isoDark(darkCfg);
    isoDark.setHtml(isoExported);
    QCOMPARE(isoDark.document()->findBlockByNumber(0).text(), QStringLiteral("int isolated = 1;"));
    QCOMPARE(isoDark.document()->findBlockByNumber(0).blockFormat().background().color(),
             QColor(0x16, 0x16, 0x16));
    QCOMPARE(findFrag(isoDark.document(), QStringLiteral("isoCode")).foreground().color(),
             QColor(0xff, 0x88, 0x99));
  }
}

void TestRichTextEditor::testCodeBlockLineWrapOption() {
  const auto lightTheme = Theme::createThemeFromContent(QStringLiteral(R"({
    "metadata": {"type": "vtextedit", "name": "LightWrap"},
    "editor-styles": {"Text": {"text-color": "#222222", "background-color": "#ffffff"}},
    "richtext-styles": {"CodeBlock": {"background-color": "#f5f5f5"}}
  })"));
  const auto darkTheme = Theme::createThemeFromContent(QStringLiteral(R"({
    "metadata": {"type": "vtextedit", "name": "DarkWrap"},
    "editor-styles": {"Text": {"text-color": "#dddddd", "background-color": "#1e1e1e"}},
    "richtext-styles": {"CodeBlock": {"background-color": "#161616"}}
  })"));
  QVERIFY(lightTheme && darkTheme);

  const QString longCode = QStringLiteral(
      "int   spaced_var = alpha + beta + gamma + delta + epsilon + zeta + eta + theta + iota;");
  const QString sampleHtml =
      QStringLiteral("<pre class=\"language-cpp\">%1</pre><p>tail</p>").arg(longCode);

  // 1. Default (false): loaded <pre> and newly toggled code blocks stay non-breakable.
  auto cfg = QSharedPointer<RichTextEditorConfig>::create();
  cfg->m_theme = lightTheme;
  cfg->m_wrapMode = WrapMode::WordWrap;
  QVERIFY(!cfg->m_codeBlockLineWrapEnabled);

  VRichTextEditor editor(cfg);
  editor.resize(260, 240);
  editor.setHtml(sampleHtml);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  QCoreApplication::processEvents();

  QTextBlock codeBlock = editor.document()->findBlockByNumber(0);
  QVERIFY(codeBlock.blockFormat().nonBreakableLines());
  QVERIFY(codeBlock.layout() != nullptr);
  QCOMPARE(codeBlock.layout()->lineCount(), 1);

  // 2. Live setConfig() on clean document enables wrapping without marking modified.
  auto wrapCfg = QSharedPointer<RichTextEditorConfig>::create(*cfg);
  wrapCfg->m_codeBlockLineWrapEnabled = true;
  editor.setConfig(wrapCfg);
  QCoreApplication::processEvents();
  codeBlock = editor.document()->findBlockByNumber(0);
  QVERIFY(!codeBlock.blockFormat().nonBreakableLines());
  QVERIFY(codeBlock.layout()->lineCount() > 1);
  QVERIFY(!editor.isModified());

  // 3. WrapMode::NoWrap keeps code block unwrapped even when codeBlockLineWrapEnabled is true.
  auto noWrapCfg = QSharedPointer<RichTextEditorConfig>::create(*wrapCfg);
  noWrapCfg->m_wrapMode = WrapMode::NoWrap;
  editor.setConfig(noWrapCfg);
  QCoreApplication::processEvents();
  codeBlock = editor.document()->findBlockByNumber(0);
  QVERIFY(!codeBlock.blockFormat().nonBreakableLines());
  QCOMPARE(codeBlock.layout()->lineCount(), 1);

  // Restore WordWrap.
  editor.setConfig(wrapCfg);
  QCoreApplication::processEvents();
  QVERIFY(editor.document()->findBlockByNumber(0).layout()->lineCount() > 1);

  // 4. Canonical HTML export & round-trip preserve <pre>, language, and multi-space whitespace
  //    without mutating the live block format.
  const QString exported = editor.toHtml();
  QVERIFY(exported.contains(QStringLiteral("<pre")));
  QVERIFY(exported.contains(QStringLiteral("language-cpp")));
  QVERIFY(!editor.document()->findBlockByNumber(0).blockFormat().nonBreakableLines());
  {
    VRichTextEditor reload(wrapCfg);
    reload.setHtml(exported);
    const QTextBlock b = reload.document()->findBlockByNumber(0);
    QCOMPARE(b.text(), longCode);
    QVERIFY(!b.blockFormat().nonBreakableLines());
  }

  // 5. Clipboard MIME export (ordinary and overridden/Vi selection) preserves <pre> without
  //    mutating live block format, dirty state, or undo stack.
  {
    QTextCursor c(editor.document());
    c.setPosition(0);
    c.setPosition(longCode.size(), QTextCursor::KeepAnchor);
    editor.getTextEdit()->setTextCursor(c);
    QString capturedHtml;
    int signalCount = 0;
    auto conn = QObject::connect(&editor, &VRichTextEditor::createMimeDataFromSelectionRequested,
                                 [&](QMimeData *p_mime) {
                                   ++signalCount;
                                   if (p_mime) {
                                     capturedHtml = p_mime->html();
                                   }
                                 });
    editor.getTextEdit()->copy();
    QObject::disconnect(conn);
    QCOMPARE(signalCount, 1);
    QVERIFY2(capturedHtml.contains(QStringLiteral("<pre")), qPrintable(capturedHtml));
    QVERIFY2(capturedHtml.contains(QStringLiteral("language-cpp")), qPrintable(capturedHtml));
    QVERIFY(!editor.document()->findBlockByNumber(0).blockFormat().nonBreakableLines());
    QVERIFY(!editor.isModified());
    QVERIFY(!editor.document()->isUndoAvailable());
  }
  {
    // Mismatched visible selection [0, n-1) vs overridden selection [0, n) (Vi visual mode):
    // HTML must match the authoritative overridden range, not the shorter visible cursor.
    QTextCursor vis(editor.document());
    vis.setPosition(0);
    vis.setPosition(longCode.size() - 1, QTextCursor::KeepAnchor);
    editor.getTextEdit()->setTextCursor(vis);
    editor.getTextEdit()->setOverriddenSelection(0, longCode.size());
    QString capturedHtml;
    QString capturedText;
    auto conn = QObject::connect(&editor, &VRichTextEditor::createMimeDataFromSelectionRequested,
                                 [&](QMimeData *p_mime) {
                                   if (p_mime) {
                                     capturedHtml = p_mime->html();
                                     capturedText = p_mime->text();
                                   }
                                 });
    editor.getTextEdit()->copy();
    QObject::disconnect(conn);
    editor.getTextEdit()->clearOverriddenSelection();
    QCOMPARE(capturedText, longCode);
    QVERIFY2(capturedHtml.contains(QStringLiteral("<pre")), qPrintable(capturedHtml));
    QVERIFY2(capturedHtml.contains(QStringLiteral("language-cpp")), qPrintable(capturedHtml));
    VRichTextEditor pasted(wrapCfg);
    pasted.setHtml(capturedHtml);
    QCOMPARE(pasted.document()->findBlockByNumber(0).text(), longCode);
    QVERIFY(!editor.document()->findBlockByNumber(0).blockFormat().nonBreakableLines());
  }

  // 5b. Wrapped code inside a table cell (partial single-cell and multi-cell selection).
  {
    VRichTextEditor tblEd(wrapCfg);
    tblEd.setHtml(QStringLiteral(
        "<table><tr><td><pre class=\"language-cpp\">int   cell_code = 123;</pre></td>"
        "<td><p>right_cell</p></td></tr></table><p>after</p>"));
    auto *tblDoc = tblEd.document();
    auto *table = tblDoc->rootFrame()->childFrames().isEmpty()
                      ? nullptr
                      : qobject_cast<QTextTable *>(tblDoc->rootFrame()->childFrames().first());
    QVERIFY(table != nullptr);
    const QTextTableCell cell0 = table->cellAt(0, 0);
    const QTextTableCell cell1 = table->cellAt(0, 1);
    QVERIFY(!cell0.firstCursorPosition().block().blockFormat().nonBreakableLines());

    // Partial single-cell selection inside wrapped code block.
    {
      QTextCursor c = cell0.firstCursorPosition();
      c.setPosition(cell0.firstCursorPosition().position());
      c.setPosition(cell0.firstCursorPosition().position() + 15, QTextCursor::KeepAnchor);
      tblEd.getTextEdit()->setTextCursor(c);
      QString html;
      QString text;
      auto conn = QObject::connect(&tblEd, &VRichTextEditor::createMimeDataFromSelectionRequested,
                                   [&](QMimeData *p_mime) {
                                     if (p_mime) {
                                       html = p_mime->html();
                                       text = p_mime->text();
                                     }
                                   });
      tblEd.getTextEdit()->copy();
      QObject::disconnect(conn);
      QCOMPARE(text, QStringLiteral("int   cell_code"));
      QVERIFY2(html.contains(QStringLiteral("<pre")), qPrintable(html));
      QVERIFY2(html.contains(QStringLiteral("language-cpp")), qPrintable(html));
      QVERIFY(html.contains(QStringLiteral("cell_code")));
      QVERIFY(!html.contains(QStringLiteral("right_cell")));
    }

    // Multi-cell table selection spanning wrapped code cell and neighbor cell.
    {
      QTextCursor c = cell0.firstCursorPosition();
      c.setPosition(cell1.lastCursorPosition().position(), QTextCursor::KeepAnchor);
      tblEd.getTextEdit()->setTextCursor(c);
      QString html;
      auto conn = QObject::connect(&tblEd, &VRichTextEditor::createMimeDataFromSelectionRequested,
                                   [&](QMimeData *p_mime) {
                                     if (p_mime) {
                                       html = p_mime->html();
                                     }
                                   });
      tblEd.getTextEdit()->copy();
      QObject::disconnect(conn);
      QVERIFY2(html.contains(QStringLiteral("<pre")), qPrintable(html));
      QVERIFY(html.contains(QStringLiteral("cell_code")));
      QVERIFY(html.contains(QStringLiteral("right_cell")));
      QVERIFY(!html.contains(QStringLiteral("after")));
    }
  }

  // 5c. Multi-block selection starting at a nonzero position across two wrapped code blocks
  //     preserves <pre> and language semantics on BOTH blocks.
  {
    VRichTextEditor mbEd(wrapCfg);
    mbEd.setHtml(QStringLiteral("<p>intro</p>"
                                "<pre class=\"language-cpp\">int   first_line = 1;</pre>"
                                "<pre class=\"language-python\">val   second_line = 2</pre>"
                                "<p>outro</p>"));
    const QTextBlock b1 = mbEd.document()->findBlockByNumber(1);
    const QTextBlock b2 = mbEd.document()->findBlockByNumber(2);
    QVERIFY(!b1.blockFormat().nonBreakableLines());
    QVERIFY(!b2.blockFormat().nonBreakableLines());

    QTextCursor c(mbEd.document());
    // Start mid-way into b1 (nonzero document position) through mid-way into b2.
    c.setPosition(b1.position() + 6);
    c.setPosition(b2.position() + 17, QTextCursor::KeepAnchor);
    mbEd.getTextEdit()->setTextCursor(c);
    QString html;
    auto conn = QObject::connect(&mbEd, &VRichTextEditor::createMimeDataFromSelectionRequested,
                                 [&](QMimeData *p_mime) {
                                   if (p_mime) {
                                     html = p_mime->html();
                                   }
                                 });
    mbEd.getTextEdit()->copy();
    QObject::disconnect(conn);

    VRichTextEditor pasted(wrapCfg);
    pasted.setHtml(html);
    QCOMPARE(pasted.document()->blockCount(), 2);
    QCOMPARE(pasted.document()->findBlockByNumber(0).text(), QStringLiteral("first_line = 1;"));
    QCOMPARE(pasted.document()->findBlockByNumber(1).text(), QStringLiteral("val   second_line"));
    QTextCursor pCur(pasted.document());
    pCur.setPosition(0);
    pasted.getTextEdit()->setTextCursor(pCur);
    QVERIFY(pasted.formatState().m_inCodeBlock);
    QCOMPARE(pasted.formatState().m_codeBlockLanguage, QStringLiteral("cpp"));
    pCur.setPosition(pasted.document()->findBlockByNumber(1).position());
    pasted.getTextEdit()->setTextCursor(pCur);
    QVERIFY(pasted.formatState().m_inCodeBlock);
    QCOMPARE(pasted.formatState().m_codeBlockLanguage, QStringLiteral("python"));
  }

  // 5d. Multi-block selection from a second list into a wrapped code block preserves
  //     the temporary document's remapped list ObjectIndex as well as code semantics.
  {
    VRichTextEditor listEd(wrapCfg);
    listEd.setHtml(QStringLiteral("<ul><li>first_list_item</li></ul>"
                                  "<p>sep</p>"
                                  "<ol><li>second_list_item</li></ol>"
                                  "<pre class=\"language-cpp\">int   after_list = 7;</pre>"));
    const QTextBlock listBlock = listEd.document()->findBlockByNumber(2);
    const QTextBlock codeBlk = listEd.document()->findBlockByNumber(3);
    QVERIFY(listBlock.textList() != nullptr);
    QVERIFY(!codeBlk.blockFormat().nonBreakableLines());

    QTextCursor c(listEd.document());
    c.setPosition(listBlock.position() + 7);
    c.setPosition(codeBlk.position() + codeBlk.text().size(), QTextCursor::KeepAnchor);
    listEd.getTextEdit()->setTextCursor(c);
    QString html;
    auto conn = QObject::connect(&listEd, &VRichTextEditor::createMimeDataFromSelectionRequested,
                                 [&](QMimeData *p_mime) {
                                   if (p_mime) {
                                     html = p_mime->html();
                                   }
                                 });
    listEd.getTextEdit()->copy();
    QObject::disconnect(conn);

    VRichTextEditor pasted(wrapCfg);
    pasted.setHtml(html);
    // Locate the non-empty list item block and the following code block.
    QTextBlock pastedList;
    QTextBlock pastedCode;
    for (QTextBlock b = pasted.document()->firstBlock(); b.isValid(); b = b.next()) {
      if (b.text() == QStringLiteral("list_item")) {
        pastedList = b;
      } else if (b.text() == QStringLiteral("int   after_list = 7;")) {
        pastedCode = b;
      }
    }
    QVERIFY2(pastedList.isValid(), qPrintable(html));
    QVERIFY2(pastedCode.isValid(), qPrintable(html));
    QVERIFY2(pastedList.textList() != nullptr, qPrintable(html));
    QCOMPARE(pastedList.textList()->format().style(), QTextListFormat::ListDecimal);
    QTextCursor pCur(pasted.document());
    pCur.setPosition(pastedCode.position());
    pasted.getTextEdit()->setTextCursor(pCur);
    QVERIFY(pasted.formatState().m_inCodeBlock);
    QCOMPARE(pasted.formatState().m_codeBlockLanguage, QStringLiteral("cpp"));
  }

  // 6. Live theme switch + viewport narrowing refreshes code-block background selections
  //    for newly created wrapped visual rows.
  {
    editor.resize(520, 240);
    QCoreApplication::processEvents();
    auto darkWrapCfg = QSharedPointer<RichTextEditorConfig>::create(*wrapCfg);
    darkWrapCfg->m_theme = darkTheme;
    editor.setConfig(darkWrapCfg);
    QCoreApplication::processEvents();
    const int linesBefore = editor.document()->findBlockByNumber(0).layout()->lineCount();
    editor.resize(180, 240);
    QCoreApplication::processEvents();
    const int linesAfter = editor.document()->findBlockByNumber(0).layout()->lineCount();
    QVERIFY(linesAfter > linesBefore);
    int darkBgSelections = 0;
    for (const auto &sel : editor.getTextEdit()->extraSelections()) {
      if (sel.format.background().color() == QColor(0x16, 0x16, 0x16)) {
        ++darkBgSelections;
      }
    }
    QVERIFY(darkBgSelections >= linesAfter);
    QVERIFY(!editor.isModified());
    QVERIFY(!editor.document()->isUndoAvailable());
  }

  // 7. Newly toggled code block respects m_codeBlockLineWrapEnabled.
  {
    QTextCursor c(editor.document());
    c.movePosition(QTextCursor::End);
    editor.getTextEdit()->setTextCursor(c);
    editor.toggleCodeBlock(QStringLiteral("python"));
    const QTextBlock last = editor.document()->lastBlock();
    QVERIFY(!last.blockFormat().nonBreakableLines());
  }

  // 8. Undo-present and redo-only documents defer setConfig() block-format rewrites
  //    so undo/redo history is never corrupted.
  QVERIFY(editor.document()->isUndoAvailable());
  const int undoStepsBefore = editor.document()->availableUndoSteps();
  auto unwrapCfg = QSharedPointer<RichTextEditorConfig>::create(*wrapCfg);
  unwrapCfg->m_codeBlockLineWrapEnabled = false;
  editor.setConfig(unwrapCfg);
  QCOMPARE(editor.document()->availableUndoSteps(), undoStepsBefore);
  QVERIFY(!editor.document()->findBlockByNumber(0).blockFormat().nonBreakableLines());

  // Undo all edits -> redo-only state; setConfig() must still preserve redo history.
  while (editor.document()->isUndoAvailable()) {
    editor.getTextEdit()->undo();
  }
  QVERIFY(!editor.document()->isUndoAvailable());
  QVERIFY(editor.document()->isRedoAvailable());
  const int redoStepsBefore = editor.document()->availableRedoSteps();
  editor.setConfig(unwrapCfg);
  QCOMPARE(editor.document()->availableRedoSteps(), redoStepsBefore);
  QVERIFY(!editor.document()->findBlockByNumber(0).blockFormat().nonBreakableLines());
}

void TestRichTextEditor::testBorderlessTableGridlinePainting() {
  auto renderFull = [](VTextEdit *p_edit) {
    QImage img(p_edit->viewport()->size(), QImage::Format_ARGB32_Premultiplied);
    img.fill(Qt::transparent);
    p_edit->viewport()->render(&img);
    return img;
  };

  auto countMatchingPixels = [](const QImage &p_img, const QRect &p_rect, const QColor &p_color) {
    const QRect r = p_rect.intersected(p_img.rect());
    int count = 0;
    for (int y = r.top(); y <= r.bottom(); ++y) {
      for (int x = r.left(); x <= r.right(); ++x) {
        if (p_img.pixelColor(x, y) == p_color) {
          ++count;
        }
      }
    }
    return count;
  };

  auto expectedGridColor = [](const QColor &p_base, const QColor &p_text) {
    const int ratio = (p_base.isValid() && p_base.value() < 128) ? 55 : 45;
    return QColor((p_base.red() * (255 - ratio) + p_text.red() * ratio) / 255,
                  (p_base.green() * (255 - ratio) + p_text.green() * ratio) / 255,
                  (p_base.blue() * (255 - ratio) + p_text.blue() * ratio) / 255);
  };

  auto makeTheme = [](const QColor &p_bg, const QColor &p_fg) {
    const QString json =
        QStringLiteral(R"({"metadata":{"type":"vtextedit","name":"GridTest"},)"
                       R"("editor-styles":{"Text":{"background-color":"%1","text-color":"%2"}}})")
            .arg(p_bg.name(), p_fg.name());
    return Theme::createThemeFromContent(json);
  };

  const QColor lightBg(0xff, 0xff, 0xff);
  const QColor lightFg(0x00, 0x00, 0x00);
  const QColor lightGrid = expectedGridColor(lightBg, lightFg);

  auto lightCfg = QSharedPointer<RichTextEditorConfig>::create();
  lightCfg->m_theme = makeTheme(lightBg, lightFg);

  // 1. Excel-style border=0 collapsed table with rowspan=2 and vertical-align:bottom:
  //    paints outer & interior gridlines, does NOT paint across the merged cell interior,
  //    and never mutates document HTML, revision, or undo state.
  {
    VRichTextEditor editor(lightCfg);
    editor.resize(460, 260);
    editor.setHtml(
        QStringLiteral("<style>td{border:none;vertical-align:bottom;}</style>"
                       "<table border=\"0\" cellpadding=\"6\" cellspacing=\"0\" "
                       "style=\"border-collapse:collapse;\">"
                       "<tr><td>a</td><td>b</td><td>c</td></tr>"
                       "<tr><td rowspan=\"2\" style=\"background:#f0f8ff;\">dd</td><td>e</td>"
                       "<td rowspan=\"2\">gg<br/>return</td></tr>"
                       "<tr><td>f</td></tr>"
                       "</table>"));
    editor.show();
    QCoreApplication::processEvents();

    auto *edit = editor.getTextEdit();
    const QString htmlBefore = editor.toHtml();
    const int revBefore = editor.document()->revision();

    const QImage fullImg = renderFull(edit);
    QCOMPARE(editor.toHtml(), htmlBefore);
    QCOMPARE(editor.document()->revision(), revBefore);
    QVERIFY(!editor.isModified());
    QVERIFY(!editor.document()->isUndoAvailable());

    // Locate the shaded rowspan=2 cell ("dd") directly from its rendered background pixels.
    const QColor cellBg(0xf0, 0xf8, 0xff);
    QRect mergedBgBounds;
    for (int y = 0; y < fullImg.height(); ++y) {
      for (int x = 0; x < fullImg.width(); ++x) {
        if (fullImg.pixelColor(x, y) == cellBg) {
          mergedBgBounds |= QRect(x, y, 1, 1);
        }
      }
    }
    QVERIFY(mergedBgBounds.width() >= 10);
    QVERIFY(mergedBgBounds.height() >= 20);

    // Outer left edge of merged cell has dashed gridline pixels; interior horizontal midline
    // across the rowspan=2 cell must NOT have a gridline dividing it.
    QVERIFY(countMatchingPixels(
                fullImg,
                QRect(mergedBgBounds.left() - 2, mergedBgBounds.top(), 4, mergedBgBounds.height()),
                lightGrid) >= 4);
    const int midY = mergedBgBounds.center().y();
    const QRect mergedInteriorStrip(mergedBgBounds.left() + 3, midY - 1,
                                    qMax(1, mergedBgBounds.width() - 6), 3);
    QCOMPARE(countMatchingPixels(fullImg, mergedInteriorStrip, lightGrid), 0);

    // Interior row boundary between "e" and "f" (to the right of merged cell) MUST have gridlines.
    const QRect eCaret = edit->cursorRect(QTextCursor(
        qobject_cast<QTextTable *>(editor.document()->rootFrame()->childFrames().first())
            ->cellAt(1, 1)
            .firstCursorPosition()));
    const QRect fCaret = edit->cursorRect(QTextCursor(
        qobject_cast<QTextTable *>(editor.document()->rootFrame()->childFrames().first())
            ->cellAt(2, 1)
            .firstCursorPosition()));
    QVERIFY(fCaret.top() > eCaret.top());
    const QRect betweenEF(mergedBgBounds.right() + 2, eCaret.top(), qMax(12, eCaret.width() + 20),
                          fCaret.bottom() - eCaret.top() + 2);
    QVERIFY(countMatchingPixels(fullImg, betweenEF, lightGrid) >= 2);

    // Partial repaint matches the corresponding region of the full repaint pixel-for-pixel
    // (verifies document-anchored dash phase and clip handling).
    const QRect partialClip(mergedBgBounds.left() - 1, mergedBgBounds.top() + 5,
                            mergedBgBounds.width() + 40, mergedBgBounds.height() - 4);
    QImage partialImg(edit->viewport()->size(), QImage::Format_ARGB32_Premultiplied);
    partialImg.fill(Qt::transparent);
    edit->viewport()->render(&partialImg, partialClip.topLeft(), QRegion(partialClip));
    QCOMPARE(partialImg.copy(partialClip), fullImg.copy(partialClip));
  }

  // 2. Bordered table (border="1") does NOT receive faint gridline overlay, while a nested
  //    border="0" table inside it DOES.
  {
    VRichTextEditor editor(lightCfg);
    editor.resize(460, 260);
    editor.setHtml(QStringLiteral(
        "<table border=\"1\" style=\"border-collapse:collapse;border-color:#000000;\">"
        "<tr><td>outer</td><td>"
        "<table border=\"0\" cellpadding=\"4\" cellspacing=\"0\" "
        "style=\"border-collapse:collapse;\">"
        "<tr><td>n1</td><td>n2</td></tr>"
        "<tr><td>n3</td><td>n4</td></tr>"
        "</table>"
        "</td></tr></table>"));
    editor.show();
    QCoreApplication::processEvents();

    auto *edit = editor.getTextEdit();
    const QImage img = renderFull(edit);
    auto *outerTable =
        qobject_cast<QTextTable *>(editor.document()->rootFrame()->childFrames().first());
    QVERIFY(outerTable != nullptr);
    QVERIFY(!outerTable->childFrames().isEmpty());
    auto *innerTable = qobject_cast<QTextTable *>(outerTable->childFrames().first());
    QVERIFY(innerTable != nullptr);

    const QRect outerCaret = edit->cursorRect(outerTable->cellAt(0, 0).firstCursorPosition());
    const QRect innerCaret1 = edit->cursorRect(innerTable->cellAt(0, 0).firstCursorPosition());
    const QRect innerCaret4 = edit->cursorRect(innerTable->cellAt(1, 1).firstCursorPosition());
    const QRect innerArea =
        innerCaret1.united(innerCaret4).adjusted(-10, -10, 20, 10).intersected(img.rect());
    QVERIFY(countMatchingPixels(img, innerArea, lightGrid) >= 8);

    // Outer cell's left margin area should have 0 gridColor pixels (solid black border only).
    const QRect outerLeftStrip(qMax(0, outerCaret.left() - 12), outerCaret.top(), 10,
                               outerCaret.height());
    QCOMPARE(countMatchingPixels(img, outerLeftStrip, lightGrid), 0);
  }

  // 3. Partially bordered table (border="0" + explicit per-cell border-bottom) preserves
  //    the authored cell border without overpainting it, while painting gridlines on other edges.
  {
    VRichTextEditor editor(lightCfg);
    editor.resize(420, 200);
    editor.setHtml(
        QStringLiteral("<table border=\"0\" cellpadding=\"8\" cellspacing=\"0\" "
                       "style=\"border-collapse:collapse;\">"
                       "<tr><td style=\"border-bottom:2px solid #ff0000;\">hdr</td><td>h2</td></tr>"
                       "<tr><td>val</td><td>v2</td></tr>"
                       "</table>"));
    editor.show();
    QCoreApplication::processEvents();

    auto *edit = editor.getTextEdit();
    const QImage img = renderFull(edit);
    const QColor redBorder(0xff, 0x00, 0x00);
    QRect redBounds;
    for (int y = 0; y < img.height(); ++y) {
      for (int x = 0; x < img.width(); ++x) {
        if (img.pixelColor(x, y) == redBorder) {
          redBounds |= QRect(x, y, 1, 1);
        }
      }
    }
    QVERIFY(redBounds.width() >= 10);
    // No gridline pixels painted over the authored red bottom border.
    QCOMPARE(countMatchingPixels(img, redBounds, lightGrid), 0);
    // Unbordered edges of the table still get gridlines.
    QVERIFY(countMatchingPixels(img, img.rect(), lightGrid) >= 10);
  }

  // 4. Non-collapsed border=0 table with asymmetric padding, tall bottom-aligned first cell,
  //    and nonzero spacing + live dark-theme switch updates gridline color.
  {
    VRichTextEditor editor(lightCfg);
    editor.resize(460, 260);
    editor.setHtml(QStringLiteral(
        "<table border=\"0\" cellspacing=\"6\">"
        "<tr><td style=\"padding:2px 14px 12px 4px;vertical-align:bottom;background:#e8ffe8;\">"
        "a<br/>b<br/>c</td>"
        "<td style=\"padding:4px;\">short</td></tr>"
        "</table>"));
    editor.show();
    QCoreApplication::processEvents();

    auto *edit = editor.getTextEdit();
    const QImage lightImg = renderFull(edit);
    const QColor greenBg(0xe8, 0xff, 0xe8);
    QRect greenBounds;
    for (int y = 0; y < lightImg.height(); ++y) {
      for (int x = 0; x < lightImg.width(); ++x) {
        if (lightImg.pixelColor(x, y) == greenBg) {
          greenBounds |= QRect(x, y, 1, 1);
        }
      }
    }
    QVERIFY(greenBounds.width() >= 16);
    QVERIFY(greenBounds.height() >= 30);
    // Gridlines align to the rendered cell background's outer edges.
    QVERIFY(countMatchingPixels(
                lightImg,
                QRect(greenBounds.left() - 1, greenBounds.top() - 1, greenBounds.width() + 2, 3),
                lightGrid) >= 4);
    QVERIFY(countMatchingPixels(
                lightImg,
                QRect(greenBounds.left() - 1, greenBounds.bottom() - 1, greenBounds.width() + 2, 3),
                lightGrid) >= 4);

    // Switch to dark theme and verify gridline color adapts.
    const QColor darkBg(0x1e, 0x1e, 0x1e);
    const QColor darkFg(0xd4, 0xd4, 0xd4);
    const QColor darkGrid = expectedGridColor(darkBg, darkFg);
    auto darkCfg = QSharedPointer<RichTextEditorConfig>::create();
    darkCfg->m_theme = makeTheme(darkBg, darkFg);
    editor.setConfig(darkCfg);
    QCoreApplication::processEvents();

    const QImage darkImg = renderFull(edit);
    QVERIFY(countMatchingPixels(darkImg, darkImg.rect(), darkGrid) >= 12);
  }

  // 5. Explicit border-style with omitted width (defaults to 3px in Qt) is not overpainted,
  //    and collapsed merged-cell borders propagated from the first adjacent cell (both colspan
  //    and rowspan orientations) are not overpainted.
  {
    VRichTextEditor editor(lightCfg);
    editor.resize(460, 320);
    editor.setHtml(
        QStringLiteral("<table border=\"0\" cellpadding=\"8\" cellspacing=\"0\" "
                       "style=\"border-collapse:collapse;\">"
                       "<tr><td>styleOnly</td><td>plain</td></tr>"
                       "<tr><td>b1</td><td>b2</td></tr>"
                       "</table>"
                       "<p>sep</p>"
                       "<table border=\"0\" cellpadding=\"8\" cellspacing=\"0\" "
                       "style=\"border-collapse:collapse;\">"
                       "<tr><td colspan=\"2\">wide</td></tr>"
                       "<tr><td style=\"border-top:4px solid #00aa00;\">c1</td><td>c2</td></tr>"
                       "</table>"
                       "<p>sep2</p>"
                       "<table border=\"0\" cellpadding=\"8\" cellspacing=\"0\" "
                       "style=\"border-collapse:collapse;\">"
                       "<tr><td rowspan=\"2\">tall</td>"
                       "<td style=\"border-left:4px solid #0000ff;\">r1</td></tr>"
                       "<tr><td>r2</td></tr>"
                       "</table>"));
    auto *firstTable =
        qobject_cast<QTextTable *>(editor.document()->rootFrame()->childFrames().first());
    QVERIFY(firstTable != nullptr);
    {
      QTextTableCell cell = firstTable->cellAt(0, 0);
      QTextTableCellFormat cf = cell.format().toTableCellFormat();
      cf.clearProperty(QTextFormat::TableCellBottomBorder);
      cf.setLeftBorder(0.0);
      cf.setBottomBorderStyle(QTextFrameFormat::BorderStyle_Solid);
      cf.setBottomBorderBrush(QColor(0xff, 0x00, 0x00));
      cell.setFormat(cf);
      QVERIFY(!firstTable->cellAt(0, 0).format().hasProperty(QTextFormat::TableCellBottomBorder));
    }
    editor.show();
    QCoreApplication::processEvents();

    auto *edit = editor.getTextEdit();
    const QImage img = renderFull(edit);
    auto findColorBounds = [&](const QColor &p_color) {
      QRect bounds;
      for (int y = 0; y < img.height(); ++y) {
        for (int x = 0; x < img.width(); ++x) {
          if (img.pixelColor(x, y) == p_color) {
            bounds |= QRect(x, y, 1, 1);
          }
        }
      }
      return bounds;
    };
    const QRect redBounds = findColorBounds(QColor(0xff, 0x00, 0x00));
    const QRect greenBounds = findColorBounds(QColor(0x00, 0xaa, 0x00));
    const QRect blueBounds = findColorBounds(QColor(0x00, 0x00, 0xff));
    QVERIFY(redBounds.width() >= 10);
    QVERIFY(greenBounds.width() >= 20);
    QVERIFY(blueBounds.height() >= 20);
    // Check interior of each authored border (excluding 1px orthogonal corner junctions).
    QCOMPARE(countMatchingPixels(img, redBounds.adjusted(1, 0, -1, 0), lightGrid), 0);
    QCOMPARE(countMatchingPixels(img, greenBounds.adjusted(1, 0, -1, 0), lightGrid), 0);
    QCOMPARE(countMatchingPixels(img, blueBounds.adjusted(0, 1, 0, -1), lightGrid), 0);
  }

  // 6. Scrolled partial repaint (both horizontally and vertically through a large cell)
  //    matches the full viewport render pixel-for-pixel (no cosmetic-stroker dash-phase shift).
  {
    VRichTextEditor editor(lightCfg);
    editor.resize(220, 140);
    editor.getTextEdit()->setLineWrapMode(QTextEdit::NoWrap);
    editor.setHtml(QStringLiteral(
        "<table border=\"0\" cellpadding=\"8\" cellspacing=\"0\" "
        "style=\"border-collapse:collapse;width:440px;\">"
        "<tr><td style=\"width:140px;\">long cell 0123456789<br/>line2<br/>line3<br/>line4</td>"
        "<td style=\"width:300px;\">col2 wide text 0123456789 abcdefghij klmnop</td></tr>"
        "<tr><td>row2 col1</td><td>row2 col2</td></tr>"
        "<tr><td>row3 col1</td><td>row3 col2</td></tr>"
        "<tr><td>row4 col1</td><td>row4 col2</td></tr>"
        "<tr><td>row5 col1</td><td>row5 col2</td></tr>"
        "<tr><td>row6 col1</td><td>row6 col2</td></tr>"
        "<tr><td>row7 col1</td><td>row7 col2</td></tr>"
        "</table>"));
    editor.show();
    QCoreApplication::processEvents();

    auto *edit = editor.getTextEdit();
    QVERIFY(edit->horizontalScrollBar()->maximum() > 45);
    QVERIFY(edit->verticalScrollBar()->maximum() > 25);
    edit->horizontalScrollBar()->setValue(45);
    edit->verticalScrollBar()->setValue(25);
    QCoreApplication::processEvents();

    const QImage fullImg = renderFull(edit);
    const QRect interiorClip(20, 15, 140, 85);
    QImage partialImg(edit->viewport()->size(), QImage::Format_ARGB32_Premultiplied);
    partialImg.fill(Qt::transparent);
    edit->viewport()->render(&partialImg, interiorClip.topLeft(), QRegion(interiorClip));
    QCOMPARE(partialImg.copy(interiorClip), fullImg.copy(interiorClip));
    QVERIFY(countMatchingPixels(fullImg, interiorClip, lightGrid) >= 8);
  }

  // 7. Merged-cell border eligibility & propagation:
  //    (a) Plain merged cell (no border width property) above [bordered, plain]: Qt paints
  //        the green border ONLY on the first segment, so the second segment MUST get gridlines.
  //    (b) Merged cell WITH an unrelated explicit border-width property below [bordered, plain]:
  //        Qt propagates the first upper cell's bottom border across the entire merged top edge,
  //        so the second segment MUST NOT be overpainted with gridlines.
  //    (c) Same two cases for vertical (rowspan) orientation.
  {
    VRichTextEditor editor(lightCfg);
    editor.resize(460, 420);
    editor.setHtml(QStringLiteral(
        "<table border=\"0\" cellpadding=\"8\" cellspacing=\"0\" "
        "style=\"border-collapse:collapse;\">"
        "<tr><td colspan=\"2\">plainWide</td></tr>"
        "<tr><td style=\"border-top:4px solid #00aa00;\">a1</td><td>a2</td></tr>"
        "</table>"
        "<p>s1</p>"
        "<table border=\"0\" cellpadding=\"8\" cellspacing=\"0\" "
        "style=\"border-collapse:collapse;\">"
        "<tr><td style=\"border-bottom:4px solid #cc6600;\">b1</td><td>b2</td></tr>"
        "<tr><td colspan=\"2\" style=\"border-left:1px solid #000000;\">wideBelow</td></tr>"
        "</table>"
        "<p>s2</p>"
        "<table border=\"0\" cellpadding=\"8\" cellspacing=\"0\" "
        "style=\"border-collapse:collapse;\">"
        "<tr><td rowspan=\"2\">plainTall</td>"
        "<td style=\"border-left:4px solid #0000ff;\">c1</td></tr>"
        "<tr><td>c2</td></tr>"
        "</table>"
        "<p>s3</p>"
        "<table border=\"0\" cellpadding=\"8\" cellspacing=\"0\" "
        "style=\"border-collapse:collapse;\">"
        "<tr><td style=\"border-right:4px solid #aa00aa;\">d1</td>"
        "<td rowspan=\"2\" style=\"border-top:1px solid #000000;\">tallRight</td></tr>"
        "<tr><td>d2</td></tr>"
        "</table>"));
    editor.show();
    QCoreApplication::processEvents();

    auto *edit = editor.getTextEdit();
    const QImage img = renderFull(edit);
    auto findColorBounds = [&](const QColor &p_color) {
      QRect bounds;
      for (int y = 0; y < img.height(); ++y) {
        for (int x = 0; x < img.width(); ++x) {
          if (img.pixelColor(x, y) == p_color) {
            bounds |= QRect(x, y, 1, 1);
          }
        }
      }
      return bounds;
    };

    const auto tables = editor.document()->rootFrame()->childFrames();
    QCOMPARE(tables.size(), 4);
    auto *tA = qobject_cast<QTextTable *>(tables[0]);
    auto *tB = qobject_cast<QTextTable *>(tables[1]);
    auto *tC = qobject_cast<QTextTable *>(tables[2]);
    auto *tD = qobject_cast<QTextTable *>(tables[3]);
    QVERIFY(tA && tB && tC && tD);

    // (a) Second segment above a2 MUST have gridlines; green border on a1 MUST NOT.
    const QRect greenBounds = findColorBounds(QColor(0x00, 0xaa, 0x00));
    QVERIFY(greenBounds.width() >= 10);
    QCOMPARE(countMatchingPixels(img, greenBounds.adjusted(1, 0, -1, 0), lightGrid), 0);
    const QRect a2Caret = edit->cursorRect(tA->cellAt(1, 1).firstCursorPosition());
    const QRect a2TopEdge(a2Caret.left(), greenBounds.top() - 1, qMax(14, a2Caret.width() + 14),
                          greenBounds.height() + 3);
    QVERIFY(countMatchingPixels(img, a2TopEdge, lightGrid) >= 3);

    // (b) Propagated orange border across wideBelow's top edge (including b2's segment)
    //     MUST NOT be overpainted with horizontal gridlines.
    const QRect orangeBounds = findColorBounds(QColor(0xcc, 0x66, 0x00));
    QVERIFY(orangeBounds.width() >= 30);
    const QRect b2Caret = edit->cursorRect(tB->cellAt(0, 1).firstCursorPosition());
    const QRect b2OrangeSegment(b2Caret.left(), orangeBounds.top(),
                                qMax(10, orangeBounds.right() - b2Caret.left() - 2),
                                orangeBounds.height());
    QVERIFY(countMatchingPixels(img, b2OrangeSegment, QColor(0xcc, 0x66, 0x00)) >= 10);
    QCOMPARE(countMatchingPixels(img, b2OrangeSegment, lightGrid), 0);

    // (c) Second vertical segment left of c2 MUST have gridlines; blue border on c1 MUST NOT.
    const QRect blueBounds = findColorBounds(QColor(0x00, 0x00, 0xff));
    QVERIFY(blueBounds.height() >= 10);
    QCOMPARE(countMatchingPixels(img, blueBounds.adjusted(0, 1, 0, -1), lightGrid), 0);
    const QRect c2Caret = edit->cursorRect(tC->cellAt(1, 1).firstCursorPosition());
    const QRect c2LeftEdge(blueBounds.left() - 1, c2Caret.top(), blueBounds.width() + 3,
                           c2Caret.height());
    QVERIFY(countMatchingPixels(img, c2LeftEdge, lightGrid) >= 3);

    // (d) Propagated purple border across tallRight's left edge (including d2's segment)
    //     MUST NOT be overpainted with vertical gridlines.
    const QRect purpleBounds = findColorBounds(QColor(0xaa, 0x00, 0xaa));
    QVERIFY(purpleBounds.height() >= 30);
    const QRect d2Caret = edit->cursorRect(tD->cellAt(1, 0).firstCursorPosition());
    const QRect d2PurpleSegment(purpleBounds.left(), d2Caret.top(), purpleBounds.width(),
                                qMax(10, purpleBounds.bottom() - d2Caret.top() - 2));
    QVERIFY(countMatchingPixels(img, d2PurpleSegment, QColor(0xaa, 0x00, 0xaa)) >= 10);
    QCOMPARE(countMatchingPixels(img, d2PurpleSegment, lightGrid), 0);
  }

  // 8. One-pixel-wide and one-pixel-high partial repaints match the full render pixel-for-pixel.
  {
    VRichTextEditor editor(lightCfg);
    editor.resize(320, 180);
    editor.setHtml(QStringLiteral("<table border=\"0\" cellpadding=\"8\" cellspacing=\"0\" "
                                  "style=\"border-collapse:collapse;\">"
                                  "<tr><td>alpha</td><td>beta</td></tr>"
                                  "<tr><td>gamma</td><td>delta</td></tr>"
                                  "</table>"));
    editor.show();
    QCoreApplication::processEvents();

    auto *edit = editor.getTextEdit();
    const QImage fullImg = renderFull(edit);

    // Select separate interior samples on horizontal (no vertical grid neighbors) and vertical
    // (no horizontal grid neighbors) dashed edges so corner junctions cannot mask dropped segments.
    QPoint horizSample(-1, -1);
    QPoint vertSample(-1, -1);
    for (int y = 1; y < fullImg.height() - 1; ++y) {
      for (int x = 1; x < fullImg.width() - 1; ++x) {
        if (fullImg.pixelColor(x, y) != lightGrid) {
          continue;
        }
        const bool noVertNeighbors =
            fullImg.pixelColor(x, y - 1) != lightGrid && fullImg.pixelColor(x, y + 1) != lightGrid;
        const bool noHorizNeighbors =
            fullImg.pixelColor(x - 1, y) != lightGrid && fullImg.pixelColor(x + 1, y) != lightGrid;
        if (horizSample.x() < 0 && noVertNeighbors && !noHorizNeighbors) {
          horizSample = QPoint(x, y);
        }
        if (vertSample.x() < 0 && noHorizNeighbors && !noVertNeighbors) {
          vertSample = QPoint(x, y);
        }
      }
    }
    QVERIFY(horizSample.x() >= 0);
    QVERIFY(vertSample.x() >= 0);

    const QRect onePxWide(horizSample.x(), 0, 1, fullImg.height());
    QImage stripW(edit->viewport()->size(), QImage::Format_ARGB32_Premultiplied);
    stripW.fill(Qt::transparent);
    edit->viewport()->render(&stripW, onePxWide.topLeft(), QRegion(onePxWide));
    QCOMPARE(stripW.copy(onePxWide), fullImg.copy(onePxWide));
    QCOMPARE(stripW.pixelColor(horizSample), lightGrid);

    const QRect onePxHigh(0, vertSample.y(), fullImg.width(), 1);
    QImage stripH(edit->viewport()->size(), QImage::Format_ARGB32_Premultiplied);
    stripH.fill(Qt::transparent);
    edit->viewport()->render(&stripH, onePxHigh.topLeft(), QRegion(onePxHigh));
    QCOMPARE(stripH.copy(onePxHigh), fullImg.copy(onePxHigh));
    QCOMPARE(stripH.pixelColor(vertSample), lightGrid);
  }

  // 9. Nested borderless table in the lower-left cell of a 2-row outer table whose right cell
  //    has rowspan="2": partial repaint ending inside row 2 still paints the nested gridlines.
  {
    VRichTextEditor editor(lightCfg);
    editor.resize(420, 240);
    editor.setHtml(QStringLiteral(
        "<table border=\"1\" cellpadding=\"6\" cellspacing=\"0\" "
        "style=\"border-collapse:collapse;border-color:#000000;\">"
        "<tr><td>top-left</td><td rowspan=\"2\">spanning-right<br/>line2<br/>line3</td></tr>"
        "<tr><td>"
        "<table border=\"0\" cellpadding=\"4\" cellspacing=\"0\" "
        "style=\"border-collapse:collapse;\">"
        "<tr><td>in1</td><td>in2</td></tr>"
        "<tr><td>in3</td><td>in4</td></tr>"
        "</table>"
        "</td></tr>"
        "</table>"));
    editor.show();
    QCoreApplication::processEvents();

    auto *edit = editor.getTextEdit();
    const QImage fullImg = renderFull(edit);
    auto *outerTable =
        qobject_cast<QTextTable *>(editor.document()->rootFrame()->childFrames().first());
    QVERIFY(outerTable != nullptr);
    QVERIFY(!outerTable->childFrames().isEmpty());
    auto *innerTable = qobject_cast<QTextTable *>(outerTable->childFrames().first());
    QVERIFY(innerTable != nullptr);

    const QRect in1Caret = edit->cursorRect(innerTable->cellAt(0, 0).firstCursorPosition());
    const QRect in4Caret = edit->cursorRect(innerTable->cellAt(1, 1).firstCursorPosition());
    const QRect partialClip =
        QRect(0, in1Caret.top() - 6, edit->viewport()->width(), in4Caret.top() - in1Caret.top() + 8)
            .intersected(fullImg.rect());
    QVERIFY(countMatchingPixels(fullImg, partialClip, lightGrid) >= 4);

    QImage partialImg(edit->viewport()->size(), QImage::Format_ARGB32_Premultiplied);
    partialImg.fill(Qt::transparent);
    edit->viewport()->render(&partialImg, partialClip.topLeft(), QRegion(partialClip));
    QCOMPARE(partialImg.copy(partialClip), fullImg.copy(partialClip));
  }

  // 10. Right-floating borderless table with following text flowing beside it: partial repaint
  //     through the floating table still paints its gridlines (not dropped by InFlow prefilter).
  {
    VRichTextEditor editor(lightCfg);
    editor.resize(420, 220);
    editor.setHtml(QStringLiteral("<table border=\"0\" cellpadding=\"6\" cellspacing=\"0\" "
                                  "style=\"border-collapse:collapse;float:right;\">"
                                  "<tr><td>f1</td><td>f2</td></tr>"
                                  "<tr><td>f3</td><td>f4</td></tr>"
                                  "<tr><td>f5</td><td>f6</td></tr>"
                                  "</table>"
                                  "<p>para one beside float</p><p>para two beside float</p>"
                                  "<p>para three beside float</p><p>para four beside float</p>"));
    editor.show();
    QCoreApplication::processEvents();

    auto *edit = editor.getTextEdit();
    const QImage fullImg = renderFull(edit);
    auto *floatTable =
        qobject_cast<QTextTable *>(editor.document()->rootFrame()->childFrames().first());
    QVERIFY(floatTable != nullptr);
    QCOMPARE(floatTable->frameFormat().position(), QTextFrameFormat::FloatRight);

    const QRect f3Caret = edit->cursorRect(floatTable->cellAt(1, 0).firstCursorPosition());
    const QRect f6Caret = edit->cursorRect(floatTable->cellAt(2, 1).firstCursorPosition());
    const QRect partialClip =
        QRect(0, f3Caret.top(), edit->viewport()->width(), f6Caret.bottom() - f3Caret.top() + 4)
            .intersected(fullImg.rect());
    QVERIFY(countMatchingPixels(fullImg, partialClip, lightGrid) >= 4);

    QImage partialImg(edit->viewport()->size(), QImage::Format_ARGB32_Premultiplied);
    partialImg.fill(Qt::transparent);
    edit->viewport()->render(&partialImg, partialClip.topLeft(), QRegion(partialClip));
    QCOMPARE(partialImg.copy(partialClip), fullImg.copy(partialClip));
  }
}

void TestRichTextEditor::testTableCopyCutPasteRowsAndColumns() {
  auto findTable = [](QTextDocument *p_doc) -> QTextTable * {
    if (!p_doc || !p_doc->rootFrame()) {
      return nullptr;
    }
    for (QTextFrame *f : p_doc->rootFrame()->childFrames()) {
      if (auto *t = qobject_cast<QTextTable *>(f)) {
        return t;
      }
    }
    return nullptr;
  };
  auto cellText = [](const QTextTable *p_table, int p_r, int p_c) {
    return p_table->cellAt(p_r, p_c).firstCursorPosition().block().text();
  };

  // 1. Single row copy/paste above & below (no selection) + rich formatting + undo/redo + TSV/HTML.
  {
    QApplication::clipboard()->clear();
    VRichTextEditor editor;
    editor.setHtml(QStringLiteral(
        "<table>"
        "<tr><td><b>A0</b></td><td align=\"center\"><span style=\"color:#cc3300\">B0</span></td>"
        "<td><code>C0</code></td></tr>"
        "<tr><td>A1</td><td>B1</td><td>C1</td></tr>"
        "<tr><td>A2</td><td>B2</td><td>C2</td></tr>"
        "</table>"));
    auto *edit = editor.getTextEdit();
    QTextTable *table = findTable(editor.document());
    QVERIFY(table != nullptr);
    QVERIFY(!editor.canPasteTableRows());
    QVERIFY(!editor.canPasteTableColumns());

    // Place caret in row 0, col 1 with no selection and copy current row.
    edit->setTextCursor(table->cellAt(0, 1).firstCursorPosition());
    editor.copyTableRows();
    QVERIFY(editor.canPasteTableRows());
    QVERIFY(!editor.canPasteTableColumns());

    const QMimeData *mime = QApplication::clipboard()->mimeData();
    QVERIFY(mime != nullptr);
    QVERIFY(mime->hasHtml());
    QCOMPARE(mime->text(), QStringLiteral("A0\tB0\tC0"));

    // Paste below row 2.
    edit->setTextCursor(table->cellAt(2, 0).firstCursorPosition());
    editor.pasteTableRows(true);
    QCOMPARE(table->rows(), 4);
    QCOMPARE(cellText(table, 3, 0), QStringLiteral("A0"));
    QCOMPARE(cellText(table, 3, 1), QStringLiteral("B0"));
    QCOMPARE(cellText(table, 3, 2), QStringLiteral("C0"));
    // Verify rich formatting preserved (bold, authored color, inline code).
    QTextCursor c0 = table->cellAt(3, 0).firstCursorPosition();
    c0.movePosition(QTextCursor::NextCharacter);
    QVERIFY(c0.charFormat().fontWeight() >= QFont::Bold);
    QTextCursor c1 = table->cellAt(3, 1).firstCursorPosition();
    c1.movePosition(QTextCursor::NextCharacter);
    QCOMPARE(c1.charFormat().foreground().color(), QColor(0xcc, 0x33, 0x00));
    QTextCursor c2 = table->cellAt(3, 2).firstCursorPosition();
    c2.movePosition(QTextCursor::NextCharacter);
    QVERIFY(VRichTextEditor::isInlineCodeFormat(c2.charFormat()));

    // Single undo removes pasted row; redo restores it.
    edit->undo();
    QCOMPARE(table->rows(), 3);
    edit->redo();
    QCOMPARE(table->rows(), 4);
    QCOMPARE(cellText(table, 3, 0), QStringLiteral("A0"));

    // Paste above row 1.
    edit->setTextCursor(table->cellAt(1, 0).firstCursorPosition());
    editor.pasteTableRows(false);
    QCOMPARE(table->rows(), 5);
    QCOMPARE(cellText(table, 1, 0), QStringLiteral("A0"));
    QCOMPARE(cellText(table, 2, 0), QStringLiteral("A1"));
  }

  // 2. Multi-row selection span: copy/cut/paste + single-cell text selection only copies 1 row.
  {
    QApplication::clipboard()->clear();
    VRichTextEditor editor;
    editor.setHtml(QStringLiteral("<table>"
                                  "<tr><td>R0C0</td><td>R0C1</td></tr>"
                                  "<tr><td>R1C0</td><td>R1C1</td></tr>"
                                  "<tr><td>R2C0</td><td>R2C1</td></tr>"
                                  "<tr><td>R3C0</td><td>R3C1</td></tr>"
                                  "</table>"));
    auto *edit = editor.getTextEdit();
    QTextTable *table = findTable(editor.document());
    QVERIFY(table != nullptr);

    // Single-cell text selection inside row 1 copies only row 1.
    QTextCursor textSel = table->cellAt(1, 0).firstCursorPosition();
    textSel.movePosition(QTextCursor::NextCharacter, QTextCursor::KeepAnchor, 2);
    edit->setTextCursor(textSel);
    editor.copyTableRows();
    edit->setTextCursor(table->cellAt(3, 0).firstCursorPosition());
    editor.pasteTableRows(true);
    QCOMPARE(table->rows(), 5);
    QCOMPARE(cellText(table, 4, 0), QStringLiteral("R1C0"));
    edit->undo();
    QCOMPARE(table->rows(), 4);

    // Multi-cell selection spanning rows 1..2: cut removes both rows, paste inserts both.
    QTextCursor multiRow = table->cellAt(1, 0).firstCursorPosition();
    multiRow.setPosition(table->cellAt(2, 1).lastCursorPosition().position(),
                         QTextCursor::KeepAnchor);
    edit->setTextCursor(multiRow);
    editor.cutTableRows();
    QCOMPARE(table->rows(), 2);
    QCOMPARE(cellText(table, 0, 0), QStringLiteral("R0C0"));
    QCOMPARE(cellText(table, 1, 0), QStringLiteral("R3C0"));

    // Paste cut rows above row 0.
    edit->setTextCursor(table->cellAt(0, 0).firstCursorPosition());
    editor.pasteTableRows(false);
    QCOMPARE(table->rows(), 4);
    QCOMPARE(cellText(table, 0, 0), QStringLiteral("R1C0"));
    QCOMPARE(cellText(table, 1, 0), QStringLiteral("R2C0"));
    QCOMPARE(cellText(table, 2, 0), QStringLiteral("R0C0"));
    QCOMPARE(cellText(table, 3, 0), QStringLiteral("R3C0"));

    // Cutting all rows is rejected (leaves table intact).
    QTextCursor allRows = table->cellAt(0, 0).firstCursorPosition();
    allRows.setPosition(table->cellAt(3, 1).lastCursorPosition().position(),
                        QTextCursor::KeepAnchor);
    edit->setTextCursor(allRows);
    editor.cutTableRows();
    QCOMPARE(table->rows(), 4);
  }

  // 3. Column copy/cut/paste (single and multi-column span) + column width constraints + undo/redo.
  {
    QApplication::clipboard()->clear();
    VRichTextEditor editor;
    editor.setHtml(QStringLiteral("<table>"
                                  "<tr><td>0A</td><td>0B</td><td>0C</td><td>0D</td></tr>"
                                  "<tr><td>1A</td><td>1B</td><td>1C</td><td>1D</td></tr>"
                                  "</table>"));
    auto *edit = editor.getTextEdit();
    QTextTable *table = findTable(editor.document());
    QVERIFY(table != nullptr);

    QTextTableFormat tf = table->format();
    tf.setColumnWidthConstraints({QTextLength(QTextLength::PercentageLength, 10),
                                  QTextLength(QTextLength::PercentageLength, 20),
                                  QTextLength(QTextLength::PercentageLength, 30),
                                  QTextLength(QTextLength::PercentageLength, 40)});
    table->setFormat(tf);

    // Select cols 1..2 and cut columns.
    QTextCursor colSel = table->cellAt(0, 1).firstCursorPosition();
    colSel.setPosition(table->cellAt(0, 2).lastCursorPosition().position(),
                       QTextCursor::KeepAnchor);
    edit->setTextCursor(colSel);
    editor.cutTableColumns();
    QCOMPARE(table->columns(), 2);
    QCOMPARE(cellText(table, 0, 0), QStringLiteral("0A"));
    QCOMPARE(cellText(table, 0, 1), QStringLiteral("0D"));
    QCOMPARE(table->format().columnWidthConstraints().size(), 2);
    QCOMPARE(table->format().columnWidthConstraints()[0].rawValue(), 10.0);
    QCOMPARE(table->format().columnWidthConstraints()[1].rawValue(), 40.0);

    // Paste cut columns to the left of col 0.
    edit->setTextCursor(table->cellAt(0, 0).firstCursorPosition());
    editor.pasteTableColumns(false);
    QCOMPARE(table->columns(), 4);
    QCOMPARE(cellText(table, 0, 0), QStringLiteral("0B"));
    QCOMPARE(cellText(table, 0, 1), QStringLiteral("0C"));
    QCOMPARE(cellText(table, 0, 2), QStringLiteral("0A"));
    QCOMPARE(cellText(table, 1, 0), QStringLiteral("1B"));
    QCOMPARE(cellText(table, 1, 1), QStringLiteral("1C"));
    QCOMPARE(table->format().columnWidthConstraints().size(), 4);
    QCOMPARE(table->format().columnWidthConstraints()[0].rawValue(), 20.0);
    QCOMPARE(table->format().columnWidthConstraints()[1].rawValue(), 30.0);

    // Single undo restores 2-column table.
    edit->undo();
    QCOMPARE(table->columns(), 2);
    edit->redo();
    QCOMPARE(table->columns(), 4);
  }

  // 4. Merged cells: internal merges preserved, boundary-crossing copy/paste rejected.
  {
    QApplication::clipboard()->clear();
    VRichTextEditor editor;
    editor.setHtml(QStringLiteral("<table>"
                                  "<tr><td rowspan=\"2\">V01</td><td>R0C1</td><td>R0C2</td></tr>"
                                  "<tr><td colspan=\"2\">H12</td></tr>"
                                  "<tr><td>R2C0</td><td>R2C1</td><td>R2C2</td></tr>"
                                  "</table>"));
    auto *edit = editor.getTextEdit();
    QTextTable *table = findTable(editor.document());
    QVERIFY(table != nullptr);

    // Caret in (0, 1) (only row 0): row 0 has V01 crossing into row 1 -> copy rejected.
    edit->setTextCursor(table->cellAt(0, 1).firstCursorPosition());
    editor.copyTableRows();
    QVERIFY(!editor.canPasteTableRows());

    // Select rows 0..1 (fully contains V01 rowspan=2 and H12 colspan=2) -> succeeds.
    QTextCursor spanSel = table->cellAt(0, 0).firstCursorPosition();
    spanSel.setPosition(table->cellAt(1, 1).lastCursorPosition().position(),
                        QTextCursor::KeepAnchor);
    edit->setTextCursor(spanSel);
    editor.copyTableRows();
    QVERIFY(editor.canPasteTableRows());

    // Paste below row 0 is blocked (seam between row 0 and row 1 is crossed by V01).
    edit->setTextCursor(table->cellAt(0, 1).firstCursorPosition());
    editor.pasteTableRows(true);
    QCOMPARE(table->rows(), 3);

    // Paste below row 2 succeeds and preserves both rowspan=2 and colspan=2.
    edit->setTextCursor(table->cellAt(2, 0).firstCursorPosition());
    editor.pasteTableRows(true);
    QCOMPARE(table->rows(), 5);
    QCOMPARE(table->cellAt(3, 0).rowSpan(), 2);
    QCOMPARE(cellText(table, 3, 0), QStringLiteral("V01"));
    QCOMPARE(table->cellAt(4, 1).columnSpan(), 2);
    QCOMPARE(cellText(table, 4, 1), QStringLiteral("H12"));

    // Column copy of col 0 (contains V01 rowspan=2, no horizontal crossing) succeeds.
    edit->setTextCursor(table->cellAt(2, 0).firstCursorPosition());
    editor.copyTableColumns();
    QVERIFY(editor.canPasteTableColumns());
    // Paste right of col 1 is blocked (seam between col 1 and col 2 crossed by H12 colspan=2).
    edit->setTextCursor(table->cellAt(0, 1).firstCursorPosition());
    editor.pasteTableColumns(true);
    QCOMPARE(table->columns(), 3);
    // Paste right of col 2 succeeds and preserves V01 rowspan=2.
    edit->setTextCursor(table->cellAt(0, 2).firstCursorPosition());
    editor.pasteTableColumns(true);
    QCOMPARE(table->columns(), 4);
    QCOMPARE(table->cellAt(0, 3).rowSpan(), 2);
    QCOMPARE(cellText(table, 0, 3), QStringLiteral("V01"));
  }

  // 5. Dimension mismatch auto-expansion (including right-edge rowspan=2 safety).
  {
    QApplication::clipboard()->clear();
    VRichTextEditor srcEditor;
    srcEditor.setHtml(QStringLiteral("<table>"
                                     "<tr><td>X1</td><td>X2</td><td>X3</td><td>X4</td></tr>"
                                     "</table>"));
    QTextTable *srcTable = findTable(srcEditor.document());
    srcEditor.getTextEdit()->setTextCursor(srcTable->cellAt(0, 0).firstCursorPosition());
    srcEditor.copyTableRows();

    VRichTextEditor dstEditor;
    dstEditor.setHtml(QStringLiteral("<table>"
                                     "<tr><td>D00</td><td rowspan=\"2\">RightSpan</td></tr>"
                                     "<tr><td>D10</td></tr>"
                                     "</table>"));
    QTextTable *dstTable = findTable(dstEditor.document());
    dstEditor.getTextEdit()->setTextCursor(dstTable->cellAt(1, 0).firstCursorPosition());
    dstEditor.pasteTableRows(true);
    QCOMPARE(dstTable->rows(), 3);
    QCOMPARE(dstTable->columns(), 4);
    QCOMPARE(dstTable->cellAt(0, 1).rowSpan(), 2);
    QCOMPARE(cellText(dstTable, 0, 1), QStringLiteral("RightSpan"));
    QCOMPARE(cellText(dstTable, 2, 3), QStringLiteral("X4"));

    // Paste 3-row column into a 1-row table auto-expands rows.
    dstEditor.getTextEdit()->setTextCursor(dstTable->cellAt(0, 0).firstCursorPosition());
    dstEditor.copyTableColumns();
    VRichTextEditor shortEditor;
    shortEditor.setHtml(QStringLiteral("<table><tr><td>S0</td></tr></table>"));
    QTextTable *shortTable = findTable(shortEditor.document());
    shortEditor.getTextEdit()->setTextCursor(shortTable->cellAt(0, 0).firstCursorPosition());
    shortEditor.pasteTableColumns(true);
    QCOMPARE(shortTable->rows(), 3);
    QCOMPARE(shortTable->columns(), 2);
    QCOMPARE(cellText(shortTable, 0, 1), QStringLiteral("D00"));
    QCOMPARE(cellText(shortTable, 1, 1), QStringLiteral("D10"));
    QCOMPARE(cellText(shortTable, 2, 1), QStringLiteral("X1"));
  }

  // 6. Cross-document numbered list preservation, source immutability, and undo/redo.
  {
    QApplication::clipboard()->clear();
    VRichTextEditor srcEditor;
    srcEditor.setHtml(
        QStringLiteral("<table>"
                       "<tr><td><ol><li>One</li><li>Two</li></ol></td><td>Side</td></tr>"
                       "</table>"));
    QTextTable *srcTable = findTable(srcEditor.document());
    QTextList *srcList = srcTable->cellAt(0, 0).firstCursorPosition().block().textList();
    QVERIFY(srcList != nullptr);
    QCOMPARE(srcList->count(), 2);
    srcEditor.getTextEdit()->setTextCursor(srcTable->cellAt(0, 0).firstCursorPosition());
    srcEditor.copyTableRows();

    VRichTextEditor dstEditor;
    dstEditor.setHtml(QStringLiteral("<table><tr><td>Orig0</td><td>Orig1</td></tr></table>"));
    QTextTable *dstTable = findTable(dstEditor.document());
    dstEditor.getTextEdit()->setTextCursor(dstTable->cellAt(0, 0).firstCursorPosition());
    dstEditor.pasteTableRows(true);
    QCOMPARE(dstTable->rows(), 2);

    QTextBlock b0 = dstTable->cellAt(1, 0).firstCursorPosition().block();
    QTextBlock b1 = b0.next();
    QVERIFY(b0.textList() != nullptr);
    QVERIFY(b0.textList() != srcList);
    QCOMPARE(b0.textList()->document(), dstEditor.document());
    QCOMPARE(b0.textList(), b1.textList());
    QCOMPARE(b0.textList()->count(), 2);
    QCOMPARE(b0.text(), QStringLiteral("One"));
    QCOMPARE(b1.text(), QStringLiteral("Two"));
    // Source list remained untouched.
    QCOMPARE(srcList->count(), 2);
    QCOMPARE(srcList->document(), srcEditor.document());

    dstEditor.getTextEdit()->undo();
    QCOMPARE(dstTable->rows(), 1);
    dstEditor.getTextEdit()->redo();
    QCOMPARE(dstTable->rows(), 2);
    QCOMPARE(dstTable->cellAt(1, 0).firstCursorPosition().block().textList()->count(), 2);
  }

  // 7. Cross-theme paste preserves authored colors and adopts/switches destination theme brushes.
  {
    QApplication::clipboard()->clear();
    auto makeThemeConfig = [](const QColor &p_codeBg, const QColor &p_codeFg) {
      const QString json =
          QStringLiteral("{\"metadata\":{\"type\":\"vtextedit\",\"name\":\"Test\"},"
                         "\"richtext-styles\":{\"InlineCode\":{"
                         "\"background-color\":\"%1\",\"text-color\":\"%2\"}}}")
              .arg(p_codeBg.name(), p_codeFg.name());
      auto cfg = QSharedPointer<RichTextEditorConfig>::create();
      cfg->m_theme = Theme::createThemeFromContent(json);
      Q_ASSERT(cfg->m_theme != nullptr);
      return cfg;
    };
    const QColor srcBg(0xee, 0xee, 0xee);
    const QColor srcFg(0x11, 0x11, 0x11);
    const QColor dstBg(0x22, 0x22, 0x28);
    const QColor dstFg(0xdd, 0xee, 0xff);
    const QColor swBg(0x33, 0x44, 0x55);
    const QColor swFg(0xff, 0xcc, 0x00);

    VRichTextEditor srcEditor(makeThemeConfig(srcBg, srcFg));
    srcEditor.setHtml(
        QStringLiteral("<table><tr><td><code>sym</code></td>"
                       "<td><span style=\"color:#12ab34\">auth</span></td></tr></table>"));
    QTextTable *srcTable = findTable(srcEditor.document());
    srcEditor.getTextEdit()->setTextCursor(srcTable->cellAt(0, 0).firstCursorPosition());
    srcEditor.copyTableRows();

    VRichTextEditor dstEditor(makeThemeConfig(dstBg, dstFg));
    dstEditor.setHtml(QStringLiteral("<table><tr><td>base0</td><td>base1</td></tr></table>"));
    QTextTable *dstTable = findTable(dstEditor.document());
    dstEditor.getTextEdit()->setTextCursor(dstTable->cellAt(0, 0).firstCursorPosition());
    dstEditor.pasteTableRows(true);
    QCOMPARE(dstTable->rows(), 2);

    QTextCursor codeCur = dstTable->cellAt(1, 0).firstCursorPosition();
    codeCur.movePosition(QTextCursor::NextCharacter);
    QCOMPARE(codeCur.charFormat().background().color(), dstBg);
    QCOMPARE(codeCur.charFormat().foreground().color(), dstFg);
    QTextCursor authCur = dstTable->cellAt(1, 1).firstCursorPosition();
    authCur.movePosition(QTextCursor::NextCharacter);
    QCOMPARE(authCur.charFormat().foreground().color(), QColor(0x12, 0xab, 0x34));

    // Live theme switch updates highlighter overlay for pasted theme-owned brushes while keeping
    // authored color, and exported HTML remains theme-portable on reload.
    auto swCfg = makeThemeConfig(swBg, swFg);
    dstEditor.setConfig(swCfg);
    QCoreApplication::processEvents();
    const QTextBlock codeBlk = dstTable->cellAt(1, 0).firstCursorPosition().block();
    QVERIFY(codeBlk.layout() != nullptr);
    bool sawSwitchedOverlay = false;
    for (const QTextLayout::FormatRange &r : codeBlk.layout()->formats()) {
      if (r.format.background().color() == swBg && r.format.foreground().color() == swFg) {
        sawSwitchedOverlay = true;
        break;
      }
    }
    QVERIFY(sawSwitchedOverlay);
    VRichTextEditor reloadEditor(swCfg);
    reloadEditor.setHtml(dstEditor.toHtml());
    QTextTable *reloadTable = findTable(reloadEditor.document());
    QVERIFY(reloadTable != nullptr);
    QTextCursor reloadCode = reloadTable->cellAt(1, 0).firstCursorPosition();
    reloadCode.movePosition(QTextCursor::NextCharacter);
    QCOMPARE(reloadCode.charFormat().background().color(), swBg);
    QCOMPARE(reloadCode.charFormat().foreground().color(), swFg);
    QTextCursor reloadAuth = reloadTable->cellAt(1, 1).firstCursorPosition();
    reloadAuth.movePosition(QTextCursor::NextCharacter);
    QCOMPARE(reloadAuth.charFormat().foreground().color(), QColor(0x12, 0xab, 0x34));
  }

  // 8. Read-only mode + malformed/mismatched/oversized clipboard rejection.
  {
    QApplication::clipboard()->clear();
    VRichTextEditor editor;
    editor.setHtml(QStringLiteral("<table>"
                                  "<tr><td>A</td><td>B</td></tr>"
                                  "<tr><td>C</td><td>D</td></tr>"
                                  "</table>"));
    QTextTable *table = findTable(editor.document());
    editor.getTextEdit()->setTextCursor(table->cellAt(0, 0).firstCursorPosition());
    editor.setReadOnly(true);
    editor.copyTableRows();
    QVERIFY(!editor.canPasteTableRows());
    editor.cutTableRows();
    QCOMPARE(table->rows(), 2);
    editor.pasteTableRows(true);
    QCOMPARE(table->rows(), 2);
    editor.setReadOnly(false);
    QVERIFY(editor.canPasteTableRows());

    // Metadata mismatch (claims 2 rows, HTML has 1 row) is rejected with no mutation.
    auto *badMeta = new QMimeData();
    badMeta->setData(QStringLiteral("application/x-vtextedit-table-rows"),
                     QByteArray("{\"version\":1,\"kind\":\"rows\",\"rows\":2,\"cols\":2,"
                                "\"html\":\"<table><tr><td>1</td><td>2</td></tr></table>\"}"));
    QApplication::clipboard()->setMimeData(badMeta);
    editor.pasteTableRows(true);
    QCOMPARE(table->rows(), 2);

    // Valid individual 499 x 20 payload (9,980 <= 10,000 cells, matching HTML) pasted into a
    // 2-row table produces 501 rows (<= 1000) and 20 cols (<= 200), isolating the 10,000
    // cell-product limit (10,020 > 10,000).
    auto *oversized = new QMimeData();
    oversized->setData(
        QStringLiteral("application/x-vtextedit-table-rows"),
        QByteArray("{\"version\":1,\"kind\":\"rows\",\"rows\":499,\"cols\":20,\"html\":\"<table>") +
            QByteArray("<tr><td colspan=\\\"20\\\">x</td></tr>").repeated(499) +
            QByteArray("</table>\"}"));
    QApplication::clipboard()->setMimeData(oversized);
    QVERIFY(!editor.canPasteTableRows());
    editor.pasteTableRows(true);
    QCOMPARE(table->rows(), 2);

    // Pre-decode HTML bound rejects small declared dims with > 10,000 <td> tags BEFORE import
    // (observable directly via canPasteTableRows() == false).
    auto *spoofMime = new QMimeData();
    spoofMime->setData(
        QStringLiteral("application/x-vtextedit-table-rows"),
        QByteArray(
            "{\"version\":1,\"kind\":\"rows\",\"rows\":1,\"cols\":1,\"html\":\"<table><tr>") +
            QByteArray("<td>x</td>").repeated(10005) + QByteArray("</tr></table>\"}"));
    QApplication::clipboard()->setMimeData(spoofMime);
    QVERIFY(!editor.canPasteTableRows());
    editor.pasteTableRows(true);
    QCOMPARE(table->rows(), 2);

    // Pre-decode HTML bound handles quoted '>' inside attributes before colspan, and rejects
    // uneven rectangular grids (51 rows x 200 max cols = 10,200 > 10,000 despite only 250 area).
    auto *quotedAttrSpoof = new QMimeData();
    quotedAttrSpoof->setData(
        QStringLiteral("application/x-vtextedit-table-rows"),
        QByteArray("{\"version\":1,\"kind\":\"rows\",\"rows\":1,\"cols\":1,\"html\":\"<table>"
                   "<tr><td title=\\\"a>b\\\" colspan=\\\"200\\\">a</td></tr>") +
            QByteArray("<tr><td>b</td></tr>").repeated(50) + QByteArray("</table>\"}"));
    QApplication::clipboard()->setMimeData(quotedAttrSpoof);
    QVERIFY(!editor.canPasteTableRows());
    editor.pasteTableRows(true);
    QCOMPARE(table->rows(), 2);

    // Carried rowspan occupancy + leading-whitespace span value: 51 rows x (1 + 196 = 197 cols)
    // = 10,047 > 10,000 logical grid cells is rejected before import.
    auto *carriedRowspanSpoof = new QMimeData();
    carriedRowspanSpoof->setData(
        QStringLiteral("application/x-vtextedit-table-rows"),
        QByteArray("{\"version\":1,\"kind\":\"rows\",\"rows\":1,\"cols\":1,\"html\":\"<table>"
                   "<tr><td rowspan=\\\" 2\\\">a</td></tr>"
                   "<tr><td colspan=\\\" 196\\\">b</td></tr>") +
            QByteArray("<tr><td>c</td></tr>").repeated(49) + QByteArray("</table>\"}"));
    QApplication::clipboard()->setMimeData(carriedRowspanSpoof);
    QVERIFY(!editor.canPasteTableRows());
    editor.pasteTableRows(true);
    QCOMPARE(table->rows(), 2);

    // Cut symmetry: a row whose serialized HTML exceeds the 16 MiB clipboard bound is NOT cut
    // (both document and previous clipboard content remain untouched).
    auto *prevMime = new QMimeData();
    prevMime->setText(QStringLiteral("keep-me"));
    QApplication::clipboard()->setMimeData(prevMime);
    VRichTextEditor hugeEd;
    hugeEd.setHtml(QStringLiteral("<table><tr><td>A</td></tr><tr><td>B</td></tr></table>"));
    QTextTable *hugeTable = findTable(hugeEd.document());
    QVERIFY(hugeTable != nullptr);
    QTextCursor fillCur = hugeTable->cellAt(0, 0).firstCursorPosition();
    fillCur.insertText(QString(17 * 1024 * 1024, QLatin1Char('x')));
    hugeEd.getTextEdit()->setTextCursor(hugeTable->cellAt(0, 0).firstCursorPosition());
    hugeEd.cutTableRows();
    QCOMPARE(hugeTable->rows(), 2);
    QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("keep-me"));

    // Malformed JSON is rejected.
    auto *malformed = new QMimeData();
    malformed->setData(QStringLiteral("application/x-vtextedit-table-columns"),
                       QByteArray("{not-json"));
    QApplication::clipboard()->setMimeData(malformed);
    QVERIFY(!editor.canPasteTableColumns());
    editor.pasteTableColumns(true);
    QCOMPARE(table->columns(), 2);
  }

  // 10. Cutting merged row/column ranges + interior column paste between vertical merges +
  //     fixed-width column paste into freshly inserted table with empty constraints.
  {
    QApplication::clipboard()->clear();
    // 10a. Cut rows 0..1 containing a rowspan=2 cell from a 3-row table; surviving row 2 intact.
    VRichTextEditor rowCutEd;
    rowCutEd.setHtml(QStringLiteral("<table>"
                                    "<tr><td rowspan=\"2\">V01</td><td>R0C1</td><td>R0C2</td></tr>"
                                    "<tr><td colspan=\"2\">H12</td></tr>"
                                    "<tr><td>Surv0</td><td>Surv1</td><td>Surv2</td></tr>"
                                    "</table>"));
    auto *rcEdit = rowCutEd.getTextEdit();
    QTextTable *rcTable = findTable(rowCutEd.document());
    QVERIFY(rcTable != nullptr);
    QTextCursor cutRowSel = rcTable->cellAt(0, 0).firstCursorPosition();
    cutRowSel.setPosition(rcTable->cellAt(1, 1).lastCursorPosition().position(),
                          QTextCursor::KeepAnchor);
    rcEdit->setTextCursor(cutRowSel);
    rowCutEd.cutTableRows();
    QCOMPARE(rcTable->rows(), 1);
    QCOMPARE(cellText(rcTable, 0, 0), QStringLiteral("Surv0"));
    QCOMPARE(cellText(rcTable, 0, 1), QStringLiteral("Surv1"));
    QCOMPARE(cellText(rcTable, 0, 2), QStringLiteral("Surv2"));

    // Paste cut rows below surviving row -> merges and text round-trip intact.
    rcEdit->setTextCursor(rcTable->cellAt(0, 0).firstCursorPosition());
    rowCutEd.pasteTableRows(true);
    QCOMPARE(rcTable->rows(), 3);
    QCOMPARE(cellText(rcTable, 0, 0), QStringLiteral("Surv0"));
    QCOMPARE(rcTable->cellAt(1, 0).rowSpan(), 2);
    QCOMPARE(cellText(rcTable, 1, 0), QStringLiteral("V01"));
    QCOMPARE(rcTable->cellAt(2, 1).columnSpan(), 2);
    QCOMPARE(cellText(rcTable, 2, 1), QStringLiteral("H12"));
    // Single undo removes pasted rows; second undo restores original 3-row table with merges.
    rcEdit->undo();
    QCOMPARE(rcTable->rows(), 1);
    rcEdit->undo();
    QCOMPARE(rcTable->rows(), 3);
    QCOMPARE(rcTable->cellAt(0, 0).rowSpan(), 2);
    QCOMPARE(cellText(rcTable, 2, 0), QStringLiteral("Surv0"));

    // 10b. Cut cols 0..1 containing a colspan=2 cell from a 3-col table; surviving col 2 intact.
    VRichTextEditor colCutEd;
    colCutEd.setHtml(QStringLiteral("<table>"
                                    "<tr><td colspan=\"2\">M01</td><td>Keep0</td></tr>"
                                    "<tr><td>L0</td><td>L1</td><td>Keep1</td></tr>"
                                    "</table>"));
    auto *ccEdit = colCutEd.getTextEdit();
    QTextTable *ccTable = findTable(colCutEd.document());
    QVERIFY(ccTable != nullptr);
    QTextCursor cutColSel = ccTable->cellAt(0, 0).firstCursorPosition();
    cutColSel.setPosition(ccTable->cellAt(1, 1).lastCursorPosition().position(),
                          QTextCursor::KeepAnchor);
    ccEdit->setTextCursor(cutColSel);
    colCutEd.cutTableColumns();
    QCOMPARE(ccTable->columns(), 1);
    QCOMPARE(cellText(ccTable, 0, 0), QStringLiteral("Keep0"));
    QCOMPARE(cellText(ccTable, 1, 0), QStringLiteral("Keep1"));
    ccEdit->undo();
    QCOMPARE(ccTable->columns(), 3);
    QCOMPARE(ccTable->cellAt(0, 0).columnSpan(), 2);
    QCOMPARE(cellText(ccTable, 0, 2), QStringLiteral("Keep0"));

    // 10c. Interior column paste between two rowspan=2 columns: | A(rs=2) | B(rs=2) | C0 / C1 |.
    VRichTextEditor srcColEd;
    srcColEd.setHtml(QStringLiteral("<table><tr><td>P0</td></tr><tr><td>P1</td></tr></table>"));
    QTextTable *srcColTable = findTable(srcColEd.document());
    srcColEd.getTextEdit()->setTextCursor(srcColTable->cellAt(0, 0).firstCursorPosition());
    srcColEd.copyTableColumns();

    VRichTextEditor interiorEd;
    interiorEd.setHtml(
        QStringLiteral("<table>"
                       "<tr><td rowspan=\"2\">A</td><td rowspan=\"2\">B</td><td>C0</td></tr>"
                       "<tr><td>C1</td></tr>"
                       "</table>"));
    auto *intEdit = interiorEd.getTextEdit();
    QTextTable *intTable = findTable(interiorEd.document());
    QVERIFY(intTable != nullptr);
    // Paste column between A (col 0) and B (col 1) -> paste left of col 1.
    intEdit->setTextCursor(intTable->cellAt(0, 1).firstCursorPosition());
    interiorEd.pasteTableColumns(false);
    QCOMPARE(intTable->rows(), 2);
    QCOMPARE(intTable->columns(), 4);
    QCOMPARE(intTable->cellAt(0, 0).rowSpan(), 2);
    QCOMPARE(cellText(intTable, 0, 0), QStringLiteral("A"));
    QCOMPARE(cellText(intTable, 0, 1), QStringLiteral("P0"));
    QCOMPARE(cellText(intTable, 1, 1), QStringLiteral("P1"));
    QCOMPARE(intTable->cellAt(0, 2).rowSpan(), 2);
    QCOMPARE(cellText(intTable, 0, 2), QStringLiteral("B"));
    QCOMPARE(cellText(intTable, 0, 3), QStringLiteral("C0"));
    QCOMPARE(cellText(intTable, 1, 3), QStringLiteral("C1"));
    intEdit->undo();
    QCOMPARE(intTable->columns(), 3);
    QCOMPARE(intTable->cellAt(0, 0).rowSpan(), 2);
    QCOMPARE(intTable->cellAt(0, 1).rowSpan(), 2);
    QCOMPARE(cellText(intTable, 0, 2), QStringLiteral("C0"));
    QCOMPARE(cellText(intTable, 1, 2), QStringLiteral("C1"));

    // 10d. Pasting fixed-width column into freshly inserted table initializes constraints.
    VRichTextEditor widthSrcEd;
    widthSrcEd.setHtml(QStringLiteral("<table><tr><td>W0</td><td>W1</td></tr></table>"));
    QTextTable *wSrcTable = findTable(widthSrcEd.document());
    QTextTableFormat wtf = wSrcTable->format();
    wtf.setColumnWidthConstraints(
        {QTextLength(QTextLength::FixedLength, 120), QTextLength(QTextLength::FixedLength, 80)});
    wSrcTable->setFormat(wtf);
    widthSrcEd.getTextEdit()->setTextCursor(wSrcTable->cellAt(0, 0).firstCursorPosition());
    widthSrcEd.copyTableColumns();

    VRichTextEditor freshEd;
    freshEd.insertTable(1, 2);
    QTextTable *freshTable = findTable(freshEd.document());
    QVERIFY(freshTable != nullptr);
    QVERIFY(freshTable->format().columnWidthConstraints().isEmpty());
    freshEd.getTextEdit()->setTextCursor(freshTable->cellAt(0, 0).firstCursorPosition());
    freshEd.pasteTableColumns(true);
    QCOMPARE(freshTable->columns(), 3);
    const QList<QTextLength> freshConstraints = freshTable->format().columnWidthConstraints();
    QCOMPARE(freshConstraints.size(), 3);
    QCOMPARE(freshConstraints[0].type(), QTextLength::VariableLength);
    QCOMPARE(freshConstraints[1].type(), QTextLength::FixedLength);
    QCOMPARE(freshConstraints[1].rawValue(), 120.0);
    QCOMPARE(freshConstraints[2].type(), QTextLength::VariableLength);
  }

  // 9. Context menu preserves multi-cell selection for Copy/Cut Rows & Columns and updates labels.
  {
    QApplication::clipboard()->clear();
    class TestableRichTextEditor : public VRichTextEditor {
    public:
      using VRichTextEditor::VRichTextEditor;
      std::unique_ptr<QMenu> buildContextMenuAt(const QPoint &p_vpPos) {
        QContextMenuEvent ev(QContextMenuEvent::Mouse, p_vpPos,
                             getTextEdit()->viewport()->mapToGlobal(p_vpPos));
        prepareTableContextMenuCursor(&ev);
        std::unique_ptr<QMenu> menu(getTextEdit()->createStandardContextMenu(ev.pos()));
        prependTableMenu(&ev, menu.get());
        return menu;
      }
    };

    TestableRichTextEditor editor;
    editor.resize(500, 300);
    editor.setHtml(QStringLiteral("<table>"
                                  "<tr><td>A0</td><td>B0</td><td>C0</td></tr>"
                                  "<tr><td>A1</td><td>B1</td><td>C1</td></tr>"
                                  "<tr><td>A2</td><td>B2</td><td>C2</td></tr>"
                                  "</table>"));
    editor.show();
    QVERIFY(QTest::qWaitForWindowExposed(&editor));
    QCoreApplication::processEvents();

    QTextTable *table = findTable(editor.document());
    QVERIFY(table != nullptr);
    auto *layout = editor.document()->documentLayout();
    auto cellCenter = [&](int p_r, int p_c) {
      const QRectF r =
          layout->blockBoundingRect(table->cellAt(p_r, p_c).firstCursorPosition().block());
      return QPoint(qRound(r.left() + 8), qRound(r.center().y()));
    };

    // Select rows 0..1, cols 0..1 and right-click inside (0, 0).
    QTextCursor sel = table->cellAt(0, 0).firstCursorPosition();
    sel.setPosition(table->cellAt(1, 1).lastCursorPosition().position(), QTextCursor::KeepAnchor);
    editor.getTextEdit()->setTextCursor(sel);

    auto menu = editor.buildContextMenuAt(cellCenter(0, 0));
    QMenu *tableMenu = menu->findChild<QMenu *>(QStringLiteral("vteRichTextTableMenu"));
    QVERIFY(tableMenu != nullptr);
    QAction *copyRowsAct = tableMenu->findChild<QAction *>(QStringLiteral("CopyRows"));
    QAction *cutRowsAct = tableMenu->findChild<QAction *>(QStringLiteral("CutRows"));
    QAction *copyColsAct = tableMenu->findChild<QAction *>(QStringLiteral("CopyColumns"));
    QAction *pasteRowsBelowAct = tableMenu->findChild<QAction *>(QStringLiteral("PasteRowsBelow"));
    QVERIFY(copyRowsAct && copyRowsAct->isEnabled());
    QVERIFY(cutRowsAct && cutRowsAct->isEnabled());
    QVERIFY(copyColsAct && copyColsAct->isEnabled());
    QVERIFY(pasteRowsBelowAct && !pasteRowsBelowAct->isEnabled());
    QCOMPARE(copyRowsAct->text(), QStringLiteral("Copy Rows"));
    QCOMPARE(cutRowsAct->text(), QStringLiteral("Cut Rows"));
    QCOMPARE(copyColsAct->text(), QStringLiteral("Copy Columns"));

    // Trigger Copy Rows via context menu -> should copy 2 rows (preserving selection).
    copyRowsAct->trigger();
    QCoreApplication::processEvents();

    // Open menu at row 2 -> Paste Rows Below is enabled with plural label.
    auto menu2 = editor.buildContextMenuAt(cellCenter(2, 0));
    QMenu *tableMenu2 = menu2->findChild<QMenu *>(QStringLiteral("vteRichTextTableMenu"));
    QVERIFY(tableMenu2 != nullptr);
    QAction *pasteBelow2 = tableMenu2->findChild<QAction *>(QStringLiteral("PasteRowsBelow"));
    QVERIFY(pasteBelow2 && pasteBelow2->isEnabled());
    QCOMPARE(pasteBelow2->text(), QStringLiteral("Paste Rows Below"));
    pasteBelow2->trigger();
    QCoreApplication::processEvents();
    QCOMPARE(table->rows(), 5);
    QCOMPARE(cellText(table, 3, 0), QStringLiteral("A0"));
    QCOMPARE(cellText(table, 4, 0), QStringLiteral("A1"));
  }
}

void TestRichTextEditor::testCodeBlockMultilinePaste() {
  // Invoke VTextEdit::insertFromMimeData() directly (exact entry point of QTextEdit::paste())
  // so tests are deterministic and immune to Windows OS clipboard lock contention.
  class MimePasteAccessor : public VTextEdit {
  public:
    static void pasteMime(VTextEdit *p_edit, const QMimeData *p_mime) {
      const auto insert = &MimePasteAccessor::insertFromMimeData;
      (p_edit->*insert)(p_mime);
    }
  };

  const QString cppSnippet =
      QStringLiteral("#include <iostream>\n"
                     "/* Multiline comment highlighting */\n"
                     "int main() {\n"
                     "  std::cout << \"Hello, VNote Rich Text Editor!\" << std::endl;\n"
                     "  return 0;\n"
                     "}");
  const QStringList cppLines = cppSnippet.split(QLatin1Char('\n'));

  // 1. Plain-text-only MIME paste into an unlabelled code block (at end of line & at pos 0).
  {
    VRichTextEditor editor;
    editor.setHtml(QStringLiteral("<pre>Plain unlabelled code block.</pre><p>After</p>"));
    auto *doc = editor.document();
    auto *edit = editor.getTextEdit();

    // Place cursor at end of block 0, insert a newline, then paste plain text via clipboard.
    QTextCursor c(doc->findBlockByNumber(0));
    c.movePosition(QTextCursor::EndOfBlock);
    c.insertBlock();
    edit->setTextCursor(c);

    QMimeData mime;
    mime.setText(cppSnippet);
    MimePasteAccessor::pasteMime(edit, &mime);
    QCoreApplication::processEvents();

    // Expect: block 0 ("Plain unlabelled code block."), blocks 1..6 (cppLines), block 7 ("After").
    QCOMPARE(doc->blockCount(), 8);
    for (int i = 0; i <= 6; ++i) {
      const QTextBlock b = doc->findBlockByNumber(i);
      QVERIFY2(VRichTextEditor::isCodeBlockFormat(b.blockFormat()),
               qPrintable(QStringLiteral("Block %1 lost code block format").arg(i)));
      QCOMPARE(VRichTextEditor::codeBlockLanguage(b.blockFormat()), QString());
      if (i > 0) {
        QCOMPARE(b.text(), cppLines[i - 1]);
        QCOMPARE(b.blockFormat().topMargin(), 0.0);
      } else {
        QVERIFY(b.blockFormat().topMargin() > 0.0);
      }
      if (i < 6) {
        QCOMPARE(b.blockFormat().bottomMargin(), 0.0);
      } else {
        QVERIFY(b.blockFormat().bottomMargin() > 0.0);
      }
    }
    QVERIFY(!VRichTextEditor::isCodeBlockFormat(doc->findBlockByNumber(7).blockFormat()));
    QCOMPARE(doc->findBlockByNumber(7).text(), QStringLiteral("After"));

    // Single undo reverts the paste; redo restores all code blocks and margins.
    edit->undo();
    QCoreApplication::processEvents();
    QCOMPARE(doc->blockCount(), 3);
    QVERIFY(VRichTextEditor::isCodeBlockFormat(doc->findBlockByNumber(0).blockFormat()));
    QVERIFY(VRichTextEditor::isCodeBlockFormat(doc->findBlockByNumber(1).blockFormat()));
    QVERIFY(doc->findBlockByNumber(1).blockFormat().bottomMargin() > 0.0);
    QCOMPARE(doc->findBlockByNumber(2).text(), QStringLiteral("After"));

    edit->redo();
    QCoreApplication::processEvents();
    QCOMPARE(doc->blockCount(), 8);
    for (int i = 0; i <= 6; ++i) {
      QVERIFY(VRichTextEditor::isCodeBlockFormat(doc->findBlockByNumber(i).blockFormat()));
    }
    QCOMPARE(doc->findBlockByNumber(1).blockFormat().topMargin(), 0.0);
    QVERIFY(doc->findBlockByNumber(6).blockFormat().bottomMargin() > 0.0);
  }

  // 2. Plain-text-only MIME paste into an empty code block at document position 0 (with CRLF +
  // U+2028).
  {
    VRichTextEditor editor;
    editor.toggleCodeBlock(QStringLiteral("cpp"));
    auto *doc = editor.document();
    auto *edit = editor.getTextEdit();
    QVERIFY(VRichTextEditor::isCodeBlockFormat(doc->findBlockByNumber(0).blockFormat()));
    QTextCursor c(doc);
    c.setPosition(0);
    edit->setTextCursor(c);

    QMimeData mime;
    mime.setText(QStringLiteral("int a = 1;\r\nint b = 2;") + QChar(QChar::LineSeparator) +
                 QStringLiteral("int c = 3;"));
    MimePasteAccessor::pasteMime(edit, &mime);
    QCoreApplication::processEvents();

    QCOMPARE(doc->blockCount(), 3);
    for (int i = 0; i < 3; ++i) {
      const QTextBlock b = doc->findBlockByNumber(i);
      QVERIFY(VRichTextEditor::isCodeBlockFormat(b.blockFormat()));
      QCOMPARE(VRichTextEditor::codeBlockLanguage(b.blockFormat()), QStringLiteral("cpp"));
    }
    QCOMPARE(doc->findBlockByNumber(0).text(), QStringLiteral("int a = 1;"));
    QCOMPARE(doc->findBlockByNumber(1).text(), QStringLiteral("int b = 2;"));
    QCOMPARE(doc->findBlockByNumber(2).text(), QStringLiteral("int c = 3;"));
    QVERIFY(doc->findBlockByNumber(0).blockFormat().topMargin() > 0.0);
    QCOMPARE(doc->findBlockByNumber(0).blockFormat().bottomMargin(), 0.0);
    QCOMPARE(doc->findBlockByNumber(1).blockFormat().topMargin(), 0.0);
    QCOMPARE(doc->findBlockByNumber(1).blockFormat().bottomMargin(), 0.0);
    QCOMPARE(doc->findBlockByNumber(2).blockFormat().topMargin(), 0.0);
    QVERIFY(doc->findBlockByNumber(2).blockFormat().bottomMargin() > 0.0);
  }

  // 3. HTML + plain text MIME paste into a labelled code block strips foreign HTML formatting
  //    and keeps all lines in the same code block group with syntax highlighting.
  {
    VRichTextEditor editor;
    editor.setHtml(QStringLiteral("<pre class=\"language-cpp\">// start</pre>"));
    auto *doc = editor.document();
    auto *edit = editor.getTextEdit();
    QTextCursor c(doc->findBlockByNumber(0));
    c.movePosition(QTextCursor::EndOfBlock);
    c.insertBlock();
    edit->setTextCursor(c);

    QMimeData mime;
    mime.setHtml(QStringLiteral("<p><b style=\"color:#ff0000\">#include &lt;iostream&gt;</b></p>"
                                "<p>int main() {</p><p>  return 0;</p><p>}</p>"));
    mime.setText(QStringLiteral("#include <iostream>\nint main() {\n  return 0;\n}"));
    MimePasteAccessor::pasteMime(edit, &mime);
    QCoreApplication::processEvents();

    QCOMPARE(doc->blockCount(), 5);
    for (int i = 0; i < 5; ++i) {
      const QTextBlock b = doc->findBlockByNumber(i);
      QVERIFY(VRichTextEditor::isCodeBlockFormat(b.blockFormat()));
      QCOMPARE(VRichTextEditor::codeBlockLanguage(b.blockFormat()), QStringLiteral("cpp"));
    }
    // Foreign bold/red formatting must NOT leak into the pasted code line.
    QTextCursor probe(doc->findBlockByNumber(1));
    probe.movePosition(QTextCursor::NextCharacter);
    QVERIFY(probe.charFormat().fontWeight() < QFont::Bold);
    QVERIFY(probe.charFormat().foreground().color() != QColor(0xff, 0x00, 0x00));
    // Syntax highlighting runs on pasted cpp lines.
    QVERIFY(!doc->findBlockByNumber(2).layout()->formats().isEmpty());
  }

  // 4. HTML-only MIME paste (and HTML with empty plain text) into a code block.
  {
    VRichTextEditor editor;
    editor.setHtml(QStringLiteral("<pre class=\"language-python\">x = 1</pre>"));
    auto *doc = editor.document();
    auto *edit = editor.getTextEdit();
    QTextCursor c(doc->findBlockByNumber(0));
    c.movePosition(QTextCursor::EndOfBlock);
    c.insertBlock();
    edit->setTextCursor(c);

    QMimeData mime;
    mime.setHtml(QStringLiteral("<p>y = 2</p><p>z = 3</p>"));
    MimePasteAccessor::pasteMime(edit, &mime);
    QCoreApplication::processEvents();

    QCOMPARE(doc->blockCount(), 3);
    for (int i = 0; i < 3; ++i) {
      const QTextBlock b = doc->findBlockByNumber(i);
      QVERIFY(VRichTextEditor::isCodeBlockFormat(b.blockFormat()));
      QCOMPARE(VRichTextEditor::codeBlockLanguage(b.blockFormat()), QStringLiteral("python"));
    }
    QCOMPARE(doc->findBlockByNumber(1).text(), QStringLiteral("y = 2"));
    QCOMPARE(doc->findBlockByNumber(2).text(), QStringLiteral("z = 3"));

    // HTML with empty plain text falls back to extracting text from HTML.
    QTextCursor c2(doc->findBlockByNumber(2));
    c2.movePosition(QTextCursor::EndOfBlock);
    c2.insertBlock();
    edit->setTextCursor(c2);
    QMimeData mimeEmptyText;
    mimeEmptyText.setText(QString());
    mimeEmptyText.setHtml(QStringLiteral("<div>w = 4</div><div>v = 5</div>"));
    MimePasteAccessor::pasteMime(edit, &mimeEmptyText);
    QCoreApplication::processEvents();

    QCOMPARE(doc->blockCount(), 5);
    QVERIFY(VRichTextEditor::isCodeBlockFormat(doc->findBlockByNumber(3).blockFormat()));
    QVERIFY(VRichTextEditor::isCodeBlockFormat(doc->findBlockByNumber(4).blockFormat()));
    QCOMPARE(doc->findBlockByNumber(3).text(), QStringLiteral("w = 4"));
    QCOMPARE(doc->findBlockByNumber(4).text(), QStringLiteral("v = 5"));
  }

  // 5. Replacing a multi-line selection within one code group preserves prefix/suffix & group.
  {
    VRichTextEditor editor;
    editor.setHtml(QStringLiteral("<pre class=\"language-cpp\">alpha OLD1\nOLD2 omega</pre>"));
    auto *doc = editor.document();
    auto *edit = editor.getTextEdit();

    QTextCursor sel(doc);
    sel.setPosition(6); // after "alpha "
    sel.setPosition(doc->findBlockByNumber(1).position() + 4, QTextCursor::KeepAnchor); // "OLD2"
    edit->setTextCursor(sel);

    QMimeData mime;
    mime.setText(QStringLiteral("NEW1\nMID\nNEW2"));
    MimePasteAccessor::pasteMime(edit, &mime);
    QCoreApplication::processEvents();

    QCOMPARE(doc->blockCount(), 3);
    QCOMPARE(doc->findBlockByNumber(0).text(), QStringLiteral("alpha NEW1"));
    QCOMPARE(doc->findBlockByNumber(1).text(), QStringLiteral("MID"));
    QCOMPARE(doc->findBlockByNumber(2).text(), QStringLiteral("NEW2 omega"));
    for (int i = 0; i < 3; ++i) {
      QVERIFY(VRichTextEditor::isCodeBlockFormat(doc->findBlockByNumber(i).blockFormat()));
      QCOMPARE(VRichTextEditor::codeBlockLanguage(doc->findBlockByNumber(i).blockFormat()),
               QStringLiteral("cpp"));
    }
  }

  // 6. Pasting HTML into a normal paragraph still preserves rich formatting (no regression).
  {
    VRichTextEditor editor;
    editor.setHtml(QStringLiteral("<p>hello </p>"));
    auto *doc = editor.document();
    auto *edit = editor.getTextEdit();
    QTextCursor c(doc->findBlockByNumber(0));
    c.movePosition(QTextCursor::EndOfBlock);
    edit->setTextCursor(c);

    QMimeData mime;
    mime.setHtml(QStringLiteral("<b>world</b>"));
    mime.setText(QStringLiteral("world"));
    MimePasteAccessor::pasteMime(edit, &mime);
    QCoreApplication::processEvents();

    QVERIFY(!VRichTextEditor::isCodeBlockFormat(doc->findBlockByNumber(0).blockFormat()));
    QTextCursor probe(doc);
    probe.setPosition(7);
    QVERIFY(probe.charFormat().fontWeight() >= QFont::Bold);
  }

  // 7. Mixed code-block + paragraph selection is NOT intercepted by the code-block paste path,
  //    and a host insertFromMimeDataRequested handler setting *p_handled = true prevents double
  //    insert.
  {
    VRichTextEditor editor;
    editor.setHtml(QStringLiteral("<pre class=\"language-cpp\">code</pre><p>para</p>"));
    auto *doc = editor.document();
    auto *edit = editor.getTextEdit();

    QTextCursor sel(doc);
    sel.setPosition(0);
    sel.setPosition(doc->findBlockByNumber(1).position() + 4, QTextCursor::KeepAnchor);
    edit->setTextCursor(sel);

    QMimeData mime;
    mime.setHtml(QStringLiteral("<p><b>replaced</b></p>"));
    mime.setText(QStringLiteral("replaced"));
    MimePasteAccessor::pasteMime(edit, &mime);
    QCoreApplication::processEvents();

    // Mixed selection went through native QTextEdit HTML paste, preserving bold.
    QTextCursor probe(doc);
    probe.setPosition(1);
    QVERIFY(probe.charFormat().fontWeight() >= QFont::Bold);
  }
  {
    VRichTextEditor editor;
    editor.setHtml(QStringLiteral("<pre>host</pre>"));
    auto *doc = editor.document();
    auto *edit = editor.getTextEdit();
    QTextCursor c(doc->findBlockByNumber(0));
    c.movePosition(QTextCursor::EndOfBlock);
    edit->setTextCursor(c);

    int hostCalls = 0;
    connect(&editor, &VRichTextEditor::insertFromMimeDataRequested, &editor,
            [&](const QMimeData *, bool *p_handled) {
              ++hostCalls;
              *p_handled = true;
            });

    QMimeData mime;
    mime.setText(QStringLiteral("\nextra"));
    MimePasteAccessor::pasteMime(edit, &mime);
    QCoreApplication::processEvents();

    QCOMPARE(hostCalls, 1);
    QCOMPARE(doc->blockCount(), 1);
    QCOMPARE(doc->findBlockByNumber(0).text(), QStringLiteral("host"));
  }

  // 8. Object-bearing rich MIME (e.g. mixed text + image HTML) is NOT stripped into U+FFFC;
  //    it falls through to native handling so the image survives insertion and HTML export.
  {
    VRichTextEditor editor;
    editor.setHtml(QStringLiteral("<pre>prefix </pre>"));
    auto *doc = editor.document();
    auto *edit = editor.getTextEdit();
    QTextCursor c(doc->findBlockByNumber(0));
    c.movePosition(QTextCursor::EndOfBlock);
    edit->setTextCursor(c);

    QMimeData mime;
    mime.setHtml(QStringLiteral("<p>see <img src=\"test.png\" /> end</p>"));
    mime.setText(QStringLiteral("see ") + QChar(QChar::ObjectReplacementCharacter) +
                 QStringLiteral(" end"));
    MimePasteAccessor::pasteMime(edit, &mime);
    QCoreApplication::processEvents();

    QVERIFY(editor.toHtml().contains(QStringLiteral("test.png")));
  }
}

void TestRichTextEditor::testCodeBlockDisallowsCustomStyling() {
  // 1. Converting styled text (underline, bold, italic, strike, color, bg, heading, image)
  //    into a code block strips custom inline styling & heading level while preserving images,
  //    and single undo restores the original styling.
  {
    VRichTextEditor editor;
    editor.setHtml(QStringLiteral(
        "<h2><u style=\"color:#cc0000;background-color:#ffff00;\"><b><i><s>styled</s></i></b></u>"
        "<img src=\"pic.png\" width=\"16\" height=\"16\"/>"
        "<span style=\"color:#00aa00;\">tail</span></h2>"));
    auto *doc = editor.document();
    auto *edit = editor.getTextEdit();
    QTextCursor c(doc->findBlockByNumber(0));
    edit->setTextCursor(c);
    QCOMPARE(doc->findBlockByNumber(0).blockFormat().headingLevel(), 2);

    editor.toggleCodeBlock(QStringLiteral("cpp"));
    QCoreApplication::processEvents();

    const QTextBlock b = doc->findBlockByNumber(0);
    QVERIFY(VRichTextEditor::isCodeBlockFormat(b.blockFormat()));
    QCOMPARE(b.blockFormat().headingLevel(), 0);
    QTextCursor probe(doc);
    probe.setPosition(2); // inside "styled"
    QVERIFY(!probe.charFormat().fontUnderline());
    QVERIFY(probe.charFormat().fontWeight() < QFont::Bold);
    QVERIFY(!probe.charFormat().fontItalic());
    QVERIFY(!probe.charFormat().fontStrikeOut());
    QVERIFY(!probe.charFormat().hasProperty(QTextFormat::ForegroundBrush));
    QVERIFY(!probe.charFormat().hasProperty(QTextFormat::BackgroundBrush));
    QVERIFY(probe.charFormat().fontFixedPitch());
    // Embedded image survives conversion.
    probe.setPosition(7);
    QCOMPARE(probe.charFormat().toImageFormat().name(), QStringLiteral("pic.png"));
    // Trailing styled text also stripped.
    probe.setPosition(9);
    QVERIFY(!probe.charFormat().hasProperty(QTextFormat::ForegroundBrush));

    // Single undo restores heading, underline, bold, color, and removes code block.
    edit->undo();
    QCoreApplication::processEvents();
    QVERIFY(!VRichTextEditor::isCodeBlockFormat(doc->findBlockByNumber(0).blockFormat()));
    QCOMPARE(doc->findBlockByNumber(0).blockFormat().headingLevel(), 2);
    probe.setPosition(2);
    QVERIFY(probe.charFormat().fontUnderline());
    QVERIFY(probe.charFormat().fontWeight() >= QFont::Bold);
    QCOMPARE(probe.charFormat().foreground().color(), QColor(0xcc, 0x00, 0x00));
  }

  // 2. Converting an empty styled paragraph to a code block clears the typing char format.
  {
    VRichTextEditor editor;
    auto *edit = editor.getTextEdit();
    editor.toggleUnderline();
    editor.setTextColor(QColor(0xff, 0x00, 0x00));
    editor.toggleCodeBlock();
    QTest::keyClicks(edit, QStringLiteral("code"));
    QTextCursor probe(editor.document());
    probe.setPosition(2);
    QVERIFY(!probe.charFormat().fontUnderline());
    QVERIFY(probe.charFormat().foreground().color() != QColor(0xff, 0x00, 0x00));
  }

  // 3. Inline formatting & heading operations inside a code block are no-ops (selection, caret,
  //    and undo stack remain unchanged).
  {
    VRichTextEditor editor;
    editor.setHtml(QStringLiteral("<pre class=\"language-cpp\">int x = 1;</pre>"));
    auto *doc = editor.document();
    auto *edit = editor.getTextEdit();
    const QString htmlBefore = editor.toHtml();
    const int undoBefore = doc->availableUndoSteps();

    // Selection inside code block.
    QTextCursor sel(doc);
    sel.setPosition(0);
    sel.setPosition(5, QTextCursor::KeepAnchor);
    edit->setTextCursor(sel);

    editor.toggleBold();
    editor.toggleItalic();
    editor.toggleUnderline();
    editor.toggleStrikethrough();
    editor.toggleInlineCode();
    editor.setTextColor(QColor(0xff, 0x00, 0x00));
    editor.setTextColor(QColor());
    editor.setBackgroundColor(QColor(0xff, 0xff, 0x00));
    editor.setBackgroundColor(QColor());
    editor.setFontFamily(QStringLiteral("Georgia"));
    editor.setFontPointSize(24.0);
    QTextCharFormat customDelta;
    customDelta.setFontUnderline(true);
    customDelta.setFontPointSize(20.0);
    editor.mergeCharFormat(customDelta);
    editor.setHeadingLevel(2);
    editor.setHeadingLevel(0);

    QCOMPARE(edit->textCursor().selectionStart(), 0);
    QCOMPARE(edit->textCursor().selectionEnd(), 5);
    QCOMPARE(doc->availableUndoSteps(), undoBefore);
    QCOMPARE(editor.toHtml(), htmlBefore);

    // Caret-only inside code block: typing after calling inline ops must stay unstyled.
    QTextCursor caret(doc);
    caret.setPosition(3);
    edit->setTextCursor(caret);
    editor.toggleBold();
    editor.toggleUnderline();
    editor.setTextColor(QColor(0x00, 0xaa, 0x00));
    editor.setBackgroundColor(QColor(0xff, 0xff, 0x00));
    editor.setHeadingLevel(1);
    QTest::keyClicks(edit, QStringLiteral("Z"));
    QTextCursor probe(doc);
    probe.setPosition(4);
    QVERIFY(probe.charFormat().fontWeight() < QFont::Bold);
    QVERIFY(!probe.charFormat().fontUnderline());
    QVERIFY(probe.charFormat().foreground().color() != QColor(0x00, 0xaa, 0x00));
    QVERIFY(probe.charFormat().background().color() != QColor(0xff, 0xff, 0x00));
    QCOMPARE(doc->findBlockByNumber(0).blockFormat().headingLevel(), 0);
  }

  // 4. Mixed selection spanning normal paragraph + code block (both drag directions):
  //    styles only the normal paragraph and leaves the code block untouched.
  {
    VRichTextEditor editor;
    editor.setHtml(QStringLiteral("<p>normal</p><pre class=\"language-cpp\">code</pre>"));
    auto *doc = editor.document();
    auto *edit = editor.getTextEdit();

    // Forward drag: normal -> code (active cursor endpoint is inside code block).
    QTextCursor fwd(doc);
    fwd.setPosition(0);
    fwd.setPosition(doc->findBlockByNumber(1).position() + 4, QTextCursor::KeepAnchor);
    edit->setTextCursor(fwd);
    editor.toggleBold();
    editor.setTextColor(QColor(0xcc, 0x00, 0x00));
    edit->setTextCursor(fwd);
    editor.setHeadingLevel(2);

    QTextCursor pNorm(doc);
    pNorm.setPosition(2);
    QVERIFY(pNorm.charFormat().fontWeight() >= QFont::Bold);
    QCOMPARE(pNorm.charFormat().foreground().color(), QColor(0xcc, 0x00, 0x00));
    QCOMPARE(doc->findBlockByNumber(0).blockFormat().headingLevel(), 2);

    QTextCursor pCode(doc);
    pCode.setPosition(doc->findBlockByNumber(1).position() + 2);
    QVERIFY(pCode.charFormat().fontWeight() < QFont::Bold);
    QVERIFY(pCode.charFormat().foreground().color() != QColor(0xcc, 0x00, 0x00));
    QCOMPARE(doc->findBlockByNumber(1).blockFormat().headingLevel(), 0);

    // Forward drag again toggles bold OFF on normal (derived from normal text, not code block).
    edit->setTextCursor(fwd);
    editor.toggleBold();
    pNorm.setPosition(2);
    QVERIFY(pNorm.charFormat().fontWeight() < QFont::Bold);

    // Reverse drag: code -> normal (active cursor endpoint is in normal paragraph).
    QTextCursor rev(doc);
    rev.setPosition(doc->findBlockByNumber(1).position() + 4);
    rev.setPosition(0, QTextCursor::KeepAnchor);
    edit->setTextCursor(rev);
    editor.toggleUnderline();
    pNorm.setPosition(2);
    QVERIFY(pNorm.charFormat().fontUnderline());
    pCode.setPosition(doc->findBlockByNumber(1).position() + 2);
    QVERIFY(!pCode.charFormat().fontUnderline());
  }

  // 5. Rectangular table column selection skips intervening cell AND skips code-block cell.
  {
    VRichTextEditor editor;
    editor.setHtml(QStringLiteral("<table>"
                                  "<tr><td><p>cellA</p></td><td><p>skipB</p></td></tr>"
                                  "<tr><td><pre>codeC</pre></td><td><p>skipD</p></td></tr>"
                                  "</table>"));
    auto *doc = editor.document();
    auto *edit = editor.getTextEdit();

    QTextCursor sel = doc->find(QStringLiteral("cellA"));
    sel.setPosition(doc->find(QStringLiteral("codeC")).position(), QTextCursor::KeepAnchor);
    QVERIFY(sel.hasComplexSelection());
    edit->setTextCursor(sel);
    editor.toggleUnderline();

    QVERIFY(doc->find(QStringLiteral("cellA")).charFormat().fontUnderline());
    QVERIFY(!doc->find(QStringLiteral("skipB")).charFormat().fontUnderline());
    QVERIFY(!doc->find(QStringLiteral("codeC")).charFormat().fontUnderline());
    QVERIFY(!doc->find(QStringLiteral("skipD")).charFormat().fontUnderline());
  }

  // 6. Converting a merged, formatted table cell to a code block preserves row/col spans
  //    and cell formatting, and Undo cleanly restores the cell.
  {
    VRichTextEditor editor;
    editor.setHtml(
        QStringLiteral("<table border=\"1\">"
                       "<tr><td colspan=\"2\" style=\"background-color:#ffeecc;padding:6px;\">"
                       "<u><b>merged</b></u></td></tr>"
                       "<tr><td>left</td><td>right</td></tr>"
                       "</table>"));
    auto *doc = editor.document();
    auto *edit = editor.getTextEdit();
    QTextCursor c = doc->find(QStringLiteral("merged"));
    QVERIFY(!c.isNull());
    edit->setTextCursor(c);
    QTextTable *table = c.currentTable();
    QVERIFY(table != nullptr);
    QCOMPARE(table->cellAt(0, 0).columnSpan(), 2);

    editor.toggleCodeBlock(QStringLiteral("cpp"));
    QCOMPARE(table->cellAt(0, 0).columnSpan(), 2);
    QCOMPARE(table->cellAt(0, 0).format().background().color(), QColor(0xff, 0xee, 0xcc));
    QTextCursor probe = doc->find(QStringLiteral("merged"));
    QVERIFY(VRichTextEditor::isCodeBlockFormat(probe.block().blockFormat()));
    QVERIFY(!probe.charFormat().fontUnderline());
    QVERIFY(probe.charFormat().fontWeight() < QFont::Bold);

    edit->undo();
    QCOMPARE(table->cellAt(0, 0).columnSpan(), 2);
    QCOMPARE(table->cellAt(0, 0).format().background().color(), QColor(0xff, 0xee, 0xcc));
    probe = doc->find(QStringLiteral("merged"));
    QVERIFY(!VRichTextEditor::isCodeBlockFormat(probe.block().blockFormat()));
    QVERIFY(probe.charFormat().fontUnderline());
  }

  // 7. Toggle code block ON then immediately OFF without moving caret clears code font
  //    for subsequent typing (including on an empty paragraph with a custom code font).
  {
    const auto customTheme = Theme::createThemeFromContent(QStringLiteral(R"({
      "metadata": {"type": "vtextedit", "name": "CodeFontTheme"},
      "editor-styles": {"Text": {}},
      "richtext-styles": {"CodeBlock": {"font-family": "Courier New", "text-color": "#115599"}}
    })"));
    QVERIFY(customTheme);
    auto cfg = QSharedPointer<RichTextEditorConfig>::create();
    cfg->m_theme = customTheme;
    VRichTextEditor editor(cfg);
    auto *edit = editor.getTextEdit();

    editor.toggleCodeBlock();
    editor.toggleCodeBlock();
    QTest::keyClicks(edit, QStringLiteral("plain"));
    QTextCursor probe(editor.document());
    probe.setPosition(2);
    QVERIFY(!probe.charFormat().fontFixedPitch());
    QVERIFY(probe.charFormat().foreground().color() != QColor(0x11, 0x55, 0x99));
  }

  // 8. Reverse mixed selection starting after a bold unselected prefix derives bold toggle
  //    state from the selected normal text (not the unselected bold prefix).
  {
    VRichTextEditor editor;
    editor.setHtml(QStringLiteral("<p><b>BOLD</b>plain</p><pre>code</pre>"));
    auto *doc = editor.document();
    auto *edit = editor.getTextEdit();

    // Reverse drag from end of "code" back to position 4 (start of "plain", right after "BOLD").
    QTextCursor rev(doc);
    rev.setPosition(doc->findBlockByNumber(1).position() + 4);
    rev.setPosition(4, QTextCursor::KeepAnchor);
    edit->setTextCursor(rev);
    editor.toggleBold();

    // "plain" was unbold, so toggleBold() must make it bold (not unbold because of "BOLD").
    QTextCursor probe(doc);
    probe.setPosition(6); // inside "plain"
    QVERIFY(probe.charFormat().fontWeight() >= QFont::Bold);
    probe.setPosition(doc->findBlockByNumber(1).position() + 2);
    QVERIFY(probe.charFormat().fontWeight() < QFont::Bold);
  }

  // 9. Removing inline code over a mixed selection (inline code + custom-font text + code block)
  //    preserves the ordinary text's custom font and leaves the code block untouched.
  {
    VRichTextEditor editor;
    editor.setHtml(
        QStringLiteral("<p><code>ic</code><span style=\"font-family:Georgia;\">plain</span></p>"
                       "<pre class=\"language-cpp\">code</pre>"));
    auto *doc = editor.document();
    auto *edit = editor.getTextEdit();

    QTextCursor sel(doc);
    sel.setPosition(0);
    sel.setPosition(doc->findBlockByNumber(1).position() + 4, QTextCursor::KeepAnchor);
    edit->setTextCursor(sel);
    editor.toggleInlineCode();

    QTextCursor pIc(doc);
    pIc.setPosition(1);
    QVERIFY(!VRichTextEditor::isInlineCodeFormat(pIc.charFormat()));
    QTextCursor pPlain(doc);
    pPlain.setPosition(4);
    QCOMPARE(pPlain.charFormat().fontFamilies().toStringList().first(), QStringLiteral("Georgia"));
    QVERIFY(VRichTextEditor::isCodeBlockFormat(doc->findBlockByNumber(1).blockFormat()));
  }
}

void TestRichTextEditor::testPastedTableAndHtmlZoom() {
  // Snapshot and restore all system clipboard MIME formats so the test leaves no side effects.
  QClipboard *clip = QApplication::clipboard();
  QVector<QPair<QString, QByteArray>> savedMimeFormats;
  if (const QMimeData *existing = clip->mimeData()) {
    const QStringList fmts = existing->formats();
    savedMimeFormats.reserve(fmts.size());
    for (const QString &fmt : fmts) {
      savedMimeFormats.append({fmt, existing->data(fmt)});
    }
  }
  auto restoreClipboard = qScopeGuard([&]() {
    if (savedMimeFormats.isEmpty()) {
      clip->clear();
      return;
    }
    auto *restored = new QMimeData();
    for (const auto &entry : savedMimeFormats) {
      restored->setData(entry.first, entry.second);
    }
    clip->setMimeData(restored);
  });
  Q_UNUSED(restoreClipboard);

  // 1. Pasting a Markdown read mode table (with computed font-size: 16px on <table>)
  //    alongside an explicitly sized external span (<span style="font-size:18pt">):
  //    the pasted table must zoom with ordinary text while the 18pt span stays pinned.
  {
    VRichTextEditor editor;
    editor.resize(700, 500);
    editor.show();
    QVERIFY(QTest::qWaitForWindowExposed(&editor));

    editor.setHtml(QStringLiteral("<p>Ordinary</p>"));
    auto *edit = editor.getTextEdit();
    edit->moveCursor(QTextCursor::End);
    edit->textCursor().insertBlock();

    const QString markdownTableHtml = QStringLiteral(
        "<html><body><!--StartFragment-->"
        "<table class=\"source-line\" data-source-line=\"122\" style=\"margin: 1rem 0px; "
        "border-collapse: collapse; color: rgb(30, 36, 51); "
        "font-family: &quot;Segoe UI&quot;, sans-serif; font-size: 16px; "
        "font-style: normal; font-weight: 400; background-color: rgb(255, 255, 255);\">"
        "<thead><tr>"
        "<th style=\"font-weight: 600; background-color: rgb(238, 242, 255); "
        "border: 1px solid rgb(213, 220, 233); padding: 8px 14px;\">Option</th>"
        "<th style=\"font-weight: 600; background-color: rgb(238, 242, 255); "
        "border: 1px solid rgb(213, 220, 233); padding: 8px 14px;\">Description</th>"
        "</tr></thead>"
        "<tbody><tr>"
        "<td style=\"border: 1px solid rgb(213, 220, 233); padding: 8px 14px;\">data</td>"
        "<td style=\"border: 1px solid rgb(213, 220, 233); padding: 8px 14px;\">"
        "path to data files <em>case</em></td>"
        "</tr></tbody></table>"
        "<p><span style=\"font-size:18pt;\">Pinned</span></p>"
        "<!--EndFragment--></body></html>");

    auto *mime = new QMimeData();
    mime->setHtml(markdownTableHtml);
    mime->setText(QStringLiteral("Option\tDescription\ndata\tpath to data files case\nPinned"));
    clip->setMimeData(mime);
    edit->paste();
    QCoreApplication::processEvents();

    auto *doc = editor.document();
    QTextTable *table = nullptr;
    for (QTextFrame *frame : doc->rootFrame()->childFrames()) {
      if ((table = qobject_cast<QTextTable *>(frame)) != nullptr) {
        break;
      }
    }
    QVERIFY(table != nullptr);
    QCOMPARE(table->rows(), 2);
    QCOMPARE(table->columns(), 2);

    auto verifyTableHasNoFixedSize = [](QTextTable *p_table) {
      for (int r = 0; r < p_table->rows(); ++r) {
        for (int c = 0; c < p_table->columns(); ++c) {
          const QTextTableCell cell = p_table->cellAt(r, c);
          for (auto it = cell.begin(); !it.atEnd(); ++it) {
            const QTextBlock blk = it.currentBlock();
            QVERIFY(!blk.charFormat().hasProperty(QTextFormat::FontPixelSize));
            QVERIFY(!blk.charFormat().hasProperty(QTextFormat::FontPointSize));
            for (auto fit = blk.begin(); !fit.atEnd(); ++fit) {
              const QTextCharFormat cf = fit.fragment().charFormat();
              QVERIFY(!cf.hasProperty(QTextFormat::FontPixelSize));
              QVERIFY(!cf.hasProperty(QTextFormat::FontPointSize));
            }
          }
        }
      }
    };
    verifyTableHasNoFixedSize(table);

    const QTextCursor pinnedCur = doc->find(QStringLiteral("Pinned"));
    QVERIFY(!pinnedCur.isNull());
    QVERIFY(pinnedCur.charFormat().hasProperty(QTextFormat::FontPointSize));
    QCOMPARE(pinnedCur.charFormat().fontPointSize(), 18.0);

    // Verify actual layout height of the pasted table changes with zoom(+4) and zoom(-2).
    const qreal baseTableHeight = doc->documentLayout()->frameBoundingRect(table).height();
    editor.zoom(4);
    QCoreApplication::processEvents();
    const qreal zoomedInHeight = doc->documentLayout()->frameBoundingRect(table).height();
    QVERIFY(zoomedInHeight > baseTableHeight);

    editor.zoom(-2);
    QCoreApplication::processEvents();
    const qreal zoomedOutHeight = doc->documentLayout()->frameBoundingRect(table).height();
    QVERIFY(zoomedOutHeight < baseTableHeight);

    // Pinned 18pt span stays at 18pt across zoom and round-trip.
    const QString exported = editor.toHtml();
    VRichTextEditor reloaded;
    reloaded.resize(700, 500);
    reloaded.show();
    QVERIFY(QTest::qWaitForWindowExposed(&reloaded));
    reloaded.setHtml(exported);
    QCoreApplication::processEvents();

    QTextTable *reloadedTable = nullptr;
    for (QTextFrame *frame : reloaded.document()->rootFrame()->childFrames()) {
      if ((reloadedTable = qobject_cast<QTextTable *>(frame)) != nullptr) {
        break;
      }
    }
    QVERIFY(reloadedTable != nullptr);
    verifyTableHasNoFixedSize(reloadedTable);

    const qreal reloadedBaseHeight =
        reloaded.document()->documentLayout()->frameBoundingRect(reloadedTable).height();
    reloaded.zoom(5);
    QCoreApplication::processEvents();
    QVERIFY(reloaded.document()->documentLayout()->frameBoundingRect(reloadedTable).height() >
            reloadedBaseHeight);

    const QTextCursor reloadedPinned = reloaded.document()->find(QStringLiteral("Pinned"));
    QVERIFY(!reloadedPinned.isNull());
    QVERIFY(reloadedPinned.charFormat().hasProperty(QTextFormat::FontPointSize));
    QCOMPARE(reloadedPinned.charFormat().fontPointSize(), 18.0);
  }

  // 2. External HTML with <style> pixel font-size rule and <h2 style="font-size: 24px;">:
  //    pixel sizes are stripped so both table cell and heading zoom, and heading keeps level 2.
  {
    VRichTextEditor editor;
    auto *edit = editor.getTextEdit();
    auto *mime = new QMimeData();
    mime->setHtml(QStringLiteral("<html><head><style>td { font-size: 15px !important; } "
                                 "span.keep { font-size: 14pt; }</style></head>"
                                 "<body><h2 style=\"font-size: 24px;\">Title</h2>"
                                 "<table><tr><td style=font-size:16px colspan=2>Merged</td></tr>"
                                 "<tr><td>Cell</td><td>Right</td></tr></table>"
                                 "<p><span class=\"keep\">Kept</span></p></body></html>"));
    clip->setMimeData(mime);
    edit->paste();

    auto *doc = editor.document();
    const QTextCursor h2Cur = doc->find(QStringLiteral("Title"));
    QVERIFY(!h2Cur.isNull());
    QCOMPARE(h2Cur.blockFormat().headingLevel(), 2);
    QVERIFY(!h2Cur.charFormat().hasProperty(QTextFormat::FontPixelSize));
    QVERIFY(h2Cur.charFormat().intProperty(QTextFormat::FontSizeAdjustment) > 0);

    const QTextCursor mergedCur = doc->find(QStringLiteral("Merged"));
    QVERIFY(!mergedCur.isNull());
    QVERIFY(mergedCur.currentTable() != nullptr);
    QCOMPARE(mergedCur.currentTable()->cellAt(mergedCur).columnSpan(), 2);
    QVERIFY(!mergedCur.charFormat().hasProperty(QTextFormat::FontPixelSize));
    QVERIFY(!mergedCur.charFormat().hasProperty(QTextFormat::FontPointSize));

    const QTextCursor cellCur = doc->find(QStringLiteral("Cell"));
    QVERIFY(!cellCur.isNull());
    QVERIFY(!cellCur.charFormat().hasProperty(QTextFormat::FontPixelSize));
    QVERIFY(!cellCur.charFormat().hasProperty(QTextFormat::FontPointSize));

    const QTextCursor keptCur = doc->find(QStringLiteral("Kept"));
    QVERIFY(!keptCur.isNull());
    QCOMPARE(keptCur.charFormat().fontPointSize(), 14.0);
  }

  // 3. Internal qrichtext copy from a zoomed VRichTextEditor pasted into another editor:
  //    ordinary text inherits target zoom, while explicitly authored 18pt text stays pinned.
  {
    VRichTextEditor src;
    src.setHtml(QStringLiteral("<p>ordinary explicit</p>"));
    src.zoom(4);
    QTextCursor c(src.document());
    c.setPosition(9);
    c.setPosition(17, QTextCursor::KeepAnchor);
    src.getTextEdit()->setTextCursor(c);
    src.setFontPointSize(18.0);
    src.getTextEdit()->selectAll();
    src.getTextEdit()->copy();

    VRichTextEditor dst;
    dst.getTextEdit()->paste();

    const QTextCursor ordCur = dst.document()->find(QStringLiteral("ordinary"));
    QVERIFY(!ordCur.isNull());
    QVERIFY(!ordCur.charFormat().hasProperty(QTextFormat::FontPointSize));
    QVERIFY(!ordCur.charFormat().hasProperty(QTextFormat::FontPixelSize));

    const QTextCursor expCur = dst.document()->find(QStringLiteral("explicit"));
    QVERIFY(!expCur.isNull());
    QVERIFY(expCur.charFormat().hasProperty(QTextFormat::FontPointSize));
    QCOMPARE(expCur.charFormat().fontPointSize(), 18.0);
  }

  // 4. Host-handled guard: when a host slot claims insertFromMimeDataRequested,
  //    VRichTextEditor must not perform a duplicate insertion.
  {
    VRichTextEditor editor;
    int hostCalls = 0;
    QObject::connect(&editor, &VRichTextEditor::insertFromMimeDataRequested, &editor,
                     [&](const QMimeData *p_source, bool *p_handled) {
                       Q_UNUSED(p_source);
                       ++hostCalls;
                       *p_handled = true;
                     });
    auto *mime = new QMimeData();
    mime->setHtml(QStringLiteral("<table style=\"font-size: 16px;\"><tr><td>X</td></tr></table>"));
    clip->setMimeData(mime);
    editor.getTextEdit()->paste();
    QCOMPARE(hostCalls, 1);
    QVERIFY(editor.document()->toPlainText().isEmpty());
  }
}

void TestRichTextEditor::testFormatStateSelectionDirection() {
  VRichTextEditor editor;
  editor.setHtml(QStringLiteral("<p>aa<b>bbbb</b>cc</p>"));
  auto *edit = editor.getTextEdit();
  auto *doc = editor.document();

  auto setCaret = [&](int p_pos) {
    QTextCursor c(doc);
    c.setPosition(p_pos);
    edit->setTextCursor(c);
  };
  auto selectRange = [&](int p_anchor, int p_pos) {
    QTextCursor c(doc);
    c.setPosition(p_anchor);
    c.setPosition(p_pos, QTextCursor::KeepAnchor);
    edit->setTextCursor(c);
  };

  // Caret at left of first 'b' (pos 2): inherits preceding 'a' (normal weight).
  setCaret(2);
  QCoreApplication::processEvents();
  QVERIFY(!editor.formatState().m_bold);

  // Forward selection of "bbbb" (2 -> 6): bold.
  selectRange(2, 6);
  QCoreApplication::processEvents();
  QVERIFY(editor.formatState().m_bold);

  // Return caret to pos 2 and settle deferred notifications before testing backward selection.
  setCaret(2);
  QCoreApplication::processEvents();
  QVERIFY(!editor.formatState().m_bold);

  // Backward selection of "bbbb" (6 -> 2): must also report bold and emit formatStateChanged.
  QSignalSpy stateSpy(&editor, &VRichTextEditor::formatStateChanged);
  selectRange(6, 2);
  QCoreApplication::processEvents();
  QVERIFY(editor.formatState().m_bold);
  QCOMPARE(stateSpy.count(), 1);

  // Backward selection of trailing normal text "cc" (8 -> 6): must report normal weight,
  // not the preceding bold 'b'.
  selectRange(8, 6);
  QCoreApplication::processEvents();
  QVERIFY(!editor.formatState().m_bold);

  // Mixed selection "abbbb" (1 -> 6 forward and 6 -> 1 backward): reports first selected char
  // ('a').
  selectRange(1, 6);
  QVERIFY(!editor.formatState().m_bold);
  selectRange(6, 1);
  QVERIFY(!editor.formatState().m_bold);

  // Mixed selection "bbbbcc" (2 -> 8 forward and 8 -> 2 backward): reports first selected char
  // ('b').
  selectRange(2, 8);
  QVERIFY(editor.formatState().m_bold);
  selectRange(8, 2);
  QVERIFY(editor.formatState().m_bold);

  // Code-block fallback: charFormat properties still resolve when selection is inside a code block.
  editor.setHtml(QStringLiteral("<pre><code>code</code></pre>"));
  selectRange(4, 0);
  const auto codeState = editor.formatState();
  QVERIFY(codeState.m_inCodeBlock);
  QVERIFY(!codeState.m_bold);
  QVERIFY(!codeState.m_fontFamily.isEmpty());
  QVERIFY(codeState.m_fontPointSize > 0.0);
}

void TestRichTextEditor::testDeleteToLineStartRetainsFormat() {
  // 1. Backspace char-by-char (merged undo commands) on formatted line retains format.
  {
    VRichTextEditor editor;
    auto *edit = editor.getTextEdit();
    auto *doc = editor.document();
    editor.setHtml(QStringLiteral(
        "<p><b><i><span style=\"color:#ff0000; font-size:18pt\">hello</span></i></b></p>"));
    edit->moveCursor(QTextCursor::End);
    for (int i = 0; i < 5; ++i) {
      QTest::keyClick(edit, Qt::Key_Backspace);
    }
    QCOMPARE(doc->toPlainText(), QString());
    QVERIFY(editor.formatState().m_bold);
    QVERIFY(editor.formatState().m_italic);
    QCOMPARE(editor.formatState().m_textColor, QColor(0xff, 0x00, 0x00));
    QCOMPARE(editor.formatState().m_fontPointSize, 18.0);

    QTest::keyClicks(edit, QStringLiteral("world"));
    QCOMPARE(doc->toPlainText(), QStringLiteral("world"));
    QTextCursor probe(doc);
    probe.setPosition(1);
    QVERIFY(probe.charFormat().fontWeight() >= QFont::Bold);
    QVERIFY(probe.charFormat().fontItalic());
    QCOMPARE(probe.charFormat().foreground().color(), QColor(0xff, 0x00, 0x00));
    QCOMPARE(probe.charFormat().fontPointSize(), 18.0);

    // Undo typing, then undo deletion, then redo deletion -> history replay must stay clean.
    edit->undo();
    QCOMPARE(doc->toPlainText(), QString());
    edit->undo();
    QCOMPARE(doc->toPlainText(), QStringLiteral("hello"));
    edit->redo();
    QCOMPARE(doc->toPlainText(), QString());
    // New deletion after undo (undo back to "hello", then backspace to empty).
    edit->undo();
    QCOMPARE(doc->toPlainText(), QStringLiteral("hello"));
    edit->moveCursor(QTextCursor::End);
    for (int i = 0; i < 5; ++i) {
      QTest::keyClick(edit, Qt::Key_Backspace);
    }
    QTest::keyClicks(edit, QStringLiteral("again"));
    QCOMPARE(doc->toPlainText(), QStringLiteral("again"));
    probe.setPosition(1);
    QVERIFY(probe.charFormat().fontWeight() >= QFont::Bold);
  }

  // 2. Backspace first char of non-empty mixed-format line: deleted first run's format wins.
  {
    VRichTextEditor editor;
    auto *edit = editor.getTextEdit();
    auto *doc = editor.document();
    editor.setHtml(QStringLiteral("<p><b>a</b><i>b</i></p>"));
    QTextCursor c(doc);
    c.setPosition(1);
    edit->setTextCursor(c);
    QTest::keyClick(edit, Qt::Key_Backspace);
    QCOMPARE(doc->toPlainText(), QStringLiteral("b"));
    QVERIFY(editor.formatState().m_bold);
    QVERIFY(!editor.formatState().m_italic);
    QTest::keyClicks(edit, QStringLiteral("X"));
    QCOMPARE(doc->toPlainText(), QStringLiteral("Xb"));
    QTextCursor probe(doc);
    probe.setPosition(1);
    QVERIFY(probe.charFormat().fontWeight() >= QFont::Bold);
    QVERIFY(!probe.charFormat().fontItalic());
  }

  // 3. Selection delete (Backspace, Delete, Cut) forward and backward from line start.
  for (int op = 0; op < 3; ++op) {
    for (bool backward : {false, true}) {
      VRichTextEditor editor;
      auto *edit = editor.getTextEdit();
      auto *doc = editor.document();
      editor.setHtml(QStringLiteral("<p><b>foo</b> <i>bar</i></p>"));
      QTextCursor sel(doc);
      sel.setPosition(backward ? 7 : 0);
      sel.setPosition(backward ? 0 : 7, QTextCursor::KeepAnchor);
      edit->setTextCursor(sel);
      if (op == 0) {
        QTest::keyClick(edit, Qt::Key_Backspace);
      } else if (op == 1) {
        QTest::keyClick(edit, Qt::Key_Delete);
      } else {
        edit->cut();
      }
      QCOMPARE(doc->toPlainText(), QString());
      QVERIFY(editor.formatState().m_bold);
      QTest::keyClicks(edit, QStringLiteral("new"));
      QTextCursor probe(doc);
      probe.setPosition(1);
      QVERIFY(probe.charFormat().fontWeight() >= QFont::Bold);
    }
  }

  // 4. Forward Delete and Ctrl+Backspace / Ctrl+Delete at line start.
  {
    VRichTextEditor editor;
    auto *edit = editor.getTextEdit();
    auto *doc = editor.document();
    editor.setHtml(QStringLiteral("<p><b>a</b></p>"));
    edit->moveCursor(QTextCursor::Start);
    QTest::keyClick(edit, Qt::Key_Delete);
    QCOMPARE(doc->toPlainText(), QString());
    QTest::keyClicks(edit, QStringLiteral("b"));
    QTextCursor probe(doc);
    probe.setPosition(1);
    QVERIFY(probe.charFormat().fontWeight() >= QFont::Bold);

    editor.setHtml(QStringLiteral("<p><i>word</i></p>"));
    edit->moveCursor(QTextCursor::End);
    QTest::keyClick(edit, Qt::Key_Backspace, Qt::ControlModifier);
    QCOMPARE(doc->toPlainText(), QString());
    QTest::keyClicks(edit, QStringLiteral("next"));
    probe.setPosition(1);
    QVERIFY(probe.charFormat().fontItalic());

    editor.setHtml(QStringLiteral("<p><u>word</u></p>"));
    edit->moveCursor(QTextCursor::Start);
    QTest::keyClick(edit, Qt::Key_Delete, Qt::ControlModifier);
    QCOMPARE(doc->toPlainText(), QString());
    QTest::keyClicks(edit, QStringLiteral("next"));
    probe.setPosition(1);
    QVERIFY(probe.charFormat().fontUnderline());
  }

  // 5. Lists, table cells, headings, and inline code.
  {
    VRichTextEditor editor;
    auto *edit = editor.getTextEdit();
    auto *doc = editor.document();

    editor.setHtml(QStringLiteral("<ul><li><b>item</b></li></ul>"));
    edit->moveCursor(QTextCursor::End);
    for (int i = 0; i < 4; ++i) {
      QTest::keyClick(edit, Qt::Key_Backspace);
    }
    QTest::keyClicks(edit, QStringLiteral("ok"));
    QTextCursor probe(doc);
    probe.setPosition(1);
    QVERIFY(probe.charFormat().fontWeight() >= QFont::Bold);

    editor.setHtml(QStringLiteral("<table><tr><td><b>cell</b></td></tr></table>"));
    QTextCursor cellCur = doc->firstBlock().next().isValid() ? QTextCursor(doc->firstBlock().next())
                                                             : QTextCursor(doc);
    QTextTable *table = nullptr;
    for (QTextBlock b = doc->firstBlock(); b.isValid(); b = b.next()) {
      QTextCursor bc(b);
      if (bc.currentTable()) {
        table = bc.currentTable();
        cellCur = table->cellAt(0, 0).lastCursorPosition();
        break;
      }
    }
    QVERIFY(table != nullptr);
    edit->setTextCursor(cellCur);
    for (int i = 0; i < 4; ++i) {
      QTest::keyClick(edit, Qt::Key_Backspace);
    }
    QTest::keyClicks(edit, QStringLiteral("val"));
    QTextCursor cellProbe = table->cellAt(0, 0).firstCursorPosition();
    cellProbe.movePosition(QTextCursor::NextCharacter);
    QVERIFY(cellProbe.charFormat().fontWeight() >= QFont::Bold);

    editor.setHtml(QStringLiteral("<h1><i>Title</i></h1>"));
    edit->moveCursor(QTextCursor::End);
    for (int i = 0; i < 5; ++i) {
      QTest::keyClick(edit, Qt::Key_Backspace);
    }
    QCOMPARE(editor.formatState().m_headingLevel, 1);
    QVERIFY(editor.formatState().m_bold);
    QVERIFY(editor.formatState().m_italic);
    QTest::keyClicks(edit, QStringLiteral("New"));
    probe.setPosition(1);
    QCOMPARE(doc->firstBlock().blockFormat().headingLevel(), 1);
    QVERIFY(probe.charFormat().fontWeight() >= QFont::Bold);
    QVERIFY(probe.charFormat().fontItalic());

    editor.setHtml(QStringLiteral("<p><code>code</code></p>"));
    edit->moveCursor(QTextCursor::End);
    for (int i = 0; i < 4; ++i) {
      QTest::keyClick(edit, Qt::Key_Backspace);
    }
    QVERIFY(editor.formatState().m_inlineCode);
    QTest::keyClicks(edit, QStringLiteral("fn"));
    probe.setPosition(1);
    QVERIFY(VRichTextEditor::isInlineCodeFormat(probe.charFormat()));
  }

  // 6. Auto-bracket removal at line start preserves format.
  {
    VRichTextEditor editor;
    auto *edit = editor.getTextEdit();
    auto *doc = editor.document();
    edit->setAutoBracketsEnabled(true);
    editor.setHtml(QStringLiteral("<p><b>()</b></p>"));
    QTextCursor c(doc);
    c.setPosition(1);
    edit->setTextCursor(c);
    QTest::keyClick(edit, Qt::Key_Backspace);
    QCOMPARE(doc->toPlainText(), QString());
    QVERIFY(editor.formatState().m_bold);
    QTest::keyClicks(edit, QStringLiteral("x"));
    QTextCursor probe(doc);
    probe.setPosition(1);
    QVERIFY(probe.charFormat().fontWeight() >= QFont::Bold);
  }

  // 7. Vi mode: cc, S, and Insert-mode Backspace retain format; dd deletes paragraph without
  //    bleeding bold onto the surviving plain paragraph.
  {
    VRichTextEditor editor(configWithMode(InputMode::ViMode));
    auto *edit = editor.getTextEdit();
    auto *doc = editor.document();

    editor.setHtml(QStringLiteral("<p><b>hello</b></p>"));
    edit->moveCursor(QTextCursor::Start);
    QTest::keyClicks(edit, QStringLiteral("cc"));
    QCOMPARE(editor.getEditorMode(), EditorMode::ViModeInsert);
    QTest::keyClicks(edit, QStringLiteral("world"));
    QTest::keyClick(edit, Qt::Key_Escape);
    QCOMPARE(doc->toPlainText(), QStringLiteral("world"));
    QVERIFY(isBoldAt(doc, 1));

    editor.setHtml(QStringLiteral("<p><i>hello</i></p>"));
    edit->moveCursor(QTextCursor::Start);
    QTest::keyClicks(edit, QStringLiteral("S"));
    QCOMPARE(editor.getEditorMode(), EditorMode::ViModeInsert);
    QTest::keyClicks(edit, QStringLiteral("sub"));
    QTest::keyClick(edit, Qt::Key_Escape);
    QCOMPARE(doc->toPlainText(), QStringLiteral("sub"));
    QTextCursor probe(doc);
    probe.setPosition(1);
    QVERIFY(probe.charFormat().fontItalic());

    editor.setHtml(QStringLiteral("<p><b>ab</b></p>"));
    edit->moveCursor(QTextCursor::Start);
    QTest::keyClicks(edit, QStringLiteral("A"));
    QCOMPARE(editor.getEditorMode(), EditorMode::ViModeInsert);
    QTest::keyClick(edit, Qt::Key_Backspace);
    QTest::keyClick(edit, Qt::Key_Backspace);
    QTest::keyClicks(edit, QStringLiteral("xy"));
    QTest::keyClick(edit, Qt::Key_Escape);
    QCOMPARE(doc->toPlainText(), QStringLiteral("xy"));
    QVERIFY(isBoldAt(doc, 1));

    // dd on bold first paragraph leaves surviving plain paragraph unbold.
    editor.setHtml(QStringLiteral("<p><b>first</b></p><p>second</p>"));
    edit->moveCursor(QTextCursor::Start);
    QTest::keyClicks(edit, QStringLiteral("dd"));
    QCOMPARE(doc->toPlainText(), QStringLiteral("second"));
    QTest::keyClicks(edit, QStringLiteral("iX"));
    QTest::keyClick(edit, Qt::Key_Escape);
    QCOMPARE(doc->toPlainText(), QStringLiteral("Xsecond"));
    QVERIFY(!isBoldAt(doc, 1));
  }

  // 8. Negative cases:
  //    (a) Deleting entire bold paragraph through start of next plain paragraph must not bleed.
  //    (b) Deleting a link strips anchor/href while preserving non-link formatting.
  //    (c) Deleting an image does not retain image format.
  //    (d) Backspace at start of block 1 when block 0 is empty does not fabricate format.
  {
    VRichTextEditor editor;
    auto *edit = editor.getTextEdit();
    auto *doc = editor.document();

    // (a) Cross-paragraph deletion including paragraph separator.
    editor.setHtml(QStringLiteral("<p><b>first</b></p><p>second</p>"));
    QTextCursor sel(doc);
    sel.setPosition(0);
    sel.setPosition(doc->findBlockByNumber(1).position(), QTextCursor::KeepAnchor);
    edit->setTextCursor(sel);
    QTest::keyClick(edit, Qt::Key_Backspace);
    QCOMPARE(doc->toPlainText(), QStringLiteral("second"));
    QVERIFY(!editor.formatState().m_bold);
    QTest::keyClicks(edit, QStringLiteral("X"));
    QVERIFY(!isBoldAt(doc, 1));

    // (b) Link at line start: strip anchor, keep authored bold.
    editor.setHtml(QStringLiteral("<p><a href=\"https://example.com\"><b>link</b></a></p>"));
    edit->moveCursor(QTextCursor::End);
    for (int i = 0; i < 4; ++i) {
      QTest::keyClick(edit, Qt::Key_Backspace);
    }
    QVERIFY(editor.linkAtCursor().isEmpty());
    QTest::keyClicks(edit, QStringLiteral("plain"));
    QTextCursor probe(doc);
    probe.setPosition(1);
    QVERIFY(!probe.charFormat().isAnchor());
    QVERIFY(probe.charFormat().anchorHref().isEmpty());
    QVERIFY(probe.charFormat().fontWeight() >= QFont::Bold);

    // (c) Image at line start: deleting image must not retain ImageObject format.
    editor.setHtml(QStringLiteral("<p><img src=\"test.png\"></p>"));
    edit->moveCursor(QTextCursor::End);
    QTest::keyClick(edit, Qt::Key_Backspace);
    QCOMPARE(doc->toPlainText(), QString());
    QTest::keyClicks(edit, QStringLiteral("text"));
    probe.setPosition(1);
    QVERIFY(!probe.charFormat().isImageFormat());
    QCOMPARE(probe.charFormat().objectType(), QTextFormat::NoObject);

    // (d) Empty block 0 + formatted block 1: Backspace at start of block 1 deletes empty block 0.
    editor.setHtml(QStringLiteral("<p></p><p><i>second</i></p>"));
    QTextCursor c(doc);
    c.setPosition(doc->findBlockByNumber(1).position());
    edit->setTextCursor(c);
    QTest::keyClick(edit, Qt::Key_Backspace);
    QCOMPARE(doc->toPlainText(), QStringLiteral("second"));

    // (e) Removing a link from inline code preserves inline-code background.
    editor.setHtml(QStringLiteral("<p>code</p>"));
    QTextCursor codeSel(doc);
    codeSel.setPosition(0);
    codeSel.setPosition(4, QTextCursor::KeepAnchor);
    edit->setTextCursor(codeSel);
    editor.toggleInlineCode();
    const QColor codeBg =
        QTextCursor(doc).block().begin().fragment().charFormat().background().color();
    QVERIFY(codeBg.isValid());
    editor.insertOrUpdateLink(QStringLiteral("https://example.com"));
    editor.removeLink();
    QVERIFY(editor.linkAtCursor().isEmpty());
    QCOMPARE(QTextCursor(doc).block().begin().fragment().charFormat().background().color(), codeBg);

    // (f) Named bookmark without href preserves authored underline when deleted to line start.
    editor.setHtml(QStringLiteral("<p><a name=\"sec\"><u>book</u></a></p>"));
    edit->moveCursor(QTextCursor::End);
    for (int i = 0; i < 4; ++i) {
      QTest::keyClick(edit, Qt::Key_Backspace);
    }
    QTest::keyClicks(edit, QStringLiteral("mark"));
    probe.setPosition(1);
    QVERIFY(probe.charFormat().fontUnderline());
    QVERIFY(!probe.charFormat().isAnchor());
    QVERIFY(probe.charFormat().anchorNames().isEmpty());

    // (g) Clearing undo/redo stacks does not suppress the very next deletion to line start.
    editor.setHtml(QStringLiteral("<p><b>a</b></p>"));
    edit->moveCursor(QTextCursor::End);
    QTest::keyClicks(edit, QStringLiteral("b"));
    QTest::keyClick(edit, Qt::Key_Backspace);
    QTest::keyClicks(edit, QStringLiteral("c"));
    QTest::keyClick(edit, Qt::Key_Backspace);
    doc->clearUndoRedoStacks();
    QTest::keyClick(edit, Qt::Key_Backspace);
    QCOMPARE(doc->toPlainText(), QString());
    QTest::keyClicks(edit, QStringLiteral("z"));
    probe.setPosition(1);
    QVERIFY(probe.charFormat().fontWeight() >= QFont::Bold);

    // (h) Explicit <br> (QChar::LineSeparator) within a paragraph retains format on delete.
    editor.setHtml(QStringLiteral("<p>plain<br><b>bold</b></p>"));
    edit->moveCursor(QTextCursor::End);
    for (int i = 0; i < 4; ++i) {
      QTest::keyClick(edit, Qt::Key_Backspace);
    }
    QVERIFY(editor.formatState().m_bold);
    QTest::keyClicks(edit, QStringLiteral("kept"));
    QCOMPARE(doc->firstBlock().text(),
             QStringLiteral("plain") + QChar::LineSeparator + QStringLiteral("kept"));
    probe.setPosition(7);
    QVERIFY(probe.charFormat().fontWeight() >= QFont::Bold);
    probe.setPosition(1);
    QVERIFY(probe.charFormat().fontWeight() < QFont::Bold);
  }
}

void TestRichTextEditor::testTypingAfterLinkDoesNotContinueLink() {
  auto verifyCharNotLink = [](QTextDocument *p_doc, int p_afterPos) {
    QTextCursor probe(p_doc);
    probe.setPosition(p_afterPos);
    const QTextCharFormat fmt = probe.charFormat();
    QVERIFY(!fmt.isAnchor());
    QVERIFY(fmt.anchorHref().isEmpty());
    QVERIFY(!fmt.fontUnderline());
  };

  // 1. Typing immediately after insertOrUpdateLink() (new link and replacing selection).
  {
    VRichTextEditor editor;
    auto *edit = editor.getTextEdit();
    auto *doc = editor.document();

    editor.insertOrUpdateLink(QStringLiteral("https://example.com"), QStringLiteral("Example"));
    QTest::keyClicks(edit, QStringLiteral(" plain"));
    QCOMPARE(doc->toPlainText(), QStringLiteral("Example plain"));
    verifyCharNotLink(doc, 9);
    // Original link remains intact.
    QTextCursor linkProbe(doc);
    linkProbe.setPosition(3);
    QVERIFY(linkProbe.charFormat().isAnchor());
    QCOMPARE(linkProbe.charFormat().anchorHref(), QStringLiteral("https://example.com"));

    // Replacing a selection with a link and immediately typing.
    editor.setHtml(QStringLiteral("<p>see here</p>"));
    QTextCursor sel(doc);
    sel.setPosition(4);
    sel.setPosition(8, QTextCursor::KeepAnchor);
    edit->setTextCursor(sel);
    editor.insertOrUpdateLink(QStringLiteral("https://vnote.fun"), QStringLiteral("VNote"));
    QTest::keyClicks(edit, QStringLiteral(" now"));
    QCOMPARE(doc->toPlainText(), QStringLiteral("see VNote now"));
    verifyCharNotLink(doc, 11);
  }

  // 2. Typing at the end of an imported link (end of paragraph and before trailing plain text),
  //    plus repeated End and reinstalling a fresh cursor at the same position.
  {
    VRichTextEditor editor;
    auto *edit = editor.getTextEdit();
    auto *doc = editor.document();

    editor.setHtml(QStringLiteral("<p>Click <a href=\"https://vnote.fun\">here</a></p>"));
    edit->moveCursor(QTextCursor::End);
    // Press End again at the end of the link.
    QTest::keyClick(edit, Qt::Key_End);
    // Reinstall a fresh cursor at the exact same trailing boundary.
    QTextCursor fresh(doc);
    fresh.setPosition(10);
    edit->setTextCursor(fresh);
    QTest::keyClicks(edit, QStringLiteral(" next"));
    QCOMPARE(doc->toPlainText(), QStringLiteral("Click here next"));
    verifyCharNotLink(doc, 12);
    // Undo removes only the typed text.
    edit->undo();
    QCOMPARE(doc->toPlainText(), QStringLiteral("Click here"));

    // Cursor between link and trailing plain text.
    editor.setHtml(QStringLiteral("<p><a href=\"https://vnote.fun\">here</a> tail</p>"));
    QTextCursor mid(doc);
    mid.setPosition(4);
    edit->setTextCursor(mid);
    QTest::keyClicks(edit, QStringLiteral("!"));
    QCOMPARE(doc->toPlainText(), QStringLiteral("here! tail"));
    verifyCharNotLink(doc, 5);
  }

  // 3. Typing strictly inside a link (including multi-fragment) continues the link.
  {
    VRichTextEditor editor;
    auto *edit = editor.getTextEdit();
    auto *doc = editor.document();

    editor.setHtml(QStringLiteral("<p><a href=\"https://vnote.fun\"><b>li</b><i>nk</i></a></p>"));
    QTextCursor inside(doc);
    inside.setPosition(2);
    edit->setTextCursor(inside);
    QTest::keyClicks(edit, QStringLiteral("X"));
    QCOMPARE(doc->toPlainText(), QStringLiteral("liXnk"));
    QTextCursor probe(doc);
    probe.setPosition(3);
    QVERIFY(probe.charFormat().isAnchor());
    QCOMPARE(probe.charFormat().anchorHref(), QStringLiteral("https://vnote.fun"));
  }

  // 4. Typing between two adjacent links with different hrefs does not continue the first link.
  {
    VRichTextEditor editor;
    auto *edit = editor.getTextEdit();
    auto *doc = editor.document();

    editor.setHtml(QStringLiteral(
        "<p><a href=\"https://one.test\">one</a><a href=\"https://two.test\">two</a></p>"));
    QTextCursor between(doc);
    between.setPosition(3);
    edit->setTextCursor(between);
    QTest::keyClicks(edit, QStringLiteral(" "));
    QCOMPARE(doc->toPlainText(), QStringLiteral("one two"));
    verifyCharNotLink(doc, 4);
  }

  // 5. Typing after a bold link drops link format while preserving bold; explicit toggleUnderline()
  //    at the trailing boundary is not overwritten.
  {
    VRichTextEditor editor;
    auto *edit = editor.getTextEdit();
    auto *doc = editor.document();

    editor.setHtml(QStringLiteral("<p><a href=\"https://vnote.fun\"><b>boldlink</b></a></p>"));
    edit->moveCursor(QTextCursor::End);
    QTest::keyClicks(edit, QStringLiteral(" keep"));
    QTextCursor probe(doc);
    probe.setPosition(10);
    QVERIFY(!probe.charFormat().isAnchor());
    QVERIFY(probe.charFormat().anchorHref().isEmpty());
    QVERIFY(!probe.charFormat().fontUnderline());
    QVERIFY(probe.charFormat().fontWeight() >= QFont::Bold);

    // Explicit underline at trailing link boundary is respected.
    editor.setHtml(QStringLiteral("<p><a href=\"https://vnote.fun\">link</a></p>"));
    edit->moveCursor(QTextCursor::End);
    editor.toggleUnderline();
    QTest::keyClicks(edit, QStringLiteral("u"));
    probe.setPosition(5);
    QVERIFY(!probe.charFormat().isAnchor());
    QVERIFY(probe.charFormat().fontUnderline());
  }

  // 6. Pasted unstyled HTML link followed by typing clears Qt default link foreground too.
  {
    VRichTextEditor editor;
    auto *edit = editor.getTextEdit();
    auto *doc = editor.document();

    QMimeData mime;
    mime.setHtml(QStringLiteral("<a href=\"https://pasted.test\">pasted</a>"));
    edit->insertFromMimeDataOfBase(&mime);
    QTest::keyClicks(edit, QStringLiteral(" tail"));
    QCOMPARE(doc->toPlainText(), QStringLiteral("pasted tail"));
    QTextCursor probe(doc);
    probe.setPosition(8);
    QVERIFY(!probe.charFormat().isAnchor());
    QVERIFY(probe.charFormat().anchorHref().isEmpty());
    QVERIFY(!probe.charFormat().fontUnderline());
    QVERIFY(!probe.charFormat().hasProperty(QTextFormat::ForegroundBrush));

    // Paste -> save/reopen -> move to end -> type also does not leak Qt default link foreground.
    editor.setHtml(QStringLiteral("<p></p>"));
    edit->insertFromMimeDataOfBase(&mime);
    editor.setHtml(editor.toHtml());
    edit->moveCursor(QTextCursor::End);
    QTest::keyClicks(edit, QStringLiteral(" after"));
    QCOMPARE(doc->toPlainText(), QStringLiteral("pasted after"));
    probe.setPosition(8);
    QVERIFY(!probe.charFormat().isAnchor());
    QVERIFY(probe.charFormat().anchorHref().isEmpty());
    QVERIFY(!probe.charFormat().fontUnderline());
    QVERIFY(!probe.charFormat().hasProperty(QTextFormat::ForegroundBrush));
  }

  // 7. Read-only -> editable transition at trailing link boundary does not continue link.
  {
    VRichTextEditor editor;
    auto *edit = editor.getTextEdit();
    auto *doc = editor.document();

    editor.setHtml(QStringLiteral("<p><a href=\"https://vnote.fun\">link</a></p>"));
    editor.setReadOnly(true);
    edit->moveCursor(QTextCursor::End);
    editor.setReadOnly(false);
    QTest::keyClicks(edit, QStringLiteral(" ok"));
    QCOMPARE(doc->toPlainText(), QStringLiteral("link ok"));
    verifyCharNotLink(doc, 6);
  }

  // 8. Vi mode: A at end of link -> Insert-mode typing does not continue link.
  {
    VRichTextEditor editor(configWithMode(InputMode::ViMode));
    auto *edit = editor.getTextEdit();
    auto *doc = editor.document();

    editor.setHtml(QStringLiteral("<p><a href=\"https://vnote.fun\">link</a></p>"));
    edit->moveCursor(QTextCursor::Start);
    QTest::keyClicks(edit, QStringLiteral("A"));
    QCOMPARE(editor.getEditorMode(), EditorMode::ViModeInsert);
    QTest::keyClicks(edit, QStringLiteral(" end"));
    QTest::keyClick(edit, Qt::Key_Escape);
    QCOMPARE(doc->toPlainText(), QStringLiteral("link end"));
    verifyCharNotLink(doc, 6);
  }

  // 9. Explicitly authored color matching QPalette::Link on a link is preserved after the link.
  {
    VRichTextEditor editor;
    auto *edit = editor.getTextEdit();
    auto *doc = editor.document();
    const QColor paletteLink = edit->palette().color(QPalette::Link);

    editor.insertOrUpdateLink(QStringLiteral("https://vnote.fun"), QStringLiteral("link"));
    QTextCursor sel(doc);
    sel.setPosition(0);
    sel.setPosition(4, QTextCursor::KeepAnchor);
    edit->setTextCursor(sel);
    editor.setTextColor(paletteLink);
    // Also survive an HTML save/reopen round trip.
    editor.setHtml(editor.toHtml());
    edit->moveCursor(QTextCursor::End);
    QTest::keyClicks(edit, QStringLiteral(" keep"));
    QTextCursor probe(doc);
    probe.setPosition(6);
    QVERIFY(!probe.charFormat().isAnchor());
    QVERIFY(probe.charFormat().anchorHref().isEmpty());
    QVERIFY(!probe.charFormat().fontUnderline());
    QVERIFY(probe.charFormat().hasProperty(QTextFormat::ForegroundBrush));
    QCOMPARE(probe.charFormat().foreground().color(), paletteLink);
  }

  // 10. Copy/paste of a themed hyperlink with a custom theme link color does not leak link color.
  {
    const QString themeJson = QStringLiteral(R"({
      "metadata": {"type": "vtextedit", "name": "LinkCopyTest"},
      "editor-styles": {"Text": {}},
      "richtext-styles": {
        "Link": { "text-color": "#12ab34" }
      }
    })");
    auto theme = Theme::createThemeFromContent(themeJson);
    QVERIFY(theme != nullptr);
    auto cfg = QSharedPointer<RichTextEditorConfig>::create();
    cfg->m_theme = theme;
    VRichTextEditor editor(cfg);
    auto *edit = editor.getTextEdit();
    auto *doc = editor.document();

    editor.insertOrUpdateLink(QStringLiteral("https://themed.test"), QStringLiteral("themed"));
    QTextCursor origProbe(doc);
    origProbe.setPosition(2);
    QCOMPARE(origProbe.charFormat().foreground().color(), QColor(0x12, 0xab, 0x34));
    QTextCursor sel(doc);
    sel.setPosition(0);
    sel.setPosition(6, QTextCursor::KeepAnchor);
    edit->setTextCursor(sel);
    edit->copy();

    editor.setHtml(QStringLiteral("<p></p>"));
    edit->paste();
    QTextCursor pastedProbe(doc);
    pastedProbe.setPosition(2);
    QVERIFY(pastedProbe.charFormat().isAnchor());
    QCOMPARE(pastedProbe.charFormat().anchorHref(), QStringLiteral("https://themed.test"));
    QTest::keyClicks(edit, QStringLiteral("X"));
    QCOMPARE(doc->toPlainText(), QStringLiteral("themedX"));
    QTextCursor probe(doc);
    probe.setPosition(7);
    QVERIFY(!probe.charFormat().isAnchor());
    QVERIFY(probe.charFormat().anchorHref().isEmpty());
    QVERIFY(!probe.charFormat().fontUnderline());
    QVERIFY(!probe.charFormat().hasProperty(QTextFormat::ForegroundBrush));
  }
}

void TestRichTextEditor::testCodeBlockSelectionCopyAndPasteIntoProse() {
  class MimeAccessor : public VTextEdit {
  public:
    static QMimeData *copyMime(VTextEdit *p_edit) {
      const auto fn = &MimeAccessor::createMimeDataFromSelection;
      return (p_edit->*fn)();
    }
    static void pasteMime(VTextEdit *p_edit, const QMimeData *p_mime) {
      const auto fn = &MimeAccessor::insertFromMimeData;
      (p_edit->*fn)(p_mime);
    }
  };

  const QString lightThemeJson = QStringLiteral(R"({
    "metadata": {"type": "vtextedit", "name": "LightCodePasteTest"},
    "editor-styles": {"Text": {"text-color": "#222222", "background-color": "#ffffff"}},
    "richtext-styles": {
      "CodeBlock": { "background-color": "#f2f3f5", "text-color": "#222222" }
    }
  })");
  const QString darkThemeJson = QStringLiteral(R"({
    "metadata": {"type": "vtextedit", "name": "DarkCodePasteTest"},
    "editor-styles": {"Text": {"text-color": "#eeeeee", "background-color": "#1e1e1e"}},
    "richtext-styles": {
      "CodeBlock": { "background-color": "#2b2f36", "text-color": "#eeeeee" }
    }
  })");
  auto lightTheme = Theme::createThemeFromContent(lightThemeJson);
  auto darkTheme = Theme::createThemeFromContent(darkThemeJson);
  QVERIFY(lightTheme != nullptr);
  QVERIFY(darkTheme != nullptr);

  auto lightCfg = QSharedPointer<RichTextEditorConfig>::create();
  lightCfg->m_theme = lightTheme;
  lightCfg->m_codeBlockLineWrapEnabled = false;

  auto darkCfg = QSharedPointer<RichTextEditorConfig>::create();
  darkCfg->m_theme = darkTheme;
  darkCfg->m_codeBlockLineWrapEnabled = false;

  const QString pyHtml = QStringLiteral("<pre class=\"language-python\">"
                                        "def greet(name: str) -&gt; str:\n"
                                        "    return f&quot;Hello, {name}!&quot;\n"
                                        "\n"
                                        "print(greet(&quot;VNote&quot;))"
                                        "</pre>");

  // 1. Copy multi-line selection inside an UNWRAPPED Python code block (light theme),
  //    paste onto an empty paragraph in a dark-themed editor: all 4 lines become a real
  //    Python code block with destination theme background, layout-only highlighting,
  //    normalized margins, and single-step undo/redo.
  {
    VRichTextEditor src(lightCfg);
    src.setHtml(pyHtml);
    auto *srcDoc = src.document();
    QCOMPARE(srcDoc->blockCount(), 4);
    QVERIFY(srcDoc->firstBlock().blockFormat().nonBreakableLines());

    QTextCursor sel(srcDoc);
    sel.select(QTextCursor::Document);
    src.getTextEdit()->setTextCursor(sel);
    QScopedPointer<QMimeData> mime(MimeAccessor::copyMime(src.getTextEdit()));
    QVERIFY(mime != nullptr);
    QVERIFY(mime->hasText());
    QVERIFY(mime->hasHtml());
    QVERIFY2(mime->html().contains(QStringLiteral("language-python")), qPrintable(mime->html()));
    QVERIFY2(!mime->html().contains(QStringLiteral("#f2f3f5"), Qt::CaseInsensitive),
             qPrintable(mime->html()));

    VRichTextEditor dst(darkCfg);
    dst.setHtml(QStringLiteral("<p></p>"));
    MimeAccessor::pasteMime(dst.getTextEdit(), mime.data());
    QCoreApplication::processEvents();

    auto *dstDoc = dst.document();
    QCOMPARE(dstDoc->blockCount(), 4);
    for (int i = 0; i < 4; ++i) {
      const QTextBlock b = dstDoc->findBlockByNumber(i);
      QVERIFY2(VRichTextEditor::isCodeBlockFormat(b.blockFormat()),
               qPrintable(QStringLiteral("Line %1 lost code block format").arg(i)));
      QCOMPARE(VRichTextEditor::codeBlockLanguage(b.blockFormat()), QStringLiteral("python"));
      QCOMPARE(b.blockFormat().background().color(), QColor(0x2b, 0x2f, 0x36));
      if (i == 0) {
        QVERIFY(b.blockFormat().topMargin() > 0.0);
      } else {
        QCOMPARE(b.blockFormat().topMargin(), 0.0);
      }
      if (i == 3) {
        QVERIFY(b.blockFormat().bottomMargin() > 0.0);
      } else {
        QCOMPARE(b.blockFormat().bottomMargin(), 0.0);
      }
    }
    // Syntax highlighting must remain layout-only (no baked-in token colors in document).
    const QTextBlock firstBlk = dstDoc->firstBlock();
    QVERIFY(!firstBlk.layout()->formats().isEmpty());
    for (auto it = firstBlk.begin(); !it.atEnd(); ++it) {
      const auto fmt = it.fragment().charFormat();
      if (fmt.hasProperty(QTextFormat::ForegroundBrush)) {
        QCOMPARE(fmt.foreground().color(), QColor(0xee, 0xee, 0xee));
      }
    }

    dst.getTextEdit()->undo();
    QCoreApplication::processEvents();
    QCOMPARE(dstDoc->blockCount(), 1);
    QVERIFY(!VRichTextEditor::isCodeBlockFormat(dstDoc->firstBlock().blockFormat()));

    dst.getTextEdit()->redo();
    QCoreApplication::processEvents();
    QCOMPARE(dstDoc->blockCount(), 4);
    for (int i = 0; i < 4; ++i) {
      QVERIFY(VRichTextEditor::isCodeBlockFormat(dstDoc->findBlockByNumber(i).blockFormat()));
    }
  }

  // 2. Single-line selection inside a code block pasted inline into a non-empty formatted
  //    paragraph inserts plain text inheriting paragraph format; pasting onto an empty
  //    paragraph creates a real code block.
  {
    VRichTextEditor src(lightCfg);
    src.setHtml(pyHtml);
    QTextCursor sel(src.document());
    sel.setPosition(4); // "greet(name: str)"
    sel.setPosition(20, QTextCursor::KeepAnchor);
    src.getTextEdit()->setTextCursor(sel);
    QScopedPointer<QMimeData> mime(MimeAccessor::copyMime(src.getTextEdit()));
    QVERIFY(mime != nullptr);

    VRichTextEditor dst(lightCfg);
    dst.setHtml(QStringLiteral("<p><b>Call | here</b></p>"));
    QTextCursor c(dst.document());
    c.setPosition(5);
    c.setPosition(6, QTextCursor::KeepAnchor);
    dst.getTextEdit()->setTextCursor(c);
    MimeAccessor::pasteMime(dst.getTextEdit(), mime.data());
    QCoreApplication::processEvents();

    QCOMPARE(dst.document()->blockCount(), 1);
    QCOMPARE(dst.document()->firstBlock().text(), QStringLiteral("Call greet(name: str) here"));
    QVERIFY(!VRichTextEditor::isCodeBlockFormat(dst.document()->firstBlock().blockFormat()));
    QTextCursor probe(dst.document());
    probe.setPosition(10);
    QVERIFY(probe.charFormat().fontWeight() >= QFont::Bold);

    // Same single-line payload onto an empty paragraph becomes a real Python code block.
    dst.setHtml(QStringLiteral("<p></p>"));
    MimeAccessor::pasteMime(dst.getTextEdit(), mime.data());
    QCoreApplication::processEvents();
    QCOMPARE(dst.document()->blockCount(), 1);
    QCOMPARE(dst.document()->firstBlock().text(), QStringLiteral("greet(name: str)"));
    QVERIFY(VRichTextEditor::isCodeBlockFormat(dst.document()->firstBlock().blockFormat()));
    QCOMPARE(VRichTextEditor::codeBlockLanguage(dst.document()->firstBlock().blockFormat()),
             QStringLiteral("python"));
  }

  // 3. Multi-line code block pasted mid-paragraph into right-aligned prose preserves
  //    trailing paragraph alignment and supports single-step undo/redo.
  {
    VRichTextEditor dst(lightCfg);
    dst.setHtml(QStringLiteral("<p align=\"right\">left right</p>"));
    QTextCursor c(dst.document());
    c.setPosition(4); // "left| right"
    dst.getTextEdit()->setTextCursor(c);

    QMimeData mime;
    mime.setHtml(pyHtml);
    MimeAccessor::pasteMime(dst.getTextEdit(), &mime);
    QCoreApplication::processEvents();

    auto *doc = dst.document();
    QCOMPARE(doc->blockCount(), 6);
    QCOMPARE(doc->findBlockByNumber(0).text(), QStringLiteral("left"));
    QVERIFY(!VRichTextEditor::isCodeBlockFormat(doc->findBlockByNumber(0).blockFormat()));
    QVERIFY(doc->findBlockByNumber(0).blockFormat().alignment().testFlag(Qt::AlignRight));
    for (int i = 1; i <= 4; ++i) {
      QVERIFY(VRichTextEditor::isCodeBlockFormat(doc->findBlockByNumber(i).blockFormat()));
      QCOMPARE(VRichTextEditor::codeBlockLanguage(doc->findBlockByNumber(i).blockFormat()),
               QStringLiteral("python"));
    }
    QCOMPARE(doc->findBlockByNumber(5).text(), QStringLiteral(" right"));
    QVERIFY(!VRichTextEditor::isCodeBlockFormat(doc->findBlockByNumber(5).blockFormat()));
    QVERIFY(doc->findBlockByNumber(5).blockFormat().alignment().testFlag(Qt::AlignRight));

    dst.getTextEdit()->undo();
    QCoreApplication::processEvents();
    QCOMPARE(doc->blockCount(), 1);
    QCOMPARE(doc->firstBlock().text(), QStringLiteral("left right"));
    QVERIFY(doc->firstBlock().blockFormat().alignment().testFlag(Qt::AlignRight));
  }

  // 4. Mixed HTML boundaries at mid-paragraph cursor:
  //    (a) prose -> code does NOT absorb trailing prose into the code block.
  //    (b) code -> prose keeps leading prose separate and merges trailing prose cleanly.
  {
    VRichTextEditor dst(lightCfg);
    dst.setHtml(QStringLiteral("<p align=\"right\">left|right</p>"));
    QTextCursor c(dst.document());
    c.setPosition(4);
    c.setPosition(5, QTextCursor::KeepAnchor); // replace '|'
    dst.getTextEdit()->setTextCursor(c);

    QMimeData proseToCode;
    proseToCode.setHtml(QStringLiteral("<p>intro</p><pre class=\"language-cpp\">int x = 1;</pre>"));
    MimeAccessor::pasteMime(dst.getTextEdit(), &proseToCode);
    QCoreApplication::processEvents();

    auto *doc = dst.document();
    QCOMPARE(doc->blockCount(), 3);
    QCOMPARE(doc->findBlockByNumber(0).text(), QStringLiteral("leftintro"));
    QVERIFY(!VRichTextEditor::isCodeBlockFormat(doc->findBlockByNumber(0).blockFormat()));
    QCOMPARE(doc->findBlockByNumber(1).text(), QStringLiteral("int x = 1;"));
    QVERIFY(VRichTextEditor::isCodeBlockFormat(doc->findBlockByNumber(1).blockFormat()));
    QCOMPARE(VRichTextEditor::codeBlockLanguage(doc->findBlockByNumber(1).blockFormat()),
             QStringLiteral("cpp"));
    QCOMPARE(doc->findBlockByNumber(2).text(), QStringLiteral("right"));
    QVERIFY(!VRichTextEditor::isCodeBlockFormat(doc->findBlockByNumber(2).blockFormat()));
    QVERIFY(doc->findBlockByNumber(2).blockFormat().alignment().testFlag(Qt::AlignRight));

    // (b) code -> prose at mid-paragraph preserves right-aligned trailing prose format and undo.
    dst.setHtml(QStringLiteral("<p align=\"right\">left|right</p>"));
    QTextCursor c2(dst.document());
    c2.setPosition(4);
    c2.setPosition(5, QTextCursor::KeepAnchor);
    dst.getTextEdit()->setTextCursor(c2);

    QMimeData codeToProse;
    codeToProse.setHtml(QStringLiteral("<pre class=\"language-cpp\">int x = 1;</pre><p>outro</p>"));
    MimeAccessor::pasteMime(dst.getTextEdit(), &codeToProse);
    QCoreApplication::processEvents();

    QCOMPARE(doc->blockCount(), 3);
    QCOMPARE(doc->findBlockByNumber(0).text(), QStringLiteral("left"));
    QVERIFY(!VRichTextEditor::isCodeBlockFormat(doc->findBlockByNumber(0).blockFormat()));
    QVERIFY(doc->findBlockByNumber(0).blockFormat().alignment().testFlag(Qt::AlignRight));
    QCOMPARE(doc->findBlockByNumber(1).text(), QStringLiteral("int x = 1;"));
    QVERIFY(VRichTextEditor::isCodeBlockFormat(doc->findBlockByNumber(1).blockFormat()));
    QCOMPARE(doc->findBlockByNumber(2).text(), QStringLiteral("outroright"));
    QVERIFY(!VRichTextEditor::isCodeBlockFormat(doc->findBlockByNumber(2).blockFormat()));
    QVERIFY(doc->findBlockByNumber(2).blockFormat().alignment().testFlag(Qt::AlignRight));

    dst.getTextEdit()->undo();
    QCoreApplication::processEvents();
    QCOMPARE(doc->blockCount(), 1);
    QCOMPARE(doc->firstBlock().text(), QStringLiteral("left|right"));
    QVERIFY(doc->firstBlock().blockFormat().alignment().testFlag(Qt::AlignRight));
  }

  // 5. <pre> containing <br> (U+2028 LineSeparator in a single QTextBlock) is multiline
  //    and must NOT be collapsed into inline prose.
  {
    VRichTextEditor dst(lightCfg);
    dst.setHtml(QStringLiteral("<p>left right</p>"));
    QTextCursor c(dst.document());
    c.setPosition(4);
    dst.getTextEdit()->setTextCursor(c);

    QMimeData brMime;
    brMime.setHtml(QStringLiteral("<pre class=\"language-python\">first<br>second</pre>"));
    MimeAccessor::pasteMime(dst.getTextEdit(), &brMime);
    QCoreApplication::processEvents();

    auto *doc = dst.document();
    QCOMPARE(doc->blockCount(), 3);
    QCOMPARE(doc->findBlockByNumber(0).text(), QStringLiteral("left"));
    QVERIFY(!VRichTextEditor::isCodeBlockFormat(doc->findBlockByNumber(0).blockFormat()));
    QVERIFY(VRichTextEditor::isCodeBlockFormat(doc->findBlockByNumber(1).blockFormat()));
    QCOMPARE(VRichTextEditor::codeBlockLanguage(doc->findBlockByNumber(1).blockFormat()),
             QStringLiteral("python"));
    QVERIFY(doc->findBlockByNumber(1).text().contains(QChar::LineSeparator));
    QCOMPARE(doc->findBlockByNumber(2).text(), QStringLiteral(" right"));
    QVERIFY(!VRichTextEditor::isCodeBlockFormat(doc->findBlockByNumber(2).blockFormat()));
  }

  // 6. Embedded image inside a single-line <pre> is preserved (not stripped to U+FFFC text).
  {
    VRichTextEditor dst(lightCfg);
    dst.setHtml(QStringLiteral("<p>before after</p>"));
    QTextCursor c(dst.document());
    c.setPosition(6);
    dst.getTextEdit()->setTextCursor(c);

    QMimeData imgMime;
    imgMime.setHtml(QStringLiteral("<pre><img src=\"inline_code_img.png\"/></pre>"));
    MimeAccessor::pasteMime(dst.getTextEdit(), &imgMime);
    QCoreApplication::processEvents();

    bool foundImage = false;
    for (QTextBlock b = dst.document()->firstBlock(); b.isValid(); b = b.next()) {
      for (auto it = b.begin(); !it.atEnd(); ++it) {
        const QTextCharFormat fmt = it.fragment().charFormat();
        if (fmt.isImageFormat() &&
            fmt.toImageFormat().name() == QStringLiteral("inline_code_img.png")) {
          foundImage = true;
        }
      }
    }
    QVERIFY(foundImage);
  }

  // 7. Code-block line wrap option is respected on pasted code blocks.
  {
    auto wrapCfg = QSharedPointer<RichTextEditorConfig>::create();
    wrapCfg->m_theme = lightTheme;
    wrapCfg->m_codeBlockLineWrapEnabled = true;
    VRichTextEditor dst(wrapCfg);
    dst.setHtml(QStringLiteral("<p></p>"));

    QMimeData mime;
    mime.setHtml(pyHtml);
    MimeAccessor::pasteMime(dst.getTextEdit(), &mime);
    QCoreApplication::processEvents();

    QCOMPARE(dst.document()->blockCount(), 4);
    for (int i = 0; i < 4; ++i) {
      const QTextBlock b = dst.document()->findBlockByNumber(i);
      QVERIFY(VRichTextEditor::isCodeBlockFormat(b.blockFormat()));
      QVERIFY(!b.blockFormat().nonBreakableLines());
    }
  }

  // 8. Empty <pre></pre> payload over selected prose leaves selection untouched.
  {
    VRichTextEditor dst(lightCfg);
    dst.setHtml(QStringLiteral("<p>hello world</p>"));
    QTextCursor c(dst.document());
    c.setPosition(6);
    c.setPosition(11, QTextCursor::KeepAnchor); // select "world"
    dst.getTextEdit()->setTextCursor(c);

    QMimeData emptyPre;
    emptyPre.setHtml(QStringLiteral("<pre></pre>"));
    MimeAccessor::pasteMime(dst.getTextEdit(), &emptyPre);
    QCoreApplication::processEvents();

    QCOMPARE(dst.document()->blockCount(), 1);
    QCOMPARE(dst.document()->firstBlock().text(), QStringLiteral("hello world"));
  }
}

QTEST_MAIN(tests::TestRichTextEditor)

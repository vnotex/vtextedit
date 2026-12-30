#include "test_tablepreview.h"

#include <QAbstractTextDocumentLayout>
#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QContextMenuEvent>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDropEvent>
#include <QFontDatabase>
#include <QImage>
#include <QInputMethodEvent>
#include <QMenu>
#include <QMimeData>
#include <QPainter>
#include <QPixmap>
#include <QPushButton>
#include <QScopeGuard>
#include <QScrollBar>
#include <QSignalSpy>
#include <QSpinBox>
#include <QStringList>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextFrame>
#include <QTextImageFormat>
#include <QTextLayout>
#include <QTextTable>
#include <QTextTableCell>
#include <QTimer>
#include <QUrl>

#include <vtextedit/htmltablescanner.h>
#include <vtextedit/markdowndocument.h>
#include <vtextedit/preview.h>
#include <vtextedit/theme.h>
#include <vtextedit/vmarkdowneditor.h>

#include "hlformatresolver.h"
#include "markdownastwalker.h"
#include "markdownsyntaxstyles.h"
#include "previewbuilder.h"
#include "tablepreviewinputmode.h"
#include "tablepreviewwidget.h"

using namespace tests;
using namespace vte;

namespace vte {
// PreviewWidgetContext's constructor and the two setters the host drives it
// through are private to InteractivePreviewHost. The real host lives in a
// translation unit this target deliberately does not compile - it exists to
// reach the sheet's internals, which the black-box test_interactivepreview
// target cannot - so a stand-in of the same name is what lets a unit test own
// a context at all.
class InteractivePreviewHost {
public:
  static PreviewWidgetContext *createContext(quint64 p_identity, QObject *p_parent) {
    return new PreviewWidgetContext(p_identity, p_parent);
  }

  static void bind(PreviewWidgetContext *p_context,
                   const QSharedPointer<const Preview> &p_preview) {
    p_context->setPreview(p_preview);
  }

  static void finish(PreviewWidgetContext *p_context, const PreviewReplacementResult &p_result) {
    p_context->notifyReplacementFinished(p_result);
  }
};
} // namespace vte

namespace {
QSharedPointer<const TablePreview>
makeTable(const QVector<QVector<QString>> &p_cells,
          const QVector<PreviewTableAlignment> &p_alignments,
          const QVector<QString> &p_rowPrefixes = QVector<QString>(),
          const QString &p_delimiterPrefix = QString()) {
  QVector<QString> prefixes = p_rowPrefixes;
  while (prefixes.size() < p_cells.size()) {
    prefixes.append(QString());
  }

  auto preview =
      PreviewBuilder::createTable(1, 0, 10, QStringLiteral("source"), p_alignments.size(), p_cells,
                                  p_alignments, prefixes, p_delimiterPrefix);
  return preview.staticCast<const TablePreview>();
}

// The same table, but with the source Markdown the serializer would emit for
// it. Only a snapshot whose source really describes its cells can exercise the
// echo path, which compares exactly that string.
QSharedPointer<const TablePreview> makeSnapshot(const QVector<QVector<QString>> &p_cells,
                                                const QVector<PreviewTableAlignment> &p_alignments,
                                                quint64 p_revision = 1) {
  const QVector<QString> prefixes(p_cells.size(), QString());
  const QString source =
      TablePreviewSerializer::serialize(p_cells, p_alignments, prefixes, QString());
  auto preview =
      PreviewBuilder::createTable(p_revision, 0, source.size(), source, p_alignments.size(),
                                  p_cells, p_alignments, prefixes, QString());
  return preview.staticCast<const TablePreview>();
}

// Parse the canonical Markdown the serializer emits back into a snapshot, the
// way the editor's real parse generation would. Only the shape the serializer
// produces has to be understood: a leading and a trailing pipe on every line,
// the delimiter row second, and '|' inside a cell escaped as "\|". Cells
// holding a literal backslash are outside what these tests use.
QSharedPointer<const TablePreview> parseCanonical(const QString &p_markdown, quint64 p_revision) {
  const QStringList lines = p_markdown.split(QLatin1Char('\n'));
  if (lines.size() < 2) {
    return QSharedPointer<const TablePreview>();
  }

  auto splitRow = [](const QString &p_line) {
    QVector<QString> cells;
    const QString trimmed = p_line.trimmed();
    if (trimmed.size() < 2) {
      return cells;
    }

    const QString body = trimmed.mid(1, trimmed.size() - 2);
    QString current;
    for (int i = 0; i < body.size(); ++i) {
      const QChar ch = body.at(i);
      if (ch == QLatin1Char('\\') && i + 1 < body.size() && body.at(i + 1) == QLatin1Char('|')) {
        current.append(QLatin1Char('|'));
        ++i;
        continue;
      }

      if (ch == QLatin1Char('|')) {
        cells.append(current.trimmed());
        current.clear();
        continue;
      }

      current.append(ch);
    }

    cells.append(current.trimmed());
    return cells;
  };

  QVector<PreviewTableAlignment> alignments;
  for (const auto &marker : splitRow(lines.at(1))) {
    const bool left = marker.startsWith(QLatin1Char(':'));
    const bool right = marker.endsWith(QLatin1Char(':'));
    if (left && right) {
      alignments.append(PreviewTableAlignment::Center);
    } else if (left) {
      alignments.append(PreviewTableAlignment::Left);
    } else if (right) {
      alignments.append(PreviewTableAlignment::Right);
    } else {
      alignments.append(PreviewTableAlignment::None);
    }
  }

  QVector<QVector<QString>> cells;
  cells.append(splitRow(lines.at(0)));
  for (int i = 2; i < lines.size(); ++i) {
    cells.append(splitRow(lines.at(i)));
  }

  const QVector<QString> prefixes(cells.size(), QString());
  auto preview =
      PreviewBuilder::createTable(p_revision, 0, p_markdown.size(), p_markdown, alignments.size(),
                                  cells, alignments, prefixes, QString());
  return preview.staticCast<const TablePreview>();
}

QTextTable *tableOf(const QTextDocument *p_doc) {
  if (!p_doc || !p_doc->rootFrame()) {
    return nullptr;
  }

  for (auto frame : p_doc->rootFrame()->childFrames()) {
    if (auto table = qobject_cast<QTextTable *>(frame)) {
      return table;
    }
  }

  return nullptr;
}

TablePreviewSheet *sheetOf(TablePreviewWidget &p_widget) {
  return p_widget.findChild<TablePreviewSheet *>();
}

QString cellText(const QTextDocument *p_doc, int p_row, int p_column) {
  QTextTable *table = tableOf(p_doc);
  if (!table) {
    return QString();
  }

  const QTextTableCell cell = table->cellAt(p_row, p_column);
  if (!cell.isValid()) {
    return QString();
  }

  QTextCursor cursor = cell.firstCursorPosition();
  cursor.setPosition(cell.lastCursorPosition().position(), QTextCursor::KeepAnchor);
  return cursor.selectedText();
}

// The rectangle one cell's text occupies, in viewport coordinates.
QRect cellRect(TablePreviewSheet *p_sheet, int p_row, int p_column) {
  QTextTable *table = tableOf(p_sheet->document());
  if (!table) {
    return QRect();
  }

  const QTextTableCell cell = table->cellAt(p_row, p_column);
  if (!cell.isValid()) {
    return QRect();
  }

  return p_sheet->cursorRect(cell.firstCursorPosition())
      .united(p_sheet->cursorRect(cell.lastCursorPosition()));
}

void putCaretIn(TablePreviewSheet *p_sheet, int p_row, int p_column, bool p_atEnd = true) {
  QTextTable *table = tableOf(p_sheet->document());
  QVERIFY2(table, "the sheet has no table");
  const QTextTableCell cell = table->cellAt(p_row, p_column);
  QVERIFY2(cell.isValid(), "no such cell");
  p_sheet->setTextCursor(p_atEnd ? cell.lastCursorPosition() : cell.firstCursorPosition());
}

// Type into a cell the way a keystroke does: the caret goes there first, so
// the cell-leave commit sees the same transition the user would produce.
void typeInto(TablePreviewSheet *p_sheet, int p_row, int p_column, const QString &p_text) {
  putCaretIn(p_sheet, p_row, p_column);
  QTextCursor cursor = p_sheet->textCursor();
  cursor.insertText(p_text);
}

void showOffScreen(TablePreviewWidget &p_widget, int p_width) {
  if (!p_widget.isVisible()) {
    // Off-screen is enough: the layout and the resize events are real either
    // way, and no window is opened.
    p_widget.setAttribute(Qt::WA_DontShowOnScreen, true);
    p_widget.show();
  }

  p_widget.resize(p_width, qMax(1, p_widget.heightForWidth(p_width)));
  QCoreApplication::processEvents();
}

void settle() {
  QCoreApplication::processEvents();
  QTest::qWait(30);
  QCoreApplication::processEvents();
}

void waitForCommit() {
  QTest::qWait(TablePreviewWidget::c_commitDebounceMs + 200);
  QCoreApplication::processEvents();
}

// Drives one sheet the way InteractivePreviewHost does: it owns the context,
// answers replacement requests and rebases the bound snapshot onto the text
// which would now be in the document - which is exactly the window the echo
// handling has to survive.
class SheetHarness : public QObject {
public:
  explicit SheetHarness(const QSharedPointer<const TablePreview> &p_table) {
    m_context = vte::InteractivePreviewHost::createContext(1, this);
    vte::InteractivePreviewHost::bind(m_context, p_table);

    connect(m_context, &PreviewWidgetContext::sourceReplacementRequested, this,
            &SheetHarness::handleRequest);

    m_widget = new TablePreviewWidget(m_context, nullptr);
    m_widget->setPreview(p_table);
  }

  ~SheetHarness() Q_DECL_OVERRIDE { delete m_widget; }

  TablePreviewWidget *widget() const { return m_widget; }

  TablePreviewSheet *sheet() const { return m_widget->findChild<TablePreviewSheet *>(); }

  // Deliver a parse generation exactly as InteractivePreviewHost::updateItem()
  // does: the context is rebound first, because resetFromSource() deliberately
  // re-reads it rather than trusting the sheet's cached snapshot.
  bool deliver(const QSharedPointer<const TablePreview> &p_table) {
    vte::InteractivePreviewHost::bind(m_context, p_table);
    return m_widget->setPreview(p_table);
  }

  int requestCount() const { return m_requests.size(); }

  QString lastRequest() const { return m_requests.isEmpty() ? QString() : m_requests.last(); }

  const QStringList &requests() const { return m_requests; }

  // The source the context is currently bound to, which is what the host
  // rebases on every accepted replacement.
  QString boundSource() const {
    const auto bound = m_context->preview();
    return bound ? bound->sourceMarkdown() : QString();
  }

  void setNextStatus(PreviewReplacementResult::Status p_status) { m_nextStatus = p_status; }

  // The snapshot a parse generation would deliver for the text the harness has
  // accepted so far.
  QSharedPointer<const TablePreview> echo() const {
    return m_accepted.isEmpty() ? QSharedPointer<const TablePreview>()
                                : parseCanonical(m_accepted.last(), 1);
  }

private:
  void handleRequest(quint64 p_identity, quint64 p_revision, const QString &p_expectedSource,
                     const QString &p_replacement) {
    Q_UNUSED(p_revision);
    Q_UNUSED(p_expectedSource);
    m_requests.append(p_replacement);

    PreviewReplacementResult result;
    result.setIdentity(p_identity);
    result.setStatus(m_nextStatus);

    if (m_nextStatus == PreviewReplacementResult::Accepted) {
      m_accepted.append(p_replacement);
      // The host rebases the bound snapshot immediately, before the next parse
      // generation, so a second request in that window is not a mismatch.
      vte::InteractivePreviewHost::bind(m_context, parseCanonical(p_replacement, 1));
    }

    vte::InteractivePreviewHost::finish(m_context, result);
  }

  PreviewWidgetContext *m_context = nullptr;

  TablePreviewWidget *m_widget = nullptr;

  QStringList m_requests;

  QStringList m_accepted;

  PreviewReplacementResult::Status m_nextStatus = PreviewReplacementResult::Accepted;
};

// A two by two table whose source really is its canonical Markdown.
QSharedPointer<const TablePreview> makeCommittableTable() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("h1"), QStringLiteral("h2")});
  cells.append({QStringLiteral("a"), QStringLiteral("b")});
  return makeSnapshot(cells, {PreviewTableAlignment::None, PreviewTableAlignment::None});
}

// A table whose second column wraps, so its height depends on the width.
QSharedPointer<const TablePreview> makeWrappingTable() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("component"), QStringLiteral("description")});
  cells.append({QStringLiteral("VTextEdit"),
                QStringLiteral("base edit widget with cursor, selection and input method")});
  cells.append({QStringLiteral("VTextEditor"),
                QStringLiteral("adds syntax highlight, Vi mode, folding and completion")});
  return makeTable(cells, {PreviewTableAlignment::None, PreviewTableAlignment::None});
}

// A sheet holding raw inline Markdown, shown wide enough that a click lands on
// a predictable character.
TablePreviewWidget *buildEditableSheet(QScopedPointer<TablePreviewWidget> &p_holder) {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("Left"), QStringLiteral("Center"), QStringLiteral("Right")});
  cells.append({QStringLiteral("*italic*"), QStringLiteral("**bold**"), QStringLiteral("`code`")});

  p_holder.reset(new TablePreviewWidget(nullptr, nullptr));
  if (!p_holder->setPreview(
          makeTable(cells, {PreviewTableAlignment::Left, PreviewTableAlignment::Center,
                            PreviewTableAlignment::Right}))) {
    return nullptr;
  }

  showOffScreen(*p_holder, 800);
  settle();
  return p_holder.data();
}
} // namespace

// ---------------------------------------------------------------------------
// Serializer
// ---------------------------------------------------------------------------

void TestTablePreview::testEscapeCellParity() {
  // Unescaped pipe gets a backslash.
  QCOMPARE(TablePreviewSerializer::escapeCell(QStringLiteral("a|b")), QStringLiteral("a\\|b"));
  // Already escaped pipe is left alone.
  QCOMPARE(TablePreviewSerializer::escapeCell(QStringLiteral("a\\|b")), QStringLiteral("a\\|b"));
  // An even number of backslashes means the pipe is structural.
  QCOMPARE(TablePreviewSerializer::escapeCell(QStringLiteral("a\\\\|b")),
           QStringLiteral("a\\\\\\|b"));
  // Nothing to do.
  QCOMPARE(TablePreviewSerializer::escapeCell(QStringLiteral("plain")), QStringLiteral("plain"));
}

void TestTablePreview::testEscapeCellIdempotent() {
  const QStringList inputs{QStringLiteral("a|b"), QStringLiteral("a\\|b"), QStringLiteral("|"),
                           QStringLiteral("\\\\|"), QStringLiteral("a||b")};
  for (const auto &input : inputs) {
    const QString once = TablePreviewSerializer::escapeCell(input);
    QCOMPARE(TablePreviewSerializer::escapeCell(once), once);
  }
}

void TestTablePreview::testSerializeCanonical() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("h1"), QStringLiteral("h2")});
  cells.append({QStringLiteral("a"), QStringLiteral("b")});

  const QVector<PreviewTableAlignment> alignments{PreviewTableAlignment::None,
                                                  PreviewTableAlignment::None};
  const QVector<QString> prefixes{QString(), QString()};

  const QString markdown =
      TablePreviewSerializer::serialize(cells, alignments, prefixes, QString());
  QCOMPARE(markdown, QStringLiteral("| h1 | h2 |\n| --- | --- |\n| a | b |"));
}

void TestTablePreview::testSerializeAlignments() {
  QVector<QVector<QString>> cells;
  cells.append(
      {QStringLiteral("a"), QStringLiteral("b"), QStringLiteral("c"), QStringLiteral("d")});
  cells.append(
      {QStringLiteral("1"), QStringLiteral("2"), QStringLiteral("3"), QStringLiteral("4")});

  const QVector<PreviewTableAlignment> alignments{
      PreviewTableAlignment::None, PreviewTableAlignment::Left, PreviewTableAlignment::Center,
      PreviewTableAlignment::Right};
  const QVector<QString> prefixes{QString(), QString()};

  const QString markdown =
      TablePreviewSerializer::serialize(cells, alignments, prefixes, QString());
  const QStringList lines = markdown.split(QLatin1Char('\n'));
  QCOMPARE(lines.size(), 3);
  QCOMPARE(lines[1], QStringLiteral("| --- | :--- | :---: | ---: |"));
  // Cells are emitted compactly, with a single space inside each border.
  QCOMPARE(lines[0], QStringLiteral("| a | b | c | d |"));
}

void TestTablePreview::testSerializeRaggedRows() {
  QVector<QVector<QString>> cells;
  // Header narrower than a body row: the canonical form expands, never drops.
  cells.append({QStringLiteral("a")});
  cells.append({QStringLiteral("x"), QStringLiteral("y"), QStringLiteral("z")});
  cells.append({QStringLiteral("only")});

  const QVector<PreviewTableAlignment> alignments{PreviewTableAlignment::None};
  const QVector<QString> prefixes{QString(), QString(), QString()};

  const QString markdown =
      TablePreviewSerializer::serialize(cells, alignments, prefixes, QString());
  const QStringList lines = markdown.split(QLatin1Char('\n'));
  QCOMPARE(lines.size(), 4);
  QCOMPARE(lines[0], QStringLiteral("| a |  |  |"));
  QCOMPARE(lines[1], QStringLiteral("| --- | --- | --- |"));
  QCOMPARE(lines[2], QStringLiteral("| x | y | z |"));
  QCOMPARE(lines[3], QStringLiteral("| only |  |  |"));
}

void TestTablePreview::testSerializePreservesPrefixes() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("a"), QStringLiteral("b")});
  cells.append({QStringLiteral("c"), QStringLiteral("d")});

  const QVector<PreviewTableAlignment> alignments{PreviewTableAlignment::None,
                                                  PreviewTableAlignment::None};

  // Block quote: every row shares the same prefix.
  {
    const QVector<QString> prefixes{QStringLiteral("> "), QStringLiteral("> ")};
    const QString markdown =
        TablePreviewSerializer::serialize(cells, alignments, prefixes, QStringLiteral("> "));
    for (const auto &line : markdown.split(QLatin1Char('\n'))) {
      QVERIFY(line.startsWith(QStringLiteral("> |")));
    }
  }

  // Nested list: the first row keeps the marker, the rest keep the indent.
  {
    const QVector<QString> prefixes{QStringLiteral("- "), QStringLiteral("  ")};
    const QString markdown =
        TablePreviewSerializer::serialize(cells, alignments, prefixes, QStringLiteral("  "));
    const QStringList lines = markdown.split(QLatin1Char('\n'));
    QCOMPARE(lines.size(), 3);
    QVERIFY(lines[0].startsWith(QStringLiteral("- |")));
    QVERIFY(lines[1].startsWith(QStringLiteral("  |")));
    QVERIFY(lines[2].startsWith(QStringLiteral("  |")));
  }
}

void TestTablePreview::testSerializeRejectsUnsafePrefixes() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("a")});
  cells.append({QStringLiteral("b")});
  cells.append({QStringLiteral("c")});

  const QVector<PreviewTableAlignment> alignments{PreviewTableAlignment::None};

  // Heterogeneous continuation prefixes would corrupt the nesting.
  {
    const QVector<QString> prefixes{QString(), QStringLiteral("  "), QStringLiteral("    ")};
    QVERIFY(TablePreviewSerializer::serialize(cells, alignments, prefixes, QStringLiteral("  "))
                .isEmpty());
  }

  // A list marker repeated on continuation rows would create new list items.
  {
    const QVector<QString> prefixes{QStringLiteral("- "), QStringLiteral("- "),
                                    QStringLiteral("- ")};
    QVERIFY(TablePreviewSerializer::serialize(cells, alignments, prefixes, QStringLiteral("- "))
                .isEmpty());
  }
}

void TestTablePreview::testSerializeRejectsLineSeparators() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("a")});
  cells.append({QStringLiteral("b\nc")});

  const QVector<PreviewTableAlignment> alignments{PreviewTableAlignment::None};
  const QVector<QString> prefixes{QString(), QString()};
  QVERIFY(TablePreviewSerializer::serialize(cells, alignments, prefixes, QString()).isEmpty());

  cells[1][0] = QString(QChar(0x2029));
  QVERIFY(TablePreviewSerializer::serialize(cells, alignments, prefixes, QString()).isEmpty());
}

void TestTablePreview::testSerializePreservesInlineMarkdown() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("**bold**"), QStringLiteral("[l](u.md)")});
  cells.append({QStringLiteral("`code`"), QStringLiteral("a \\| b")});

  const QVector<PreviewTableAlignment> alignments{PreviewTableAlignment::None,
                                                  PreviewTableAlignment::None};
  const QVector<QString> prefixes{QString(), QString()};

  const QString markdown =
      TablePreviewSerializer::serialize(cells, alignments, prefixes, QString());
  QVERIFY(markdown.contains(QStringLiteral("**bold**")));
  QVERIFY(markdown.contains(QStringLiteral("[l](u.md)")));
  QVERIFY(markdown.contains(QStringLiteral("`code`")));
  // The already escaped pipe is not double escaped.
  QVERIFY(markdown.contains(QStringLiteral("a \\| b")));
  QVERIFY(!markdown.contains(QStringLiteral("a \\\\| b")));
}

void TestTablePreview::testEscapedPipeDoesNotWidenColumn() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("ab")});
  // Escaping adds a backslash to the emitted text; the compact format never
  // pads, so no other row is affected either way.
  cells.append({QStringLiteral("a|b")});

  const QVector<PreviewTableAlignment> alignments{PreviewTableAlignment::None};
  const QVector<QString> prefixes{QString(), QString()};

  const QString markdown =
      TablePreviewSerializer::serialize(cells, alignments, prefixes, QString());
  const QStringList lines = markdown.split(QLatin1Char('\n'));
  QCOMPARE(lines.size(), 3);
  QCOMPARE(lines[0], QStringLiteral("| ab |"));
  QCOMPARE(lines[1], QStringLiteral("| --- |"));
  QCOMPARE(lines[2], QStringLiteral("| a\\|b |"));

  // Round trip: the escaped pipe still parses back as one cell.
  QCOMPARE(TablePreviewSerializer::escapeCell(QStringLiteral("a|b")), QStringLiteral("a\\|b"));
}

void TestTablePreview::testSerializeDoesNotPadOtherRows() {
  // The size limits bound the cell *count*, never the cell text length, so one
  // very wide cell must not be allowed to widen any other row.
  const int rows = 50;
  const QString wide(500, QLatin1Char('w'));

  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("h"), QStringLiteral("h2")});
  cells.append({wide, QStringLiteral("x")});
  for (int i = 2; i < rows; ++i) {
    cells.append({QStringLiteral("a"), QStringLiteral("b")});
  }

  const QVector<PreviewTableAlignment> alignments{PreviewTableAlignment::None,
                                                  PreviewTableAlignment::None};
  QVector<QString> prefixes;
  for (int i = 0; i < rows; ++i) {
    prefixes.append(QString());
  }

  const QString markdown =
      TablePreviewSerializer::serialize(cells, alignments, prefixes, QString());
  QVERIFY(!markdown.isEmpty());

  // The wide cell is emitted in full.
  QVERIFY(markdown.contains(wide));

  // No other row is padded at all: the compact format sizes every row by its
  // own content.
  const QStringList lines = markdown.split(QLatin1Char('\n'));
  QCOMPARE(lines.size(), rows + 1);
  for (int i = 0; i < lines.size(); ++i) {
    if (lines[i].contains(wide)) {
      continue;
    }

    QVERIFY2(
        lines[i].size() < 20,
        qPrintable(QStringLiteral("line %1 is %2 characters wide").arg(i).arg(lines[i].size())));
  }

  // Which bounds the whole output: with padding it would be rows x 500.
  QVERIFY2(markdown.size() < wide.size() + rows * 20,
           qPrintable(QStringLiteral("serialized %1 characters").arg(markdown.size())));
}

// ---------------------------------------------------------------------------
// Opt-in aligned source
// ---------------------------------------------------------------------------

// The compact form is the contract: asking for nothing, or asking for it
// explicitly, must produce the historical output byte for byte.
void TestTablePreview::testAlignedSerializeIsOptIn() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("h1"), QStringLiteral("header2")});
  cells.append({QStringLiteral("a"), QStringLiteral("b")});

  const QVector<PreviewTableAlignment> alignments{PreviewTableAlignment::None,
                                                  PreviewTableAlignment::Center};
  const QVector<QString> prefixes{QString(), QString()};

  const QString compact = TablePreviewSerializer::serialize(cells, alignments, prefixes, QString());
  QCOMPARE(compact, QStringLiteral("| h1 | header2 |\n| --- | :---: |\n| a | b |"));
  QCOMPARE(TablePreviewSerializer::serialize(cells, alignments, prefixes, QString(), false),
           compact);
  QVERIFY(TablePreviewSerializer::serialize(cells, alignments, prefixes, QString(), true) !=
          compact);
}

void TestTablePreview::testAlignedSerializePadsColumnsAndDelimiter() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("h1"), QStringLiteral("header2")});
  cells.append({QStringLiteral("a"), QStringLiteral("b")});

  const QVector<PreviewTableAlignment> alignments{PreviewTableAlignment::None,
                                                  PreviewTableAlignment::None};
  const QVector<QString> prefixes{QString(), QString()};

  const QString markdown =
      TablePreviewSerializer::serialize(cells, alignments, prefixes, QString(), true);
  const QStringList lines = markdown.split(QLatin1Char('\n'));
  QCOMPARE(lines.size(), 3);
  // The first column is three wide because the marker cannot shrink below its
  // minimum, not because any cell is.
  QCOMPARE(lines[0], QStringLiteral("| h1  | header2 |"));
  QCOMPARE(lines[1], QStringLiteral("| --- | ------- |"));
  QCOMPARE(lines[2], QStringLiteral("| a   | b       |"));
}

void TestTablePreview::testAlignedPlacementFollowsTheAlignment() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("abcdef"), QStringLiteral("abcdef"), QStringLiteral("abcdef")});
  cells.append({QStringLiteral("a"), QStringLiteral("a"), QStringLiteral("a")});

  const QVector<PreviewTableAlignment> alignments{
      PreviewTableAlignment::Left, PreviewTableAlignment::Right, PreviewTableAlignment::Center};
  const QVector<QString> prefixes{QString(), QString()};

  const QString markdown =
      TablePreviewSerializer::serialize(cells, alignments, prefixes, QString(), true);
  const QStringList lines = markdown.split(QLatin1Char('\n'));
  QCOMPARE(lines.size(), 3);
  // The `:` markers stay at the edges, and the dashes fill the column.
  QCOMPARE(lines[1], QStringLiteral("| :----- | -----: | :----: |"));
  // Left pads on the right, Right on the left, Center splits with the odd
  // column going to the right.
  QCOMPARE(lines[2], QStringLiteral("| a      |      a |   a    |"));

  // And the minimums are never undercut when no cell is wider than them.
  QVector<QVector<QString>> narrow;
  narrow.append({QStringLiteral("a"), QStringLiteral("a"), QStringLiteral("a")});
  narrow.append({QStringLiteral("b"), QStringLiteral("b"), QStringLiteral("b")});
  const QString tight =
      TablePreviewSerializer::serialize(narrow, alignments, prefixes, QString(), true);
  QCOMPARE(tight.split(QLatin1Char('\n')).at(1), QStringLiteral("| :--- | ---: | :---: |"));
}

void TestTablePreview::testAlignedWidthIsDisplayWidth() {
  // Emit a one-column table whose body row is four ASCII columns wide, and
  // report how many spaces the aligned form padded @p_cell with. The column is
  // four display columns wide, so that is 4 - displayWidth(cell).
  auto padOf = [](const QString &p_cell) {
    QVector<QVector<QString>> cells;
    cells.append({p_cell});
    cells.append({QStringLiteral("aaaa")});
    const QString markdown = TablePreviewSerializer::serialize(
        cells, {PreviewTableAlignment::None}, {QString(), QString()}, QString(), true);
    // "|" + " " + cell + pad + " |"
    return markdown.split(QLatin1Char('\n')).at(0).size() - 4 - p_cell.size();
  };

  QCOMPARE(padOf(QStringLiteral("ab")), 2);

  // East Asian Wide counts 2.
  QCOMPARE(padOf(QString(QChar(0x4E2D))), 2);
  QCOMPARE(padOf(QStringLiteral("\u4E2D\u6587")), 0);

  // A combining mark counts 0: U+0301 COMBINING ACUTE ACCENT.
  QCOMPARE(padOf(QStringLiteral("a\u0301")), 3);

  // The ranges the naive "CJK blocks" approximation misses. U+231A WATCH is
  // Wide and sits among the miscellaneous symbols; U+1F680 ROCKET is Wide and
  // astral, so it is two QChars but two display columns, not four.
  QCOMPARE(padOf(QString(QChar(0x231A))), 2);
  QString rocket;
  rocket.append(QChar::highSurrogate(0x1F680));
  rocket.append(QChar::lowSurrogate(0x1F680));
  QCOMPARE(padOf(rocket), 2);

  // An ASTRAL combining mark still counts 0: U+101FD PHAISTOS DISC SIGN
  // COMBINING OBLIQUE STROKE. Only a UCS-4 scan can see its category.
  QString astralMark = QStringLiteral("a");
  astralMark.append(QChar::highSurrogate(0x101FD));
  astralMark.append(QChar::lowSurrogate(0x101FD));
  QCOMPARE(padOf(astralMark), 3);

  // The four places a hand-written table gets Unicode 15.1 wrong. U+2FFC and
  // U+31EF are ideographic description characters 15.1 ADDED, and are Wide;
  // U+2630 and U+268A are Neutral despite sitting between wide neighbours.
  QCOMPARE(padOf(QString(QChar(0x2FFC))), 2);
  QCOMPARE(padOf(QString(QChar(0x31EF))), 2);
  QCOMPARE(padOf(QString(QChar(0x2630))), 3);
  QCOMPARE(padOf(QString(QChar(0x268A))), 3);
}

void TestTablePreview::testAlignedWidthUsesTheEscapedText() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("ab")});
  // Escaping adds a backslash, and the escaped form is what is emitted - so
  // that, not the raw cell, is what the column has to be wide enough for.
  cells.append({QStringLiteral("a|b")});

  const QString markdown = TablePreviewSerializer::serialize(
      cells, {PreviewTableAlignment::None}, {QString(), QString()}, QString(), true);
  const QStringList lines = markdown.split(QLatin1Char('\n'));
  QCOMPARE(lines.size(), 3);
  QCOMPARE(lines[0], QStringLiteral("| ab   |"));
  QCOMPARE(lines[1], QStringLiteral("| ---- |"));
  QCOMPARE(lines[2], QStringLiteral("| a\\|b |"));
}

void TestTablePreview::testAlignedCeilingFallsBackToCompact() {
  const int rows = 50;

  auto build = [rows](int p_wideLength) {
    QVector<QVector<QString>> cells;
    cells.append({QStringLiteral("h"), QStringLiteral("h2")});
    cells.append({QString(p_wideLength, QLatin1Char('w')), QStringLiteral("x")});
    for (int i = 2; i < rows; ++i) {
      cells.append({QStringLiteral("a"), QStringLiteral("b")});
    }
    return cells;
  };

  const QVector<PreviewTableAlignment> alignments{PreviewTableAlignment::None,
                                                  PreviewTableAlignment::None};
  const QVector<QString> prefixes(rows, QString());

  // At the ceiling the table is still padded.
  {
    const auto cells = build(200);
    const QString aligned =
        TablePreviewSerializer::serialize(cells, alignments, prefixes, QString(), true);
    QVERIFY(aligned != TablePreviewSerializer::serialize(cells, alignments, prefixes, QString()));
    QCOMPARE(aligned.split(QLatin1Char('\n')).at(0).size(), 1 + (200 + 3) + (3 + 3));
  }

  // One column past it the WHOLE table falls back to the compact form - not a
  // failure, and not a per-column decision, which would produce output the
  // user cannot predict.
  {
    const auto cells = build(201);
    const QString compact =
        TablePreviewSerializer::serialize(cells, alignments, prefixes, QString());
    QVERIFY(!compact.isEmpty());
    QCOMPARE(TablePreviewSerializer::serialize(cells, alignments, prefixes, QString(), true),
             compact);
  }
}

void TestTablePreview::testAlignedOutputRoundTrips() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("h1"), QStringLiteral("a longer header")});
  cells.append({QStringLiteral("\u4E2D\u6587"), QStringLiteral("b")});
  cells.append({QStringLiteral("a|b"), QStringLiteral("c")});

  const QVector<PreviewTableAlignment> alignments{PreviewTableAlignment::Left,
                                                  PreviewTableAlignment::Center};
  const QVector<QString> prefixes{QString(), QString(), QString()};

  const QString markdown =
      TablePreviewSerializer::serialize(cells, alignments, prefixes, QString(), true);
  QVERIFY(!markdown.isEmpty());

  // The host validates a write-back by re-parsing it, and a reparse trims every
  // cell - so the padding must survive as exactly the same table.
  auto reparsed = parseCanonical(markdown, 2);
  QVERIFY(reparsed);
  QCOMPARE(reparsed->cells(), cells);
  QCOMPARE(reparsed->alignments(), alignments);
}

void TestTablePreview::testAlignedOutputKeepsThePrefixes() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("h1"), QStringLiteral("a longer header")});
  cells.append({QStringLiteral("a"), QStringLiteral("b")});

  const QVector<PreviewTableAlignment> alignments{PreviewTableAlignment::None,
                                                  PreviewTableAlignment::None};

  // Block quote: padding is emitted after the prefix, never inside it.
  {
    const QVector<QString> prefixes{QStringLiteral("> "), QStringLiteral("> ")};
    const QString markdown =
        TablePreviewSerializer::serialize(cells, alignments, prefixes, QStringLiteral("> "), true);
    const QStringList lines = markdown.split(QLatin1Char('\n'));
    QCOMPARE(lines.size(), 3);
    for (const auto &line : lines) {
      QVERIFY2(line.startsWith(QStringLiteral("> |")), qPrintable(line));
    }
    QCOMPARE(lines[2], QStringLiteral("> | a   | b               |"));
  }

  // List: the first row keeps the marker, the rest keep the indent.
  {
    const QVector<QString> prefixes{QStringLiteral("- "), QStringLiteral("  ")};
    const QString markdown =
        TablePreviewSerializer::serialize(cells, alignments, prefixes, QStringLiteral("  "), true);
    const QStringList lines = markdown.split(QLatin1Char('\n'));
    QCOMPARE(lines.size(), 3);
    QCOMPARE(lines[0], QStringLiteral("- | h1  | a longer header |"));
    QCOMPARE(lines[1], QStringLiteral("  | --- | --------------- |"));
    QCOMPARE(lines[2], QStringLiteral("  | a   | b               |"));
  }
}

// ---------------------------------------------------------------------------
// Document
// ---------------------------------------------------------------------------

void TestTablePreview::testSourceProjectionOmitsOnlyDecorations() {
  TablePreviewDocument doc;
  const QString source =
      QStringLiteral("A") + QChar::ObjectReplacementCharacter + QStringLiteral("BC");
  doc.setTable(makeSnapshot({{QStringLiteral("h")}, {source}}, {PreviewTableAlignment::None}));
  const auto cell = doc.table()->cellAt(1, 0);
  const int first = cell.firstPosition();
  // Literal user U+FFFC is preserved 1:1; inline previews live out-of-band in BlockPreviewData.
  QCOMPARE(doc.cells()[1][0], source);
  QCOMPARE(doc.sourceOffset(1, 0, first + 3), 3);
  QCOMPARE(doc.documentPosition(1, 0, 3), first + 3);
  QCOMPARE(doc.sourceText(first + 2, first + 4), QStringLiteral("BC"));
  QCOMPARE(doc.toMarkdown(), QStringLiteral("| h |\n| --- |\n| %1 |").arg(source));
}

void TestTablePreview::testInlinePreviewFormattingPreservesObjects() {
  TablePreviewDocument doc;
  const QString source = QStringLiteral("![x](a.png) $x^2$");
  doc.setTable(makeSnapshot({{QStringLiteral("h")}, {source}}, {PreviewTableAlignment::None}));
  TablePreviewSheet sheet;
  sheet.setTableDocument(&doc);
  auto cell = doc.table()->cellAt(1, 0);
  TableCellInlinePreview imgRec;
  imgRec.m_row = 1;
  imgRec.m_column = 0;
  imgRec.m_start = 0;
  imgRec.m_end = source.indexOf(QLatin1Char(')')) + 1;
  imgRec.m_sourceCell = source;
  imgRec.m_elementSource = source.mid(imgRec.m_start, imgRec.m_end - imgRec.m_start);
  imgRec.m_source = PreviewData::ImageLink;
  imgRec.m_image = QPixmap(20, 30);
  imgRec.m_image.fill(Qt::red);
  imgRec.m_logicalSize = QSize(20, 30);
  TableCellInlinePreview mathRec;
  mathRec.m_row = 1;
  mathRec.m_column = 0;
  mathRec.m_start = source.indexOf(QLatin1Char('$'));
  mathRec.m_end = source.size();
  mathRec.m_sourceCell = source;
  mathRec.m_elementSource = source.mid(mathRec.m_start, mathRec.m_end - mathRec.m_start);
  mathRec.m_source = PreviewData::MathBlock;
  mathRec.m_image = QPixmap(20, 30);
  mathRec.m_image.fill(Qt::blue);
  mathRec.m_logicalSize = QSize(20, 30);
  doc.setInlinePreviews(PreviewData::ImageLink, {imgRec});
  doc.setInlinePreviews(PreviewData::MathBlock, {mathRec});
  sheet.refreshFormats();
  QCOMPARE(doc.inlinePreviewCount(), 2);
  QCOMPARE(cell.lastPosition() - cell.firstPosition(), source.size());
  QTextCursor selection = cell.firstCursorPosition();
  selection.setPosition(cell.lastPosition(), QTextCursor::KeepAnchor);
  sheet.setTextCursor(selection);
  sheet.handleTypeAction(TypeAction::TypeBold);
  QCOMPARE(doc.cells()[1][0], QStringLiteral("**%1**").arg(source));
  QCOMPARE(cell.lastPosition() - cell.firstPosition(), doc.cells()[1][0].size());
  QVERIFY(!sheet.textCursor().hasSelection());
  selection = cell.firstCursorPosition();
  selection.setPosition(cell.lastPosition(), QTextCursor::KeepAnchor);
  sheet.setTextCursor(selection);
  sheet.handleTypeAction(TypeAction::TypeBold);
  QCOMPARE(doc.cells()[1][0], source);
  QVERIFY(!sheet.textCursor().hasSelection());
  selection = cell.firstCursorPosition();
  selection.setPosition(cell.lastPosition(), QTextCursor::KeepAnchor);
  sheet.setTextCursor(selection);
  sheet.handleTypeAction(TypeAction::TypeCode);
  QCOMPARE(doc.cells()[1][0], QStringLiteral("`%1`").arg(source));
  QCOMPARE(cell.lastPosition() - cell.firstPosition(), doc.cells()[1][0].size());
  QVERIFY(!sheet.textCursor().hasSelection());
}

void TestTablePreview::testInlinePreviewNativeEditingAndIme() {
  TablePreviewDocument doc;
  const QString source = QStringLiteral("A ![x](a.png) Z");
  doc.setTable(makeSnapshot({{QStringLiteral("h")}, {source}}, {PreviewTableAlignment::None}));
  TablePreviewSheet sheet;
  sheet.setTableDocument(&doc);
  sheet.resize(500, 200);
  sheet.show();
  const auto cell = doc.table()->cellAt(1, 0);
  const int start = source.indexOf(QLatin1Char('!'));
  const int end = source.indexOf(QLatin1Char(')')) + 1;
  TableCellInlinePreview rec;
  rec.m_row = 1;
  rec.m_column = 0;
  rec.m_start = start;
  rec.m_end = end;
  rec.m_sourceCell = source;
  rec.m_elementSource = source.mid(start, end - start);
  rec.m_source = PreviewData::ImageLink;
  rec.m_image = QPixmap(20, 20);
  rec.m_image.fill(Qt::red);
  rec.m_logicalSize = QSize(20, 20);
  doc.setInlinePreviews(PreviewData::ImageLink, {rec});
  QCOMPARE(doc.inlinePreviewCount(), 1);
  QTextCursor cursor(doc.document());
  cursor.setPosition(doc.documentPosition(1, 0, end));
  sheet.setTextCursor(cursor);
  QWidget *query = &sheet;
  QCOMPARE(query->inputMethodQuery(Qt::ImSurroundingText).toString(), source);
  QCOMPARE(query->inputMethodQuery(Qt::ImCursorPosition).toInt(), end);
  QCOMPARE(query->inputMethodQuery(Qt::ImTextBeforeCursor).toString(), source.left(end));
  QTest::keyClick(&sheet, Qt::Key_Left);
  QCOMPARE(doc.sourceOffset(1, 0, sheet.textCursor().position()), end - 1);
  QTest::keyClick(&sheet, Qt::Key_Right);
  QCOMPARE(sheet.textCursor().position(), doc.documentPosition(1, 0, end));
  QInputMethodEvent commit;
  commit.setCommitString(QStringLiteral("!"));
  QApplication::sendEvent(&sheet, &commit);
  QCOMPARE(doc.cells()[1][0], source.left(end) + QStringLiteral("!") + source.mid(end));
  doc.revalidateInlinePreviews();
  QCOMPARE(doc.inlinePreviewCount(), 1);
  QCOMPARE(query->inputMethodQuery(Qt::ImCursorPosition).toInt(), end + 1);
  QTest::keyClick(&sheet, Qt::Key_Backspace);
  QCOMPARE(doc.cells()[1][0], source);
  QTest::keyClick(&sheet, Qt::Key_Backspace);
  QCOMPARE(doc.cells()[1][0], source.left(end - 1) + source.mid(end));
  QVERIFY(doc.isIntact());
  QCOMPARE(cell.lastPosition() - cell.firstPosition(), doc.cells()[1][0].size());
}

void TestTablePreview::testProjectedClipboardPreservesSource() {
  TablePreviewDocument doc;
  const QString source = QStringLiteral("![x](a.png)");
  doc.setTable(
      makeSnapshot({{QStringLiteral("h"), QStringLiteral("j")}, {source, QStringLiteral("b")}},
                   {PreviewTableAlignment::None, PreviewTableAlignment::None}));
  TablePreviewSheet sheet;
  sheet.setTableDocument(&doc);
  const auto cell = doc.table()->cellAt(1, 0);
  TableCellInlinePreview rec;
  rec.m_row = 1;
  rec.m_column = 0;
  rec.m_start = 0;
  rec.m_end = source.size();
  rec.m_sourceCell = source;
  rec.m_elementSource = source;
  rec.m_source = PreviewData::ImageLink;
  rec.m_image = QPixmap(20, 20);
  rec.m_image.fill(Qt::red);
  rec.m_logicalSize = QSize(20, 20);
  doc.setInlinePreviews(PreviewData::ImageLink, {rec});
  bool augmented = false;
  connect(&sheet, &VTextEdit::createMimeDataFromSelectionRequested, &sheet,
          [&augmented](QMimeData *p_mime) {
            augmented = true;
            p_mime->setData("application/x-test", "yes");
          });
  QTextCursor cursor = cell.firstCursorPosition();
  cursor.setPosition(cell.lastPosition(), QTextCursor::KeepAnchor);
  sheet.setTextCursor(cursor);
  sheet.copy();
  QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("![x](a.png)"));
  QVERIFY(augmented);
  QVERIFY(!QApplication::clipboard()->mimeData()->hasHtml());
  QVERIFY(!QApplication::clipboard()->mimeData()->hasImage());
  QCOMPARE(QApplication::clipboard()->mimeData()->data("application/x-test"), QByteArray("yes"));
  cursor.setPosition(doc.table()->cellAt(1, 1).lastPosition(), QTextCursor::KeepAnchor);
  sheet.setTextCursor(cursor);
  QVERIFY(sheet.textCursor().hasComplexSelection());
  sheet.copy();
  QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("![x](a.png)\tb"));
}

void TestTablePreview::testDocumentBuildsTheTable() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("h1"), QStringLiteral("h2")});
  cells.append({QStringLiteral("a"), QStringLiteral("b")});
  cells.append({QStringLiteral("c"), QStringLiteral("d")});

  TablePreviewDocument document;
  document.setTable(makeTable(cells, {PreviewTableAlignment::None, PreviewTableAlignment::None}));

  QVERIFY(document.document());
  QTextTable *table = document.table();
  QVERIFY(table);
  QCOMPARE(table->rows(), 3);
  QCOMPARE(table->columns(), 2);
  QCOMPARE(document.rowCount(), 3);
  QCOMPARE(document.columnCount(), 2);

  // The whole band, shared out by Qt's own table layout.
  const QTextTableFormat format = table->format().toTableFormat();
  QCOMPARE(format.width().type(), QTextLength::PercentageLength);
  QCOMPARE(format.width().rawValue(), qreal(100));
  QCOMPARE(format.headerRowCount(), 1);
  for (const auto &constraint : format.columnWidthConstraints()) {
    QCOMPARE(constraint.type(), QTextLength::VariableLength);
  }

  // The inner document never accumulates an undo stack of its own: the
  // granularity the user sees is one whole-table replacement.
  QVERIFY(!document.document()->isUndoRedoEnabled());
}

void TestTablePreview::testDocumentNormalization() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("a"), QStringLiteral("b")});
  cells.append({QStringLiteral("x"), QStringLiteral("y"), QStringLiteral("z")});
  cells.append({QStringLiteral("only")});

  TablePreviewDocument document;
  document.setTable(makeTable(cells, {PreviewTableAlignment::None, PreviewTableAlignment::None}));

  QCOMPARE(document.rowCount(), 3);
  // The width is the maximum of the header, the alignment row and every body
  // row: nothing is ever discarded.
  QCOMPARE(document.columnCount(), 3);
  QCOMPARE(cellText(document.document(), 0, 2), QString());
  QCOMPARE(cellText(document.document(), 1, 2), QStringLiteral("z"));
  QCOMPARE(cellText(document.document(), 2, 0), QStringLiteral("only"));
}

void TestTablePreview::testHeaderRowIsBold() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("head")});
  cells.append({QStringLiteral("body")});

  TablePreviewDocument document;
  document.setTable(makeTable(cells, {PreviewTableAlignment::None}));

  QTextTable *table = document.table();
  QVERIFY(table);

  // Bold is a character format, not Markdown: a cell holds its raw source, so
  // '**' here would be two literal asterisks.
  const QTextBlock header = table->cellAt(0, 0).firstCursorPosition().block();
  QVERIFY(header.begin() != header.end());
  QCOMPARE(header.begin().fragment().charFormat().fontWeight(), static_cast<int>(QFont::Bold));

  const QTextBlock body = table->cellAt(1, 0).firstCursorPosition().block();
  QVERIFY(body.begin() != body.end());
  QVERIFY(body.begin().fragment().charFormat().fontWeight() < QFont::Bold);
}

void TestTablePreview::testColumnAlignmentIsABlockFormat() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("a"), QStringLiteral("b"), QStringLiteral("c")});
  cells.append({QStringLiteral("d"), QStringLiteral("e"), QStringLiteral("f")});

  TablePreviewDocument document;
  document.setTable(makeTable(cells, {PreviewTableAlignment::Left, PreviewTableAlignment::Center,
                                      PreviewTableAlignment::Right}));

  QTextTable *table = document.table();
  QVERIFY(table);

  for (int row = 0; row < 2; ++row) {
    QCOMPARE(table->cellAt(row, 0).firstCursorPosition().blockFormat().alignment(),
             Qt::Alignment(Qt::AlignLeft));
    QCOMPARE(table->cellAt(row, 1).firstCursorPosition().blockFormat().alignment(),
             Qt::Alignment(Qt::AlignHCenter));
    QCOMPARE(table->cellAt(row, 2).firstCursorPosition().blockFormat().alignment(),
             Qt::Alignment(Qt::AlignRight));
  }
}

void TestTablePreview::testCellsHoldRawMarkdown() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("Left"), QStringLiteral("Center")});
  cells.append({QStringLiteral("*italic*"), QStringLiteral("**bold**")});

  TablePreviewDocument document;
  document.setTable(makeTable(cells, {PreviewTableAlignment::None, PreviewTableAlignment::None}));

  // The cell shows and edits the untouched source; '**bold**' is eight literal
  // characters, not a bold word.
  QCOMPARE(cellText(document.document(), 1, 1), QStringLiteral("**bold**"));
  QCOMPARE(cellText(document.document(), 1, 0), QStringLiteral("*italic*"));
  QCOMPARE(document.cells().at(1).at(1), QStringLiteral("**bold**"));
}

void TestTablePreview::testCellWalkReturnsTheEditedText() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("h1"), QStringLiteral("h2")});
  cells.append({QStringLiteral("a"), QStringLiteral("b")});

  TablePreviewDocument document;
  document.setTable(makeTable(cells, {PreviewTableAlignment::None, PreviewTableAlignment::None}));

  // The document is the single source of truth: there is no parallel matrix
  // which could disagree with what the caret just typed.
  QTextTable *table = document.table();
  QTextCursor cursor = table->cellAt(1, 1).lastCursorPosition();
  cursor.insertText(QStringLiteral("bcd"));

  QCOMPARE(document.cells().at(1).at(1), QStringLiteral("bbcd"));
  QCOMPARE(document.toMarkdown(), QStringLiteral("| h1 | h2 |\n"
                                                 "| --- | --- |\n"
                                                 "| a | bbcd |"));
}

void TestTablePreview::testDocumentRoundTrip() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("h1"), QStringLiteral("h2")});
  cells.append({QStringLiteral("a"), QStringLiteral("b")});

  TablePreviewDocument document;
  document.setTable(makeTable(cells, {PreviewTableAlignment::None, PreviewTableAlignment::Right}));

  // The right aligned column keeps its ":" marker.
  QCOMPARE(document.toMarkdown(), QStringLiteral("| h1 | h2 |\n| --- | ---: |\n| a | b |"));

  QTextCursor cursor = document.table()->cellAt(1, 1).lastCursorPosition();
  cursor.insertText(QStringLiteral("etter value"));
  QCOMPARE(document.toMarkdown(), QStringLiteral("| h1 | h2 |\n"
                                                 "| --- | ---: |\n"
                                                 "| a | better value |"));
}

void TestTablePreview::testRaggedTableIsNotRoundTrippable() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("h1"), QStringLiteral("h2")});
  cells.append({QStringLiteral("a"), QStringLiteral("b"), QStringLiteral("c")});

  TablePreviewDocument document;
  document.setTable(makeTable(cells, {PreviewTableAlignment::None, PreviewTableAlignment::None}));

  // The excess cell stays visible, so nothing is hidden from the user.
  QCOMPARE(document.columnCount(), 3);

  // Writing it back would promote it into the header and the delimiter row,
  // turning a cell GFM ignores today into a real column.
  QVERIFY(!document.isRoundTrippable());
  QVERIFY(document.toMarkdown().isEmpty());

  QVector<QVector<QString>> even;
  even.append({QStringLiteral("h1"), QStringLiteral("h2")});
  even.append({QStringLiteral("a"), QStringLiteral("b")});

  TablePreviewDocument evenDocument;
  evenDocument.setTable(
      makeTable(even, {PreviewTableAlignment::None, PreviewTableAlignment::None}));
  QVERIFY(evenDocument.isRoundTrippable());
  QVERIFY(!evenDocument.toMarkdown().isEmpty());
}

void TestTablePreview::testFormatRefreshKeepsTheCaret() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  putCaretIn(sheet, 1, 1);
  const int caret = sheet->textCursor().position();
  const QString before = cellText(sheet->document(), 1, 1);

  // A theme or font change during typing must not rebuild the cells: that
  // would silently lose the user's place.
  QFont bigger = widget->font();
  bigger.setPointSize(bigger.pointSize() + 4);
  widget->setFont(bigger);
  settle();

  QCOMPARE(sheet->textCursor().position(), caret);
  QCOMPARE(cellText(sheet->document(), 1, 1), before);
  // And the derived formats are still in place.
  QTextTable *table = tableOf(sheet->document());
  QVERIFY(table);
  QCOMPARE(table->cellAt(1, 2).firstCursorPosition().blockFormat().alignment(),
           Qt::Alignment(Qt::AlignRight));
}

// ---------------------------------------------------------------------------
// Cell syntax formats
// ---------------------------------------------------------------------------

namespace {
QVector<QTextCharFormat> makeSyntaxStyles(const QColor &p_color) {
  QVector<QTextCharFormat> styles(STYLE_TABLEHEADER + 1);
  styles[STYLE_STRONG].setForeground(p_color);
  styles[STYLE_STRONG].setFontWeight(QFont::Bold);
  styles[STYLE_CODE].setForeground(p_color);
  return styles;
}

QVector<QVector<QString>> syntaxCells() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("H1"), QStringLiteral("H2")});
  cells.append({QStringLiteral("**a**"), QStringLiteral("`b`")});
  return cells;
}

// The char format of the character at cell-local offset @p_offset.
QTextCharFormat formatAt(const QTextDocument *p_doc, int p_row, int p_column, int p_offset) {
  QTextTable *table = tableOf(p_doc);
  if (!table) {
    return QTextCharFormat();
  }

  QTextCursor cursor(const_cast<QTextDocument *>(p_doc));
  cursor.setPosition(table->cellAt(p_row, p_column).firstCursorPosition().position() + p_offset);
  cursor.setPosition(cursor.position() + 1, QTextCursor::KeepAnchor);
  return cursor.charFormat();
}
} // namespace

void TestTablePreview::testCellSyntaxFormatsArePainted() {
  const QVector<PreviewTableAlignment> alignments{PreviewTableAlignment::Left,
                                                  PreviewTableAlignment::Left};
  auto snapshot = makeSnapshot(syntaxCells(), alignments);

  TablePreviewWidget widget(nullptr, nullptr);
  widget.setSyntaxStyles(makeSyntaxStyles(Qt::red));
  QVERIFY(widget.setPreview(snapshot));
  auto sheet = sheetOf(widget);
  QVERIFY(sheet);

  // The text is still the raw Markdown.
  QCOMPARE(cellText(sheet->document(), 1, 0), QStringLiteral("**a**"));

  // Every character of "**a**" carries the run's format...
  for (int i = 0; i < 5; ++i) {
    QCOMPARE(formatAt(sheet->document(), 1, 0, i).foreground().color(), QColor(Qt::red));
  }
  QCOMPARE(formatAt(sheet->document(), 1, 1, 0).foreground().color(), QColor(Qt::red));

  // ... while a cell with no runs is untouched, and the header is still bold.
  QVERIFY(!formatAt(sheet->document(), 0, 0, 0).hasProperty(QTextFormat::ForegroundBrush));
  QCOMPARE(formatAt(sheet->document(), 0, 0, 0).fontWeight(), static_cast<int>(QFont::Bold));

  // Alignment block formats are unchanged.
  QCOMPARE(tableOf(sheet->document())->cellAt(1, 0).firstCursorPosition().blockFormat().alignment(),
           Qt::Alignment(Qt::AlignLeft));
}

void TestTablePreview::testCellFontColorsSurviveCacheRefresh() {
  const QString text = QStringLiteral("**bold <font color=red>colored** plain</font> outside");
  TablePreviewWidget widget(nullptr, nullptr);
  auto styles = makeSyntaxStyles(Qt::green);
  styles[STYLE_HTML].setForeground(Qt::magenta);
  widget.setSyntaxStyles(styles);
  QVERIFY(
      widget.setPreview(makeSnapshot({{"left", "right"}, {text, text}},
                                     {PreviewTableAlignment::Left, PreviewTableAlignment::Left})));
  auto sheet = sheetOf(widget);
  QVERIFY(sheet);
  auto at = [sheet, &text](int p_column, const QString &p_token) {
    return formatAt(sheet->document(), 1, p_column, text.indexOf(p_token));
  };
  QCOMPARE(at(0, QStringLiteral("colored")).foreground().color(), QColor(Qt::red));
  QCOMPARE(at(0, QStringLiteral("colored")).fontWeight(), int(QFont::Bold));
  QCOMPARE(at(0, QStringLiteral("plain")).foreground().color(), QColor(Qt::red));
  QVERIFY(at(0, QStringLiteral("plain")).fontWeight() != QFont::Bold);
  QCOMPARE(at(0, QStringLiteral("<font")).foreground().color(), QColor(Qt::magenta));
  QVERIFY(!at(0, QStringLiteral("outside")).hasProperty(QTextFormat::ForegroundBrush));

  // A theme refresh reuses the cached parse, including its separate overlays.
  styles[STYLE_STRONG].setForeground(Qt::blue);
  widget.setSyntaxStyles(styles);
  QCOMPARE(at(0, QStringLiteral("bold")).foreground().color(), QColor(Qt::blue));
  QCOMPARE(at(0, QStringLiteral("colored")).foreground().color(), QColor(Qt::red));
  QCOMPARE(at(1, QStringLiteral("colored")).foreground().color(), QColor(Qt::red));

  // Changing one cell must neither reuse its old color nor change an identical sibling.
  auto document = sheet->tableDocument();
  const auto cell = document->table()->cellAt(1, 0);
  QTextCursor cursor = cell.firstCursorPosition();
  cursor.setPosition(cell.lastCursorPosition().position(), QTextCursor::KeepAnchor);
  QString changed = text;
  changed.replace(QStringLiteral("color=red"), QStringLiteral("color=tan"));
  cursor.insertText(changed, document->baselineCellFormat(1));
  QCOMPARE(at(0, QStringLiteral("colored")).foreground().color(), QColor(QStringLiteral("tan")));
  QCOMPARE(at(0, QStringLiteral("colored")).fontWeight(), int(QFont::Bold));
  QCOMPARE(at(1, QStringLiteral("colored")).foreground().color(), QColor(Qt::red));
  QCOMPARE(cellText(sheet->document(), 1, 0), changed);
  QCOMPARE(cellText(sheet->document(), 1, 1), text);
}

void TestTablePreview::testSyntaxStylesRepaintTheCells() {
  const QVector<PreviewTableAlignment> alignments{PreviewTableAlignment::Left,
                                                  PreviewTableAlignment::Left};
  const auto snapshot = makeSnapshot(syntaxCells(), alignments);
  SheetHarness harness(snapshot);
  auto widget = harness.widget();
  widget->setSyntaxStyles(makeSyntaxStyles(Qt::red));
  showOffScreen(*widget, 600);
  settle();
  auto sheet = harness.sheet();
  QVERIFY(sheet);
  auto document = sheet->tableDocument();
  QVERIFY(document);

  const QString edited = QStringLiteral("**uncommitted**");
  const QTextTableCell cell = document->table()->cellAt(1, 0);
  QTextCursor cursor = cell.firstCursorPosition();
  cursor.setPosition(cell.lastCursorPosition().position(), QTextCursor::KeepAnchor);
  sheet->setTextCursor(cursor);
  cursor.insertText(edited);
  QCOMPARE(formatAt(sheet->document(), 1, 0, 2).foreground().color(), QColor(Qt::red));
  QCOMPARE(harness.requestCount(), 0);
  QCOMPARE(harness.boundSource(), snapshot->sourceMarkdown());

  // Preserve a backwards selection, not just a collapsed caret.
  const int start = cell.firstCursorPosition().position();
  cursor.setPosition(start + edited.size() - 2);
  cursor.setPosition(start + 2, QTextCursor::KeepAnchor);
  sheet->setTextCursor(cursor);
  const int caret = sheet->textCursor().position();
  const int anchor = sheet->textCursor().anchor();
  const QString selected = sheet->textCursor().selectedText();
  const QString source = document->toMarkdown();
  const quint64 parses = md::inlineSnippetParseCount();

  // Colour changes must repaint current text, not the older bound snapshot.
  auto styles = makeSyntaxStyles(Qt::blue);
  widget->setSyntaxStyles(styles);
  QCOMPARE(md::inlineSnippetParseCount(), parses);
  QCOMPARE(sheet->textCursor().position(), caret);
  QCOMPARE(sheet->textCursor().anchor(), anchor);
  QCOMPARE(sheet->textCursor().selectedText(), selected);
  QCOMPARE(cellText(sheet->document(), 1, 0), edited);
  QCOMPARE(formatAt(sheet->document(), 1, 0, 2).foreground().color(), QColor(Qt::blue));
  QCOMPARE(formatAt(sheet->document(), 1, 1, 1).foreground().color(), QColor(Qt::blue));

  // A size-only change uses the same cached units and keeps selection direction.
  styles[STYLE_STRONG].setFontPointSize(23.0);
  widget->setSyntaxStyles(styles);
  QCOMPARE(md::inlineSnippetParseCount(), parses);
  QCOMPARE(sheet->textCursor().position(), caret);
  QCOMPARE(sheet->textCursor().anchor(), anchor);
  QCOMPARE(sheet->textCursor().selectedText(), selected);
  QCOMPARE(cellText(sheet->document(), 1, 0), edited);
  QCOMPARE(formatAt(sheet->document(), 1, 0, 2).foreground().color(), QColor(Qt::blue));
  QCOMPARE(formatAt(sheet->document(), 1, 0, 2).fontPointSize(), 23.0);
  QCOMPARE(document->toMarkdown(), source);
  QCOMPARE(harness.requestCount(), 0);
  QCOMPARE(harness.boundSource(), snapshot->sourceMarkdown());
}

void TestTablePreview::testCellHighlightingOnlyParsesChangedText() {
  const auto snapshot =
      makeSnapshot(syntaxCells(), {PreviewTableAlignment::Left, PreviewTableAlignment::Left});
  const quint64 before = md::inlineSnippetParseCount();
  TablePreviewWidget widget(nullptr, nullptr);
  QVERIFY(widget.setPreview(snapshot));
  auto sheet = sheetOf(widget);
  QVERIFY(sheet);
  auto document = sheet->tableDocument();
  QVERIFY(document);

  // Standalone widgets do no snippet work until actual syntax styles arrive.
  QCOMPARE(md::inlineSnippetParseCount(), before);
  QVERIFY(!formatAt(sheet->document(), 1, 0, 2).hasProperty(QTextFormat::ForegroundBrush));
  QVERIFY(formatAt(sheet->document(), 1, 0, 2).fontWeight() != QFont::Bold);
  QVERIFY(!formatAt(sheet->document(), 1, 1, 1).hasProperty(QTextFormat::ForegroundBrush));
  QCOMPARE(formatAt(sheet->document(), 0, 0, 0).fontWeight(), static_cast<int>(QFont::Bold));
  const auto styles = makeSyntaxStyles(Qt::red);
  widget.setSyntaxStyles(styles);
  // Four distinct nonempty live strings, including the two plain headers.
  QCOMPARE(md::inlineSnippetParseCount(), before + 4);
  QCOMPARE(formatAt(sheet->document(), 1, 0, 2).foreground().color(), QColor(Qt::red));
  QCOMPARE(formatAt(sheet->document(), 1, 1, 1).foreground().color(), QColor(Qt::red));
  quint64 parses = md::inlineSnippetParseCount();

  putCaretIn(sheet, 1, 0);
  putCaretIn(sheet, 1, 1);
  QCOMPARE(md::inlineSnippetParseCount(), parses);
  QVERIFY(widget.setPreview(snapshot));
  QCOMPARE(md::inlineSnippetParseCount(), parses);
  widget.setSyntaxStyles(styles);
  QCOMPARE(md::inlineSnippetParseCount(), parses);
  document->refreshCellSyntaxFormats();
  QCOMPARE(md::inlineSnippetParseCount(), parses);

  auto replace = [document](int p_column, const QString &p_text) {
    const QTextTableCell cell = document->table()->cellAt(1, p_column);
    QTextCursor cursor = cell.firstCursorPosition();
    cursor.setPosition(cell.lastCursorPosition().position(), QTextCursor::KeepAnchor);
    cursor.insertText(p_text, document->baselineCellFormat(1));
  };
  const QString changed = QStringLiteral("**changed** tail");
  replace(0, changed);
  QCOMPARE(md::inlineSnippetParseCount(), parses + 1);
  ++parses;
  QCOMPARE(cellText(sheet->document(), 1, 0), changed);
  QCOMPARE(formatAt(sheet->document(), 1, 0, 2).foreground().color(), QColor(Qt::red));
  QVERIFY(!formatAt(sheet->document(), 1, 0, 12).hasProperty(QTextFormat::ForegroundBrush));
  QCOMPARE(formatAt(sheet->document(), 1, 1, 1).foreground().color(), QColor(Qt::red));

  // Cache sharing is by exact live text, not by the cell's coordinates.
  replace(1, changed);
  QCOMPARE(md::inlineSnippetParseCount(), parses);
  QCOMPARE(cellText(sheet->document(), 1, 1), changed);
  QCOMPARE(formatAt(sheet->document(), 1, 1, 2).foreground().color(), QColor(Qt::red));
  QVERIFY(!formatAt(sheet->document(), 1, 1, 12).hasProperty(QTextFormat::ForegroundBrush));
  replace(0, QString());
  QCOMPARE(md::inlineSnippetParseCount(), parses);
  QVERIFY(cellText(sheet->document(), 1, 0).isEmpty());
  QVERIFY(!document->table()->cellAt(1, 0).firstCursorPosition().blockCharFormat().hasProperty(
      QTextFormat::ForegroundBrush));

  // An empty parse result is cached too, and replacing styled text clears it.
  const QString plain = QStringLiteral("plain replacement");
  replace(1, plain);
  QCOMPARE(md::inlineSnippetParseCount(), parses + 1);
  ++parses;
  QCOMPARE(cellText(sheet->document(), 1, 1), plain);
  for (int i = 0; i < plain.size(); ++i) {
    QVERIFY(!formatAt(sheet->document(), 1, 1, i).hasProperty(QTextFormat::ForegroundBrush));
    QVERIFY(formatAt(sheet->document(), 1, 1, i).fontWeight() != QFont::Bold);
  }
  document->refreshCellSyntaxFormats();
  QCOMPARE(md::inlineSnippetParseCount(), parses);
  replace(0, plain);
  QCOMPARE(md::inlineSnippetParseCount(), parses);
  QCOMPARE(cellText(sheet->document(), 1, 0), plain);
  QVERIFY(!formatAt(sheet->document(), 1, 0, 0).hasProperty(QTextFormat::ForegroundBrush));
}

void TestTablePreview::testIdenticalCellReplacementKeepsHighlighting() {
  TablePreviewWidget widget(nullptr, nullptr);
  widget.setSyntaxStyles(makeSyntaxStyles(Qt::red));
  QVERIFY(widget.setPreview(
      makeSnapshot(syntaxCells(), {PreviewTableAlignment::Left, PreviewTableAlignment::Left})));
  auto sheet = sheetOf(widget);
  QVERIFY(sheet);
  auto document = sheet->tableDocument();
  QVERIFY(document);
  const QString source = document->toMarkdown();
  const quint64 parses = md::inlineSnippetParseCount();
  const QTextTableCell cell = document->table()->cellAt(1, 0);
  QTextCursor cursor = cell.firstCursorPosition();
  cursor.setPosition(cell.lastCursorPosition().position(), QTextCursor::KeepAnchor);
  cursor.beginEditBlock();
  cursor.insertText(QStringLiteral("**a**"), document->baselineCellFormat(1));
  sheet->setTextCursor(cursor);
  const int caret = sheet->textCursor().position();
  const bool wasBaseline =
      !formatAt(sheet->document(), 1, 0, 2).hasProperty(QTextFormat::ForegroundBrush);
  cursor.endEditBlock();

  QVERIFY(wasBaseline);
  QCOMPARE(md::inlineSnippetParseCount(), parses);
  QCOMPARE(cellText(sheet->document(), 1, 0), QStringLiteral("**a**"));
  for (int i = 0; i < 5; ++i) {
    QCOMPARE(formatAt(sheet->document(), 1, 0, i).foreground().color(), QColor(Qt::red));
    QCOMPARE(formatAt(sheet->document(), 1, 0, i).fontWeight(), static_cast<int>(QFont::Bold));
  }
  QCOMPARE(sheet->textCursor().position(), caret);
  QVERIFY(!sheet->textCursor().hasSelection());
  QCOMPARE(document->toMarkdown(), source);
}

void TestTablePreview::testResolveFormatRunsMergesOverlaps() {
  QVector<QTextCharFormat> styles(3);
  styles[0].setForeground(Qt::red);
  styles[0].setFontItalic(true);
  styles[1].setForeground(Qt::blue);
  styles[2].setFontStrikeOut(true);

  // Sorted the way the walker sorts them: by start, longest first. The outer
  // unit is emitted as it is; the nested one merges over it, and the disjoint
  // one is untouched by both.
  QVector<vte::md::HLUnit> units;
  units.append({0, 6, 0});
  units.append({2, 2, 1});
  units.append({8, 2, 2});

  const auto runs = vte::md::resolveFormatRuns(units, styles, {});
  QCOMPARE(runs.size(), 3);

  QCOMPARE(runs.at(0).m_start, 0);
  QCOMPARE(runs.at(0).m_length, 6);
  QCOMPARE(runs.at(0).m_format.foreground().color(), QColor(Qt::red));

  // The nested unit wins on colour and inherits the italic of the one it
  // overlaps - exactly what the editor's sequential setFormat() produces.
  QCOMPARE(runs.at(1).m_start, 2);
  QCOMPARE(runs.at(1).m_format.foreground().color(), QColor(Qt::blue));
  QVERIFY(runs.at(1).m_format.fontItalic());

  // Disjoint: nothing merged into it.
  QCOMPARE(runs.at(2).m_start, 8);
  QVERIFY(runs.at(2).m_format.fontStrikeOut());
  QVERIFY(!runs.at(2).m_format.hasProperty(QTextFormat::ForegroundBrush));
}

void TestTablePreview::testResolveFormatRunsSkipsUnknownStyles() {
  QVector<QTextCharFormat> styles(1);
  styles[0].setForeground(Qt::red);

  QVector<vte::md::HLUnit> units;
  units.append({0, 4, 0});
  // Out of range: dropped instead of indexing past the styles.
  units.append({1, 2, 7});
  units.append({2, 2, 0});

  const auto runs = vte::md::resolveFormatRuns(units, styles, {});
  QCOMPARE(runs.size(), 2);
  QCOMPARE(runs.at(0).m_start, 0);
  QCOMPARE(runs.at(1).m_start, 2);

  QVERIFY(vte::md::resolveFormatRuns(units, QVector<QTextCharFormat>(), {}).isEmpty());
}

void TestTablePreview::testStaleEchoDoesNotRepaintTheCells() {
  const QVector<PreviewTableAlignment> alignments{PreviewTableAlignment::Left,
                                                  PreviewTableAlignment::Left};
  TablePreviewWidget widget(nullptr, nullptr);
  widget.setSyntaxStyles(makeSyntaxStyles(Qt::red));
  QVERIFY(widget.setPreview(makeSnapshot(syntaxCells(), alignments)));
  showOffScreen(widget, 600);
  settle();

  auto sheet = sheetOf(widget);
  QVERIFY(sheet);

  // The user types past the committed source: the cell is no longer what any
  // snapshot of that source describes.
  putCaretIn(sheet, 1, 0);
  sheet->textCursor().insertText(QStringLiteral("Z"));
  QCOMPARE(cellText(sheet->document(), 1, 0), QStringLiteral("**a**Z"));

  const quint64 parses = md::inlineSnippetParseCount();
  // A stale echo cannot repaint or parse the newer live text.
  QVERIFY(widget.setPreview(makeSnapshot(syntaxCells(), alignments, 2)));
  settle();

  QCOMPARE(md::inlineSnippetParseCount(), parses);
  QCOMPARE(cellText(sheet->document(), 1, 0), QStringLiteral("**a**Z"));
  QCOMPARE(formatAt(sheet->document(), 1, 0, 0).foreground().color(), QColor(Qt::red));
}

void TestTablePreview::testARunDoesNotBleedIntoTheRestOfTheCell() {
  // A run in the middle of a cell must leave the text on both sides alone.
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("h1")});
  cells.append({QStringLiteral("\u00e9\U0001f600 lead **bold** tail")});

  auto snapshot = makeSnapshot(cells, {PreviewTableAlignment::Left});
  TablePreviewWidget widget(nullptr, nullptr);
  widget.setSyntaxStyles(makeSyntaxStyles(Qt::red));
  QVERIFY(widget.setPreview(snapshot));
  auto sheet = sheetOf(widget);
  QVERIFY(sheet);

  const QString text = cells.at(1).at(0);
  for (int i = 0; i < text.size(); ++i) {
    const QTextCharFormat format = formatAt(sheet->document(), 1, 0, i);
    const bool inside = i >= 9 && i < 17;
    QVERIFY2(format.hasProperty(QTextFormat::ForegroundBrush) == inside,
             qPrintable(QStringLiteral("character %1 ('%2') is painted %3")
                            .arg(i)
                            .arg(text.at(i))
                            .arg(inside ? QStringLiteral("plain") : QStringLiteral("styled"))));
  }
}

void TestTablePreview::testNestedCellSyntaxKeepsUtf16Boundaries() {
  // A surrogate pair and an escaped pipe precede nested inline spans. Use
  // distinct formats so both UTF-16 offsets and overlap precedence are visible.
  const QString text = QStringLiteral("\u00e9\U0001f600 \\| lead **bold *em `code`* end** tail");
  auto styles = makeSyntaxStyles(Qt::red);
  styles[STYLE_EMPH].setForeground(Qt::green);
  styles[STYLE_EMPH].setFontItalic(true);
  styles[STYLE_CODE].setForeground(Qt::blue);
  TablePreviewWidget widget(nullptr, nullptr);
  widget.setSyntaxStyles(styles);
  QVERIFY(widget.setPreview(
      makeSnapshot({{QStringLiteral("header")}, {text}}, {PreviewTableAlignment::Left})));
  auto sheet = sheetOf(widget);
  QVERIFY(sheet);
  QCOMPARE(cellText(sheet->document(), 1, 0), text);
  QCOMPARE(sheet->tableDocument()->columnCount(), 1);

  const int strongStart = text.indexOf(QStringLiteral("**"));
  const int strongEnd = text.lastIndexOf(QStringLiteral("**")) + 2;
  const int emphasisStart = text.indexOf(QStringLiteral("*em"));
  const int emphasisEnd = text.indexOf(QStringLiteral("* end")) + 1;
  const int codeStart = text.indexOf(QLatin1Char('`'));
  const int codeEnd = text.lastIndexOf(QLatin1Char('`')) + 1;
  for (int i = 0; i < text.size(); ++i) {
    const QTextCharFormat format = formatAt(sheet->document(), 1, 0, i);
    const bool strong = i >= strongStart && i < strongEnd;
    const bool emphasis = i >= emphasisStart && i < emphasisEnd;
    const bool code = i >= codeStart && i < codeEnd;
    QCOMPARE(format.hasProperty(QTextFormat::ForegroundBrush), strong);
    QCOMPARE(format.fontWeight() == QFont::Bold, strong);
    QCOMPARE(format.fontItalic(), emphasis);
    if (strong) {
      QCOMPARE(format.foreground().color(), QColor(code       ? Qt::blue
                                                   : emphasis ? Qt::green
                                                              : Qt::red));
    }
  }
  QVERIFY(sheet->tableDocument()->toMarkdown().contains(QStringLiteral("\\| lead")));
}

void TestTablePreview::testTypingAfterARunIsNotHighlighted() {
  // Qt gives an insertion the format of the character to its left, so typing
  // right after '**bold**' would silently extend its colour and weight - and
  // a following parse whose runs did not move would not undo it.
  const QVector<PreviewTableAlignment> alignments{PreviewTableAlignment::Left,
                                                  PreviewTableAlignment::Left};
  TablePreviewWidget widget(nullptr, nullptr);
  widget.setSyntaxStyles(makeSyntaxStyles(Qt::red));
  QVERIFY(widget.setPreview(makeSnapshot(syntaxCells(), alignments)));
  showOffScreen(widget, 600);
  settle();

  auto sheet = sheetOf(widget);
  QVERIFY(sheet);

  // The caret goes to the end of "**a**", right after the highlighted run.
  putCaretIn(sheet, 1, 0);
  QTest::keyClicks(sheet, QStringLiteral(" tail"));
  QCOMPARE(cellText(sheet->document(), 1, 0), QStringLiteral("**a** tail"));

  // The run still covers exactly "**a**".
  for (int i = 0; i < 5; ++i) {
    QCOMPARE(formatAt(sheet->document(), 1, 0, i).foreground().color(), QColor(Qt::red));
  }
  for (int i = 5; i < 10; ++i) {
    QVERIFY2(!formatAt(sheet->document(), 1, 0, i).hasProperty(QTextFormat::ForegroundBrush),
             qPrintable(QStringLiteral("the typed character %1 inherited the run").arg(i)));
    QVERIFY(formatAt(sheet->document(), 1, 0, i).fontWeight() != QFont::Bold);
  }
}

void TestTablePreview::testTypingIntoAHeaderCellStaysBold() {
  // The header weight is a character format, so pinning the insertion format
  // must not strip it.
  const QVector<PreviewTableAlignment> alignments{PreviewTableAlignment::Left,
                                                  PreviewTableAlignment::Left};
  TablePreviewWidget widget(nullptr, nullptr);
  widget.setSyntaxStyles(makeSyntaxStyles(Qt::red));
  QVERIFY(widget.setPreview(makeSnapshot(syntaxCells(), alignments)));
  showOffScreen(widget, 600);
  settle();

  auto sheet = sheetOf(widget);
  QVERIFY(sheet);

  putCaretIn(sheet, 0, 0);
  QTest::keyClicks(sheet, QStringLiteral("X"));
  QCOMPARE(cellText(sheet->document(), 0, 0), QStringLiteral("H1X"));
  QCOMPARE(formatAt(sheet->document(), 0, 0, 2).fontWeight(), static_cast<int>(QFont::Bold));
}

// ---------------------------------------------------------------------------
// Limits
// ---------------------------------------------------------------------------

void TestTablePreview::testWidgetRejectsNonTable() {
  TablePreviewWidget widget(nullptr, nullptr);
  QCOMPARE(widget.supportedTypes(), QVector<PreviewElementType>{PreviewElementType::Table});

  auto code = PreviewBuilder::createCode(1, 0, 3, QStringLiteral("```\n```"), QString(), QString());
  QVERIFY(!widget.setPreview(code));
  QVERIFY(!widget.setPreview(QSharedPointer<const Preview>()));
}

void TestTablePreview::testWidgetRejectsOversizedTable() {
  // A QTextTable is not virtualized: every cell is a QTextBlock, the sheet
  // renders at its full natural height and Qt relays the whole table out on
  // every keystroke. The bound is the measured 16 ms frame budget, so a table
  // past it is left to the static source rendering.
  const int columns = 10;
  const int rows = TablePreviewDocument::c_maxCells / columns + 1;

  QVector<QString> row;
  QVector<PreviewTableAlignment> alignments;
  for (int c = 0; c < columns; ++c) {
    row.append(QStringLiteral("c%1").arg(c));
    alignments.append(PreviewTableAlignment::None);
  }

  QVector<QVector<QString>> cells;
  for (int r = 0; r < rows; ++r) {
    cells.append(row);
  }

  auto table = makeTable(cells, alignments);
  QVERIFY(TablePreviewDocument::normalizedCellCount(*table) > TablePreviewDocument::c_maxCells);

  TablePreviewWidget widget(nullptr, nullptr);
  QVERIFY(!widget.setPreview(table));

  // A table within the budget is still accepted.
  QVector<QVector<QString>> small;
  small.append({QStringLiteral("a"), QStringLiteral("b")});
  small.append({QStringLiteral("c"), QStringLiteral("d")});
  auto smallTable = makeTable(small, {PreviewTableAlignment::None, PreviewTableAlignment::None});
  QVERIFY(TablePreviewDocument::normalizedCellCount(*smallTable) <=
          TablePreviewDocument::c_maxCells);
  QVERIFY(widget.setPreview(smallTable));
}

void TestTablePreview::testWidgetRejectsTooManyRowsOrColumns() {
  // There is no independent row bound: the cell bound already caps a
  // single-column table at 300 rows, so a row bound could never decide
  // anything. A very tall table is still refused - by the cell bound.
  QVector<QVector<QString>> tall;
  for (int i = 0; i < TablePreviewDocument::c_maxCells + 1; ++i) {
    tall.append({QStringLiteral("r")});
  }

  auto tallTable = makeTable(tall, {PreviewTableAlignment::None});
  QVERIFY(!TablePreviewDocument::isWithinLimits(*tallTable));

  TablePreviewWidget widget(nullptr, nullptr);
  QVERIFY(!widget.setPreview(tallTable));

  // The column bound, by contrast, still binds on its own: a one-row table
  // wide enough to trip it is well inside the cell bound.
  QVector<QString> wideRow;
  QVector<PreviewTableAlignment> alignments;
  for (int c = 0; c < TablePreviewDocument::c_maxColumns + 1; ++c) {
    wideRow.append(QStringLiteral("w"));
    alignments.append(PreviewTableAlignment::None);
  }

  QVector<QVector<QString>> wide;
  wide.append(wideRow);

  auto wideTable = makeTable(wide, alignments);
  QVERIFY(TablePreviewDocument::normalizedCellCount(*wideTable) <=
          TablePreviewDocument::c_maxCells);
  QVERIFY(!TablePreviewDocument::isWithinLimits(*wideTable));
  QVERIFY(!widget.setPreview(wideTable));
}

// ---------------------------------------------------------------------------
// Sheet geometry
// ---------------------------------------------------------------------------

void TestTablePreview::testHeightForWidthComesFromTheDocumentLayout() {
  TablePreviewWidget widget(nullptr, nullptr);
  QVERIFY(widget.setPreview(makeWrappingTable()));
  auto sheet = sheetOf(widget);
  QVERIFY(sheet);
  // Exercise wrapping with a defined font size, not the platform plugin's default metrics.
  QFont font(QStringLiteral("Arial"));
  font.setPixelSize(20);
  sheet->setFont(font);

  showOffScreen(widget, 600);
  settle();

  auto doc = sheet->document();
  const int chrome = sheet->width() - sheet->viewport()->width();
  QCOMPARE(qCeil(doc->documentLayout()->documentSize().height()) +
               (sheet->height() - sheet->viewport()->height()),
           widget.heightForWidth(widget.width()));

  // A narrower band wraps more, so it is taller. The bespoke row solver is
  // gone: this is Qt's own rich text layout answering.
  const int wide = widget.heightForWidth(600);
  const int narrow = widget.heightForWidth(300);
  QVERIFY2(
      narrow > wide,
      qPrintable(QStringLiteral("narrow %1 is not taller than wide %2").arg(narrow).arg(wide)));

  // Repeating a query may not drift, and asking for the other width must not
  // return the previous answer.
  QCOMPARE(widget.heightForWidth(600), wide);
  QCOMPARE(widget.heightForWidth(300), narrow);
  QCOMPARE(widget.heightForWidth(600), wide);
  Q_UNUSED(chrome);
}

void TestTablePreview::testHeightForWidthConvertsTheOuterWidth() {
  TablePreviewWidget widget(nullptr, nullptr);
  QVERIFY(widget.setPreview(makeWrappingTable()));
  auto sheet = sheetOf(widget);
  QVERIFY(sheet);

  showOffScreen(widget, 500);
  settle();

  // The outer width is the widget's; the document lays out inside the
  // viewport. Assigning the outer width straight to setTextWidth() would
  // measure a narrower band than the sheet gets, and with the scroll bars off
  // the content clipped by that mistake would be unreachable.
  const int chrome = sheet->width() - sheet->viewport()->width();
  widget.heightForWidth(widget.width());
  QCOMPARE(qRound(sheet->document()->textWidth()), sheet->width() - chrome);

  // Nothing is clipped: the whole document fits inside the height reported for
  // the width the sheet has.
  QVERIFY(sheet->verticalScrollBar());
  QCOMPARE(sheet->verticalScrollBar()->maximum(), 0);
  QCOMPARE(sheet->horizontalScrollBar()->maximum(), 0);
}

void TestTablePreview::testColumnsFillTheAssignedWidth() {
  TablePreviewWidget widget(nullptr, nullptr);
  QVERIFY(widget.setPreview(makeWrappingTable()));
  auto sheet = sheetOf(widget);
  QVERIFY(sheet);

  for (int width : {400, 700}) {
    showOffScreen(widget, width);
    settle();

    QTextTable *table = tableOf(sheet->document());
    QVERIFY(table);

    const QRectF rect = sheet->document()->documentLayout()->frameBoundingRect(table);
    const qreal available =
        sheet->document()->textWidth() - 2 * sheet->document()->documentMargin();
    QVERIFY2(qAbs(rect.width() - available) <= 2,
             qPrintable(QStringLiteral("the table is %1 wide inside %2 of band")
                            .arg(rect.width())
                            .arg(available)));

    // And every column really got a share of it.
    const QRect first = cellRect(sheet, 0, 0);
    const QRect second = cellRect(sheet, 0, 1);
    QVERIFY(first.isValid() && second.isValid());
    QVERIFY2(second.left() > first.left(), "the two columns were laid out on top of each other");
  }
}

void TestTablePreview::testSettledGeometryNotifiesTheHost() {
  TablePreviewWidget widget(nullptr, nullptr);
  QVERIFY(widget.setPreview(makeWrappingTable()));
  auto sheet = sheetOf(widget);
  QVERIFY(sheet);

  showOffScreen(widget, 500);
  settle();

  QSignalSpy spy(sheet, &TablePreviewSheet::preferredGeometryChanged);

  class LayoutRequestCounter : public QObject {
  public:
    bool eventFilter(QObject *p_object, QEvent *p_event) Q_DECL_OVERRIDE {
      if (p_event->type() == QEvent::LayoutRequest) {
        ++m_count;
      }

      return QObject::eventFilter(p_object, p_event);
    }

    int m_count = 0;
  } counter;
  widget.installEventFilter(&counter);

  // Pure geometry queries answer the host; they must never tell it that
  // something moved, or the measurement would feed itself.
  for (int i = 0; i < 3; ++i) {
    widget.sizeHint();
    widget.heightForWidth(widget.width());
    widget.heightForWidth(widget.width() / 2);
  }
  settle();
  QCOMPARE(spy.count(), 0);
  QCOMPARE(counter.m_count, 0);

  // A cell which grows enough to wrap changes the height the host reserved.
  typeInto(sheet, 1, 1,
           QStringLiteral(" and a good deal more text so the row has to grow another line or "
                          "two beyond what it needed before"));
  settle();

  QVERIFY2(spy.count() >= 1, "the sheet never told the host its geometry moved");
  // Coalesced: a burst of settlements must not queue a burst of host
  // measurements.
  QCOMPARE(counter.m_count, 1);

  // The settled signature is the baseline now, so nothing else is owed.
  const int settledCount = spy.count();
  settle();
  QCOMPARE(spy.count(), settledCount);
  QCOMPARE(counter.m_count, 1);
}

// ---------------------------------------------------------------------------
// Caret and navigation
// ---------------------------------------------------------------------------

void TestTablePreview::testClickPutsTheCaretUnderThePointer() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  const QRect cell = cellRect(sheet, 1, 1);
  QVERIFY(cell.isValid());

  // Near the left edge of the text rather than the middle of the cell, so a
  // caret which merely went to one end could not pass by accident.
  const QPoint pos(cell.left() + 2, cell.center().y());
  QTest::mouseClick(sheet->viewport(), Qt::LeftButton, Qt::NoModifier, pos);
  QCoreApplication::processEvents();

  const QTextCursor cursor = sheet->textCursor();
  QVERIFY2(cursor.currentTable(), "the click left the caret outside the table");
  const QTextTableCell hit = cursor.currentTable()->cellAt(cursor);
  QCOMPARE(hit.row(), 1);
  QCOMPARE(hit.column(), 1);

  // Nothing selected, and the caret is exactly where cursorForPosition() puts
  // it - the whole point of a rich text substrate.
  QVERIFY(cursor.selectedText().isEmpty());
  QCOMPARE(cursor.position(), sheet->cursorForPosition(pos).position());
  QVERIFY2(cursor.position() < hit.lastCursorPosition().position(),
           "the caret went to the end of the cell instead of the click");
}

void TestTablePreview::testClickAtTheEndPutsTheCaretAtTheEnd() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  const QRect cell = cellRect(sheet, 1, 1);
  QVERIFY(cell.isValid());

  // Clicking past the end of the text parks the caret after the last
  // character, the way a text editor does.
  QTest::mouseClick(sheet->viewport(), Qt::LeftButton, Qt::NoModifier,
                    QPoint(cell.right() + 1, cell.center().y()));
  QCoreApplication::processEvents();

  const QTextCursor cursor = sheet->textCursor();
  QVERIFY(cursor.currentTable());
  const QTextTableCell hit = cursor.currentTable()->cellAt(cursor);
  QCOMPARE(cursor.position(), hit.lastCursorPosition().position());
}

void TestTablePreview::testTypingNeedsNoEditMode() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  const QRect cell = cellRect(sheet, 1, 1);
  QTest::mouseClick(sheet->viewport(), Qt::LeftButton, Qt::NoModifier,
                    QPoint(cell.right() + 1, cell.center().y()));
  QCoreApplication::processEvents();

  // No editor is opened and no mode is entered: the click put the caret in the
  // cell and the next keystroke edits it.
  QTest::keyClicks(sheet, QStringLiteral("X"));
  QCOMPARE(cellText(sheet->document(), 1, 1), QStringLiteral("**bold**X"));
}

void TestTablePreview::testTheCaretNeverLeavesTheTable() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  // A QTextDocument always keeps a block after a table. Parking the caret
  // there would put it outside every cell, so it is clamped back in.
  QTextCursor tail(sheet->document());
  tail.movePosition(QTextCursor::End);
  sheet->setTextCursor(tail);

  QVERIFY2(sheet->textCursor().currentTable(), "the caret was left in the block after the table");
}

void TestTablePreview::testReadOnlySheetKeepsTheCaretButSwallowsTyping() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  widget->setReadOnly(true);
  QVERIFY(sheet->isReadOnly());

  const QRect cell = cellRect(sheet, 1, 1);
  QTest::mouseClick(sheet->viewport(), Qt::LeftButton, Qt::NoModifier, cell.center());
  QCoreApplication::processEvents();

  // Read-only still allows the caret, a selection and a copy - strictly more
  // than the retired NoEditTriggers did.
  QVERIFY2(sheet->textCursor().currentTable(), "a read-only sheet refused the caret");

  const QString before = cellText(sheet->document(), 1, 1);
  QTest::keyClicks(sheet, QStringLiteral("X"));
  QCOMPARE(cellText(sheet->document(), 1, 1), before);
}

void TestTablePreview::testTabHandsBackAtTheEnds() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  auto currentCell = [sheet]() {
    const QTextCursor cursor = sheet->textCursor();
    QTextTable *table = cursor.currentTable();
    return table ? qMakePair(table->cellAt(cursor).row(), table->cellAt(cursor).column())
                 : qMakePair(-1, -1);
  };

  QSignalSpy spy(widget, &TablePreviewWidget::focusEscapeRequested);

  putCaretIn(sheet, 0, 0);
  QTest::keyClick(sheet, Qt::Key_Tab);
  QCOMPARE(currentCell(), qMakePair(0, 1));

  QTest::keyClick(sheet, Qt::Key_Backtab);
  QCOMPARE(currentCell(), qMakePair(0, 0));
  QCOMPARE(spy.count(), 0);

  // Decision D3: Escape is the input mode's now, so Tab past the last cell and
  // Backtab before the first are - with the edge arrows - the only way left to
  // hand the caret back. They used to WRAP, which for a Vi user with no
  // Escape would make the sheet a keyboard trap.
  QTest::keyClick(sheet, Qt::Key_Backtab);
  QCOMPARE(spy.count(), 1);
  QCOMPARE(spy.last().at(0).value<FocusEscapeDirection>(), FocusEscapeDirection::Up);
  // The caret has not moved: where it goes is the host's business.
  QCOMPARE(currentCell(), qMakePair(0, 0));

  putCaretIn(sheet, 1, 2);
  QTest::keyClick(sheet, Qt::Key_Tab);
  QCOMPARE(spy.count(), 2);
  QCOMPARE(spy.last().at(0).value<FocusEscapeDirection>(), FocusEscapeDirection::Down);
  QCOMPARE(currentCell(), qMakePair(1, 2));

  // And Tab never reaches the focus chain: it was consumed before Qt's own
  // handling saw it, so the caret is still inside the table.
  QVERIFY(sheet->textCursor().currentTable());
}

void TestTablePreview::testArrowOutAtTheEdgesRequestsAFocusEscape() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  QSignalSpy spy(widget, &TablePreviewWidget::focusEscapeRequested);

  // Up out of the first row.
  putCaretIn(sheet, 0, 1, false);
  QTest::keyClick(sheet, Qt::Key_Up);
  QCOMPARE(spy.count(), 1);
  QCOMPARE(spy.last().at(0).value<FocusEscapeDirection>(), FocusEscapeDirection::Up);

  // Down out of the last row.
  putCaretIn(sheet, 1, 1);
  QTest::keyClick(sheet, Qt::Key_Down);
  QCOMPARE(spy.count(), 2);
  QCOMPARE(spy.last().at(0).value<FocusEscapeDirection>(), FocusEscapeDirection::Down);

  // Inside the table the arrows just move the caret.
  putCaretIn(sheet, 0, 1, false);
  QTest::keyClick(sheet, Qt::Key_Down);
  QCOMPARE(spy.count(), 2);
  QVERIFY(sheet->textCursor().currentTable());
}

void TestTablePreview::testEscapeNoLongerRequestsAFocusEscape() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  QSignalSpy spy(widget, &TablePreviewWidget::focusEscapeRequested);

  putCaretIn(sheet, 1, 1);
  const int caret = sheet->textCursor().position();
  QTest::keyClick(sheet, Qt::Key_Escape);

  // Decision D3: Escape belongs to the input mode now - it is how Vi's insert
  // and visual mode are left, and NormalViMode answers it unconditionally, so
  // "offer it to the mode and hand focus back if it declines" is unreachable.
  // The hand-back is Tab past the last cell, Backtab before the first, and the
  // arrow keys at the table's edges.

  QCOMPARE(spy.count(), 0);
  // With no mode installed nothing claims it either, and the sheet is left
  // exactly as it was.
  QCOMPARE(sheet->textCursor().position(), caret);
  QVERIFY(sheet->textCursor().currentTable());
}

// ---------------------------------------------------------------------------
// Content invariants
// ---------------------------------------------------------------------------

void TestTablePreview::testEnterIsSwallowed() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  const int blocks = sheet->document()->blockCount();
  putCaretIn(sheet, 1, 1);

  QTest::keyClick(sheet, Qt::Key_Return);
  QTest::keyClick(sheet, Qt::Key_Enter);

  // One cell is one line: a table row is a single source line, and the
  // serializer rejects every separator which could end it.
  QCOMPARE(sheet->document()->blockCount(), blocks);
  QCOMPARE(cellText(sheet->document(), 1, 1), QStringLiteral("**bold**"));
}

void TestTablePreview::testAppendRowKeepsThePrefixesAndTheRowCount() {
  // Straight at the document, because the invariants an appended row can break
  // - the per-row prefix vector and the cached row count - are only observable
  // here, and a break in either makes toMarkdown() empty, which the commit
  // machinery reads as a rejection and answers by throwing the row away.
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("h1"), QStringLiteral("h2")});
  cells.append({QStringLiteral("a"), QStringLiteral("b")});

  TablePreviewDocument document;
  // A block quote prefix, so the appended row has a prefix which is actually
  // something: an empty one would be reproduced by a plain bug too.
  document.setTable(makeTable(cells, {PreviewTableAlignment::None, PreviewTableAlignment::None},
                              {QStringLiteral("> "), QStringLiteral("> ")}, QStringLiteral("> ")));
  QVERIFY(document.table());
  QCOMPARE(document.rowCount(), 2);

  // Every state a change observer can see is the completed one: the row, its
  // prefix and its formats are one edit block.
  int changes = 0;
  bool complete = true;
  QObject::connect(
      document.document(), &QTextDocument::contentsChanged, document.document(), [&]() {
        ++changes;
        if (document.rowCount() != document.table()->rows() || document.toMarkdown().isEmpty()) {
          complete = false;
        }
      });

  QVERIFY(document.canAppendRow());
  QVERIFY(document.appendRow());

  QCOMPARE(changes, 1);
  QVERIFY(complete);
  QCOMPARE(document.rowCount(), 3);
  QCOMPARE(document.table()->rows(), 3);

  // The new row carries the delimiter row's prefix, which is the only prefix
  // arePrefixesSafe() allows a body row to have.
  QCOMPARE(document.toMarkdown(), QStringLiteral("> | h1 | h2 |\n"
                                                 "> | --- | --- |\n"
                                                 "> | a | b |\n"
                                                 "> |  |  |"));
}

void TestTablePreview::testEnterInLastCellAppendsRow() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  QTextTable *table = tableOf(sheet->document());
  QVERIFY(table);
  const int rows = table->rows();
  const int columns = table->columns();

  putCaretIn(sheet, rows - 1, columns - 1);
  QTest::keyClick(sheet, Qt::Key_Return);

  table = tableOf(sheet->document());
  QVERIFY(table);
  QCOMPARE(table->rows(), rows + 1);
  QCOMPARE(table->columns(), columns);

  // The new row is empty and the caret waits in its first cell, which is where
  // the user is about to type.
  for (int c = 0; c < columns; ++c) {
    QVERIFY(cellText(sheet->document(), rows, c).isEmpty());
  }

  const QTextTableCell caretCell = table->cellAt(sheet->textCursor().position());
  QVERIFY(caretCell.isValid());
  QCOMPARE(caretCell.row(), rows);
  QCOMPARE(caretCell.column(), 0);

  // The header weight must not leak down: the new row is a body row, and a
  // cell holds its raw source, so bold here would be a lie about the Markdown.
  for (int c = 0; c < columns; ++c) {
    const QTextTableCell cell = table->cellAt(rows, c);
    QVERIFY(cell.isValid());
    QVERIFY(cell.firstCursorPosition().blockCharFormat().fontWeight() != QFont::Bold);
  }

  // QTextTable::appendRows() carries no per-cell format, so the alignments are
  // the thing most likely to be missing from a new row.
  const QVector<Qt::Alignment> expected{Qt::AlignLeft, Qt::AlignHCenter, Qt::AlignRight};
  for (int c = 0; c < columns; ++c) {
    const QTextTableCell cell = table->cellAt(rows, c);
    QCOMPARE(cell.firstCursorPosition().blockFormat().alignment(), expected.at(c));
  }
}

void TestTablePreview::testEnterAppendsTheFirstBodyRowOfAHeaderOnlyTable() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("h1"), QStringLiteral("h2")});

  QScopedPointer<TablePreviewWidget> holder(new TablePreviewWidget(nullptr, nullptr));
  QVERIFY(holder->setPreview(
      makeTable(cells, {PreviewTableAlignment::None, PreviewTableAlignment::Right})));
  showOffScreen(*holder, 600);
  settle();

  auto sheet = sheetOf(*holder);
  QVERIFY(sheet);

  putCaretIn(sheet, 0, 1);
  QTest::keyClick(sheet, Qt::Key_Return);

  QTextTable *table = tableOf(sheet->document());
  QVERIFY(table);
  QCOMPARE(table->rows(), 2);

  // The header row is the last row here, which is the shape most likely to
  // hand its own bold format to the row appended under it.
  const QTextTableCell cell = table->cellAt(1, 0);
  QVERIFY(cell.isValid());
  QVERIFY(cell.firstCursorPosition().blockCharFormat().fontWeight() != QFont::Bold);
  QCOMPARE(table->cellAt(1, 1).firstCursorPosition().blockFormat().alignment(), Qt::AlignRight);
}

void TestTablePreview::testEnterInTheLastCellOfANonLastRowDoesNotGrow() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  QTextTable *table = tableOf(sheet->document());
  QVERIFY(table);
  const int rows = table->rows();

  // The last column, but not the last row: only the very last cell of the
  // table means "one more row".
  putCaretIn(sheet, 0, table->columns() - 1);
  QTest::keyClick(sheet, Qt::Key_Return);

  QCOMPARE(tableOf(sheet->document())->rows(), rows);
}

void TestTablePreview::testEnterModifiersDecideWhetherARowIsAppended() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  auto rowsNow = [&]() { return tableOf(sheet->document())->rows(); };
  auto pressInLastCell = [&](int p_key, Qt::KeyboardModifiers p_modifiers) {
    QTextTable *table = tableOf(sheet->document());
    putCaretIn(sheet, table->rows() - 1, table->columns() - 1);
    QTest::keyClick(sheet, static_cast<Qt::Key>(p_key), p_modifiers);
  };

  int rows = rowsNow();
  pressInLastCell(Qt::Key_Return, Qt::NoModifier);
  QCOMPARE(rowsNow(), ++rows);

  // The keypad's Enter is the key Qt::Key_Enter stands for and native events
  // carry KeypadModifier, so it must not be read as a semantic modifier.
  pressInLastCell(Qt::Key_Enter, Qt::KeypadModifier);
  QCOMPARE(rowsNow(), ++rows);

  for (auto modifier :
       {Qt::ShiftModifier, Qt::ControlModifier, Qt::AltModifier, Qt::MetaModifier}) {
    pressInLastCell(Qt::Key_Return, modifier);
    QCOMPARE(rowsNow(), rows);
  }
}

void TestTablePreview::testARefusedEnterHasNoSideEffects() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  // A refused Enter used to be a plain swallow, which touched nothing at all,
  // and it still has to be: the eligibility checks run before commitPreedit()
  // and clearSelection(), both of which have side effects.
  QTextTable *table = tableOf(sheet->document());
  QVERIFY(table);
  const QTextTableCell cell = table->cellAt(1, 1);
  QTextCursor selection = cell.firstCursorPosition();
  selection.setPosition(cell.lastCursorPosition().position(), QTextCursor::KeepAnchor);
  sheet->setTextCursor(selection);
  QVERIFY(sheet->textCursor().hasSelection());

  const int rows = table->rows();
  QTest::keyClick(sheet, Qt::Key_Return);

  QCOMPARE(tableOf(sheet->document())->rows(), rows);
  QVERIFY(sheet->textCursor().hasSelection());
  QCOMPARE(cellText(sheet->document(), 1, 1), QStringLiteral("**bold**"));
}

void TestTablePreview::testAnAcceptedEnterCollapsesTheSelection() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  QTextTable *table = tableOf(sheet->document());
  QVERIFY(table);
  const int rows = table->rows();
  const int columns = table->columns();

  const QTextTableCell cell = table->cellAt(rows - 1, columns - 1);
  QTextCursor selection = cell.firstCursorPosition();
  selection.setPosition(cell.lastCursorPosition().position(), QTextCursor::KeepAnchor);
  sheet->setTextCursor(selection);

  const QString before = cellText(sheet->document(), rows - 1, columns - 1);
  QTest::keyClick(sheet, Qt::Key_Return);

  // Collapsed, not deleted: the selection is in the way of the caret move, not
  // something the key was ever meant to replace.
  QVERIFY(!sheet->textCursor().hasSelection());
  QCOMPARE(cellText(sheet->document(), rows - 1, columns - 1), before);
  QCOMPARE(tableOf(sheet->document())->rows(), rows + 1);
}

void TestTablePreview::testEnterRespectsCellBound() {
  // One row below the bound, so both sides of the fencepost are exercised: the
  // append which lands exactly on c_maxCells is allowed, the one which would
  // cross it is not.
  const int columns = 2;
  const int rows = TablePreviewDocument::c_maxCells / columns - 1;
  QVector<QVector<QString>> cells;
  for (int r = 0; r < rows; ++r) {
    cells.append({QStringLiteral("a"), QStringLiteral("b")});
  }

  QScopedPointer<TablePreviewWidget> holder(new TablePreviewWidget(nullptr, nullptr));
  QVERIFY(holder->setPreview(
      makeTable(cells, {PreviewTableAlignment::None, PreviewTableAlignment::None})));
  showOffScreen(*holder, 600);
  settle();

  auto sheet = sheetOf(*holder);
  QVERIFY(sheet);

  auto selectLastCell = [&]() {
    QTextTable *table = tableOf(sheet->document());
    const QTextTableCell cell = table->cellAt(table->rows() - 1, columns - 1);
    QTextCursor selection = cell.firstCursorPosition();
    selection.setPosition(cell.lastCursorPosition().position(), QTextCursor::KeepAnchor);
    sheet->setTextCursor(selection);
  };

  selectLastCell();
  QTest::keyClick(sheet, Qt::Key_Return);
  QCOMPARE(tableOf(sheet->document())->rows(), rows + 1);

  // Exactly at the bound now, so the next Enter is refused - and refused means
  // inert, selection included. The new row is empty, so it is typed into first:
  // an empty cell has no selection to preserve.
  typeInto(sheet, rows, columns - 1, QStringLiteral("z"));
  selectLastCell();
  QVERIFY(sheet->textCursor().hasSelection());
  QTest::keyClick(sheet, Qt::Key_Return);

  QCOMPARE(tableOf(sheet->document())->rows(), rows + 1);
  QVERIFY(sheet->textCursor().hasSelection());
  QCOMPARE(cellText(sheet->document(), rows, columns - 1), QStringLiteral("z"));
}

void TestTablePreview::testEnterInReadOnlySheetDoesNothing() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  QTextTable *table = tableOf(sheet->document());
  QVERIFY(table);
  const int rows = table->rows();

  widget->setReadOnly(true);
  putCaretIn(sheet, rows - 1, table->columns() - 1);
  QTest::keyClick(sheet, Qt::Key_Return);

  QCOMPARE(tableOf(sheet->document())->rows(), rows);
}

void TestTablePreview::testTheAppendedRowKeepsTheTableFormat() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  QTextTable *table = tableOf(sheet->document());
  QVERIFY(table);
  const QTextTableFormat before = table->format().toTableFormat();

  putCaretIn(sheet, table->rows() - 1, table->columns() - 1);
  QTest::keyClick(sheet, Qt::Key_Return);

  // appendRows() is documented to keep the format; this pins it, because the
  // column width constraints were sized at build time and losing them would
  // reshape the whole sheet.
  const QTextTableFormat after = tableOf(sheet->document())->format().toTableFormat();
  QCOMPARE(after.width().type(), before.width().type());
  QCOMPARE(after.width().rawValue(), before.width().rawValue());
  QCOMPARE(after.headerRowCount(), before.headerRowCount());
  QCOMPARE(after.columnWidthConstraints().size(), before.columnWidthConstraints().size());
  for (int c = 0; c < before.columnWidthConstraints().size(); ++c) {
    QCOMPARE(after.columnWidthConstraints().at(c).type(),
             before.columnWidthConstraints().at(c).type());
    QCOMPARE(after.columnWidthConstraints().at(c).rawValue(),
             before.columnWidthConstraints().at(c).rawValue());
  }
  QCOMPARE(after.border(), before.border());
  QCOMPARE(after.cellPadding(), before.cellPadding());
  QCOMPARE(after.cellSpacing(), before.cellSpacing());
}

void TestTablePreview::testAppendObserversSeeAnIntactGrid() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  QTextDocument *doc = sheet->document();
  QTextTable *table = tableOf(doc);
  QVERIFY(table);
  const int rows = table->rows();
  const int columns = table->columns();

  // Both the structural edit and its synchronous formatting notification must
  // expose the complete grid: observing a partial append could lose the edit.
  bool observed = false;
  bool complete = true;
  QObject::connect(doc, &QTextDocument::contentsChanged, sheet, [&]() {
    observed = true;
    QTextTable *live = tableOf(doc);
    if (!live || live->rows() != rows + 1 || live->columns() != columns) {
      complete = false;
    }
  });

  putCaretIn(sheet, rows - 1, columns - 1);
  QTest::keyClick(sheet, Qt::Key_Return);

  QVERIFY(observed);
  QVERIFY(complete);
}

void TestTablePreview::testSelectAllCannotTakeTheTableApart() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  QTextTable *table = tableOf(sheet->document());
  QVERIFY(table);
  const int rows = table->rows();
  const int columns = table->columns();

  putCaretIn(sheet, 1, 1);
  sheet->selectAll();
  QCoreApplication::processEvents();

  // A selection which crosses a cell would take the whole table out of the
  // document on the very next keystroke, and the sheet would be left holding a
  // dangling QTextTable. It is confined to the caret's cell instead.
  const QTextCursor selection = sheet->textCursor();
  QVERIFY(selection.currentTable());
  const QTextTableCell anchorCell = table->cellAt(selection.anchor());
  const QTextTableCell caretCell = table->cellAt(selection.position());
  QVERIFY(anchorCell.isValid());
  QVERIFY(caretCell.isValid());
  QVERIFY(anchorCell == caretCell);

  QTest::keyClicks(sheet, QStringLiteral("X"));

  // The table is intact and only the one cell changed.
  QTextTable *after = tableOf(sheet->document());
  QVERIFY2(after == table, "the table was replaced or removed");
  QCOMPARE(after->rows(), rows);
  QCOMPARE(after->columns(), columns);
  QCOMPARE(cellText(sheet->document(), 1, 1), QStringLiteral("X"));
  QCOMPARE(cellText(sheet->document(), 1, 0), QStringLiteral("*italic*"));
  QCOMPARE(cellText(sheet->document(), 0, 0), QStringLiteral("Left"));
}

void TestTablePreview::testCutAndDeleteStayInsideOneCell() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  QTextTable *table = tableOf(sheet->document());
  QVERIFY(table);
  const int rows = table->rows();
  const int columns = table->columns();

  // Cut and the context menu's Delete never pass through keyPressEvent(), so
  // confining the selection itself is the only gate which covers them.
  putCaretIn(sheet, 1, 1);
  sheet->selectAll();
  sheet->cut();
  QCoreApplication::processEvents();

  QCOMPARE(tableOf(sheet->document()), table);
  QCOMPARE(table->rows(), rows);
  QCOMPARE(table->columns(), columns);
  QCOMPARE(cellText(sheet->document(), 1, 1), QString());
  QCOMPARE(cellText(sheet->document(), 1, 2), QStringLiteral("`code`"));

  putCaretIn(sheet, 1, 2);
  sheet->selectAll();
  QTest::keyClick(sheet, Qt::Key_Delete);
  QCoreApplication::processEvents();

  QCOMPARE(tableOf(sheet->document()), table);
  QCOMPARE(table->rows(), rows);
  QCOMPARE(table->columns(), columns);
  QCOMPARE(cellText(sheet->document(), 1, 2), QString());
  QCOMPARE(cellText(sheet->document(), 0, 0), QStringLiteral("Left"));
}

void TestTablePreview::testWordDeleteShortcutsStayInsideOneCell() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  QTextTable *table = tableOf(sheet->document());
  QVERIFY(table);
  const int rows = table->rows();
  const int columns = table->columns();

  // QWidgetTextControl answers these by building a selection *and* removing it
  // in one call, on its own cursor and with no signal in between - so the
  // clamps, which run either before the base handler or off a cursor signal,
  // never see the cross-cell range they can produce. Ctrl+Delete at the end of
  // the last cell reaches out of the table entirely, and QTextCursor then
  // expands the range to the whole frame.
  putCaretIn(sheet, 1, 2);
  QTest::keyClick(sheet, Qt::Key_Delete, Qt::ControlModifier);
  QCoreApplication::processEvents();

  QVERIFY2(tableOf(sheet->document()) == table, "Ctrl+Delete removed the table");
  QCOMPARE(table->rows(), rows);
  QCOMPARE(table->columns(), columns);
  QCOMPARE(cellText(sheet->document(), 1, 2), QStringLiteral("`code`"));

  // At the start of the first cell, Ctrl+Backspace reaches backwards out of
  // the table.
  QTextCursor toStart = sheet->textCursor();
  toStart.setPosition(table->cellAt(0, 0).firstPosition());
  sheet->setTextCursor(toStart);
  QTest::keyClick(sheet, Qt::Key_Backspace, Qt::ControlModifier);
  QCoreApplication::processEvents();

  QVERIFY2(tableOf(sheet->document()) == table, "Ctrl+Backspace removed the table");
  QCOMPARE(table->rows(), rows);
  QCOMPARE(table->columns(), columns);
  QCOMPARE(cellText(sheet->document(), 0, 0), QStringLiteral("Left"));

  // At a cell boundary, the delete stays in the cell the caret is in.
  putCaretIn(sheet, 1, 0);
  QTest::keyClick(sheet, Qt::Key_Delete, Qt::ControlModifier);
  QCoreApplication::processEvents();

  QCOMPARE(tableOf(sheet->document()), table);
  QCOMPARE(cellText(sheet->document(), 1, 1), QStringLiteral("**bold**"));

  // And inside a cell it still does its job.
  QTextCursor inside = sheet->textCursor();
  inside.setPosition(table->cellAt(1, 1).firstPosition());
  sheet->setTextCursor(inside);
  QTest::keyClick(sheet, Qt::Key_Delete, Qt::ControlModifier);
  QCoreApplication::processEvents();

  QCOMPARE(tableOf(sheet->document()), table);
  QVERIFY2(cellText(sheet->document(), 1, 1).size() < QStringLiteral("**bold**").size(),
           qPrintable(cellText(sheet->document(), 1, 1)));
  QCOMPARE(cellText(sheet->document(), 1, 2), QStringLiteral("`code`"));
}

void TestTablePreview::testPastedTextIsSanitized() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  putCaretIn(sheet, 1, 0, false);
  QTextCursor clear = sheet->textCursor();
  clear.select(QTextCursor::BlockUnderCursor);

  auto pasteInto = [&](const QString &p_payload) {
    putCaretIn(sheet, 1, 0);
    QTextCursor cursor = sheet->textCursor();
    cursor.setPosition(tableOf(sheet->document())->cellAt(1, 0).firstCursorPosition().position(),
                       QTextCursor::KeepAnchor);
    cursor.removeSelectedText();
    sheet->setTextCursor(cursor);

    auto data = new QMimeData();
    data->setText(p_payload);
    QApplication::clipboard()->setMimeData(data);
    sheet->paste();
    QCoreApplication::processEvents();
    return cellText(sheet->document(), 1, 0);
  };

  // A multi-line paste lands as one line, and one run of separators becomes
  // one space.
  QCOMPARE(pasteInto(QStringLiteral("one\ntwo")), QStringLiteral("one two"));
  QCOMPARE(pasteInto(QStringLiteral("one\r\ntwo")), QStringLiteral("one two"));
  QCOMPARE(pasteInto(QStringLiteral("one\n\n\ntwo")), QStringLiteral("one two"));

  // Including the separators QTextCursor::selectedText() itself produces.
  QCOMPARE(pasteInto(QStringLiteral("one") + QChar(0x2028) + QStringLiteral("two")),
           QStringLiteral("one two"));
  QCOMPARE(pasteInto(QStringLiteral("one") + QChar(0x2029) + QStringLiteral("two")),
           QStringLiteral("one two"));

  // A whole pasted table is one line too, so it can still be written back.
  const QString pastedTable = QStringLiteral("| a | b |\n| --- | --- |\n| c | d |");
  const QString landed = pasteInto(pastedTable);
  QVERIFY2(!landed.contains(QLatin1Char('\n')), qPrintable(landed));
  QVERIFY2(!landed.contains(QChar(0x2029)), qPrintable(landed));
  // One cell, one block: the paste added no structure of its own.
  QTextTable *table = tableOf(sheet->document());
  QVERIFY(table);
  QCOMPARE(table->rows(), 2);
  QCOMPARE(table->columns(), 3);
  QCOMPARE(table->cellAt(1, 0).lastCursorPosition().block().blockNumber(),
           table->cellAt(1, 0).firstCursorPosition().block().blockNumber());
}

void TestTablePreview::testPastedRichTextIsFlattened() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  putCaretIn(sheet, 1, 0);
  QTextCursor cursor = sheet->textCursor();
  cursor.setPosition(tableOf(sheet->document())->cellAt(1, 0).firstCursorPosition().position(),
                     QTextCursor::KeepAnchor);
  cursor.removeSelectedText();
  sheet->setTextCursor(cursor);

  auto data = new QMimeData();
  data->setHtml(QStringLiteral("<p><b>one</b></p><p>two</p>"));
  data->setText(QStringLiteral("one\ntwo"));
  QApplication::clipboard()->setMimeData(data);
  sheet->paste();
  QCoreApplication::processEvents();

  // The plain alternative is taken, sanitized, and no structure a table row
  // cannot express reaches the document.
  QCOMPARE(cellText(sheet->document(), 1, 0), QStringLiteral("one two"));
  QCOMPARE(tableOf(sheet->document())->rows(), 2);
}

void TestTablePreview::testCommittedImeSeparatorsAreSanitized() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  QTextTable *table = tableOf(sheet->document());
  QVERIFY(table);
  const int blocks = sheet->document()->blockCount();

  putCaretIn(sheet, 1, 0);

  // An input method commits whatever it composed, which is not filtered by
  // keyPressEvent() and not a MIME payload either.
  QInputMethodEvent event;
  event.setCommitString(QStringLiteral("one\ntwo") + QChar(0x2029) + QStringLiteral("three"));
  QCoreApplication::sendEvent(sheet, &event);
  QCoreApplication::processEvents();

  QCOMPARE(cellText(sheet->document(), 1, 0), QStringLiteral("*italic*one two three"));
  QCOMPARE(sheet->document()->blockCount(), blocks);
  QCOMPARE(tableOf(sheet->document()), table);
}

void TestTablePreview::testImeReplacementRangesStayInsideOneCell() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  QTextTable *table = tableOf(sheet->document());
  QVERIFY(table);
  const int rows = table->rows();
  const int columns = table->columns();

  auto send = [sheet](const QString &p_commit, int p_start, int p_length,
                      const QList<QInputMethodEvent::Attribute> &p_attributes =
                          QList<QInputMethodEvent::Attribute>()) {
    QInputMethodEvent event(QString(), p_attributes);
    event.setCommitString(p_commit, p_start, p_length);
    QCoreApplication::sendEvent(sheet, &event);
    QCoreApplication::processEvents();
  };

  auto tableIsIntact = [&]() {
    return tableOf(sheet->document()) == table && table->rows() == rows &&
           table->columns() == columns;
  };

  auto selectionIsInsideOneCell = [&]() {
    const QTextCursor cursor = sheet->textCursor();
    if (!cursor.hasSelection()) {
      return cursor.currentTable() == table;
    }

    const QTextTableCell anchorCell = table->cellAt(cursor.anchor());
    const QTextTableCell caretCell = table->cellAt(cursor.position());
    return anchorCell.isValid() && caretCell.isValid() && anchorCell == caretCell;
  };

  // An input method resolves its replacement range from the cursor and not
  // from the selection, so the clamp on the selection alone does not bound it.
  // Reaching across the frame boundary is what would delete the table itself.

  // An empty commit string with a replacement length is a deletion, not a
  // preedit.
  putCaretIn(sheet, 1, 1);
  send(QString(), -200, 400);
  QVERIFY2(tableIsIntact(), "an empty-commit deletion took the table apart");
  // Confined to the cell, so it emptied that one and nothing else.
  QCOMPARE(cellText(sheet->document(), 1, 1), QString());
  QCOMPARE(cellText(sheet->document(), 1, 0), QStringLiteral("*italic*"));
  QCOMPARE(cellText(sheet->document(), 1, 2), QStringLiteral("`code`"));
  QCOMPARE(cellText(sheet->document(), 0, 0), QStringLiteral("Left"));

  // A replacement start far before the cell.
  putCaretIn(sheet, 1, 2);
  send(QStringLiteral("Z"), -500, 0);
  QVERIFY2(tableIsIntact(), "a negative replacement start took the table apart");
  QCOMPARE(cellText(sheet->document(), 1, 2), QStringLiteral("Z`code`"));
  QCOMPARE(cellText(sheet->document(), 0, 2), QStringLiteral("Right"));

  // A replacement length far past the end of the cell.
  putCaretIn(sheet, 0, 0);
  QTextCursor toStart = sheet->textCursor();
  toStart.setPosition(table->cellAt(0, 0).firstPosition());
  sheet->setTextCursor(toStart);
  send(QStringLiteral("H"), 0, 500);
  QVERIFY2(tableIsIntact(), "an overlong replacement length took the table apart");
  QCOMPARE(cellText(sheet->document(), 0, 0), QStringLiteral("H"));
  QCOMPARE(cellText(sheet->document(), 0, 1), QStringLiteral("Center"));

  // And a Selection attribute never reaches the base handler at all: it is
  // resolved after the selection has been removed and the commit applied, so
  // no pre-flight check could bound it, and it moves only the anchor - which
  // emits neither cursorPositionChanged() nor selectionChanged().
  putCaretIn(sheet, 1, 0);
  QList<QInputMethodEvent::Attribute> attributes;
  attributes.append(
      QInputMethodEvent::Attribute(QInputMethodEvent::Selection, -400, 800, QVariant()));
  send(QStringLiteral("Y"), 0, 0, attributes);
  QVERIFY2(tableIsIntact(), "an input method selection took the table apart");
  QCOMPARE(cellText(sheet->document(), 1, 0), QStringLiteral("*italic*Y"));
  QVERIFY2(sheet->textCursor().currentTable() == table,
           "an input method selection moved the caret out of the table");
  QVERIFY2(selectionIsInsideOneCell(), "an input method selection crossed a cell");

  // Including on an event which carries no commit and no replacement at all,
  // which is otherwise a pure preedit.
  putCaretIn(sheet, 1, 1);
  send(QString(), 0, 0, attributes);
  QVERIFY2(tableIsIntact(), "a selection-only input method event took the table apart");
  QVERIFY2(selectionIsInsideOneCell(), "a selection-only input method event crossed a cell");

  // A replacement range is resolved against the cursor the base handler is
  // left with *after* it removes the current selection, so clamping against
  // the caret alone would not bound it: with the whole cell selected and the
  // caret at its high end, a negative start would still reach out of it.
  putCaretIn(sheet, 1, 2);
  QTextCursor whole = sheet->textCursor();
  whole.setPosition(table->cellAt(1, 2).firstPosition());
  whole.setPosition(table->cellAt(1, 2).lastPosition(), QTextCursor::KeepAnchor);
  sheet->setTextCursor(whole);
  QVERIFY(sheet->textCursor().hasSelection());
  send(QStringLiteral("W"), -300, 0);
  QVERIFY2(tableIsIntact(), "a replacement over a selection took the table apart");
  QCOMPARE(cellText(sheet->document(), 1, 2), QStringLiteral("W"));
  // Its neighbours are exactly what the earlier cases left them: the first
  // case emptied (1, 1), and the Selection case appended to (1, 0).
  QCOMPARE(cellText(sheet->document(), 1, 1), QString());
  QCOMPARE(cellText(sheet->document(), 1, 0), QStringLiteral("*italic*Y"));
  QCOMPARE(cellText(sheet->document(), 0, 2), QStringLiteral("Right"));
}

void TestTablePreview::testAReadOnlySheetRefusesImeMutations() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  QTextTable *table = tableOf(sheet->document());
  QVERIFY(table);
  const int rows = table->rows();
  const int columns = table->columns();
  const QString before = sheet->document()->toPlainText();

  widget->setReadOnly(true);
  QVERIFY(sheet->isReadOnly());

  // Read-only is not enforced on this path by Qt itself: a read-only QTextEdit
  // keeps Qt::TextSelectableByMouse, and QWidgetTextControl accepts an input
  // method event for a selectable control - and installing a changed preedit
  // removes the current selection before anything else, so stripping the
  // commit alone would still delete cell text.
  const QTextTableCell cell = table->cellAt(1, 1);
  QTextCursor selection = sheet->textCursor();
  selection.setPosition(cell.firstPosition());
  selection.setPosition(cell.lastPosition(), QTextCursor::KeepAnchor);
  sheet->setTextCursor(selection);
  QVERIFY(sheet->textCursor().hasSelection());

  QList<QInputMethodEvent::Attribute> attributes;
  attributes.append(
      QInputMethodEvent::Attribute(QInputMethodEvent::Selection, -400, 800, QVariant()));

  // A commit with an oversized replacement range, plus a cross-cell selection.
  QInputMethodEvent oversized(QStringLiteral("preedit"), attributes);
  oversized.setCommitString(QStringLiteral("X"), -500, 900);
  QCoreApplication::sendEvent(sheet, &oversized);
  QCoreApplication::processEvents();

  QCOMPARE(tableOf(sheet->document()), table);
  QCOMPARE(table->rows(), rows);
  QCOMPARE(table->columns(), columns);
  QCOMPARE(sheet->document()->toPlainText(), before);
  QVERIFY2(sheet->textCursor().hasSelection(), "a read-only sheet lost its selection");

  // And a pure preedit, which is the shape whose selection removal is easiest
  // to miss because it carries no commit at all.
  QInputMethodEvent preedit(QStringLiteral("another preedit"),
                            QList<QInputMethodEvent::Attribute>());
  QCoreApplication::sendEvent(sheet, &preedit);
  QCoreApplication::processEvents();

  QCOMPARE(sheet->document()->toPlainText(), before);
  QVERIFY2(sheet->textCursor().hasSelection(), "a read-only preedit deleted the selection");
  QCOMPARE(cellText(sheet->document(), 1, 1), QStringLiteral("**bold**"));

  // And nothing was left behind for the writable sheet to act on either.
  widget->setReadOnly(false);
  QVERIFY(!sheet->isReadOnly());

  sheet->cut();
  QCoreApplication::processEvents();
  QCOMPARE(tableOf(sheet->document()), table);
  QCOMPARE(table->rows(), rows);
  QCOMPARE(table->columns(), columns);
  QCOMPARE(cellText(sheet->document(), 0, 0), QStringLiteral("Left"));
}

namespace {
// What the text control currently renders as an uncommitted composition.
QString preeditOf(const QTextEdit *p_edit) {
  const QTextBlock block = p_edit->textCursor().block();
  return block.isValid() && block.layout() ? block.layout()->preeditAreaText() : QString();
}

// A real, exposed and activated window, which is what it takes for a widget to
// become the application's focus object - and therefore the receiver
// QInputMethod acts on.
bool giveInputFocus(QWidget *p_window, QWidget *p_target) {
  p_window->show();
  if (!QTest::qWaitForWindowExposed(p_window)) {
    return false;
  }

  p_window->activateWindow();
  p_target->setFocus();
  for (int i = 0; i < 50 && QGuiApplication::focusObject() != p_target; ++i) {
    QTest::qWait(10);
    QCoreApplication::processEvents();
  }

  return QGuiApplication::focusObject() == p_target;
}
} // namespace

void TestTablePreview::testBecomingAViewerCancelsTheComposition() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("Left"), QStringLiteral("Center")});
  cells.append({QStringLiteral("*italic*"), QStringLiteral("**bold**")});

  TablePreviewWidget widget(nullptr, nullptr);
  QVERIFY(widget.setPreview(
      makeTable(cells, {PreviewTableAlignment::None, PreviewTableAlignment::None})));
  widget.resize(600, 200);

  auto sheet = sheetOf(widget);
  QVERIFY(sheet);

  if (!giveInputFocus(&widget, sheet)) {
    QSKIP("the platform did not give the sheet the input focus");
  }

  putCaretIn(sheet, 1, 1);
  const QString before = sheet->document()->toPlainText();

  QInputMethodEvent composing(QStringLiteral("composing"), QList<QInputMethodEvent::Attribute>());
  QCoreApplication::sendEvent(sheet, &composing);
  QCoreApplication::processEvents();
  QCOMPARE(preeditOf(sheet), QStringLiteral("composing"));

  // A viewer refuses every input method event, so the composition has to be
  // cancelled on the way in rather than left rendered over it forever.
  widget.setReadOnly(true);
  QVERIFY(sheet->isReadOnly());
  QCOMPARE(preeditOf(sheet), QString());
  // Cancelling is not deleting: nothing committed, nothing lost.
  QCOMPARE(sheet->document()->toPlainText(), before);
  QVERIFY(sheet->textCursor().currentTable());

  // And a fresh composition works once the sheet is writable again.
  widget.setReadOnly(false);
  QVERIFY(!sheet->isReadOnly());

  QInputMethodEvent again(QStringLiteral("again"), QList<QInputMethodEvent::Attribute>());
  QCoreApplication::sendEvent(sheet, &again);
  QCoreApplication::processEvents();
  QCOMPARE(preeditOf(sheet), QStringLiteral("again"));

  QInputMethodEvent commit;
  commit.setCommitString(QStringLiteral("!"));
  QCoreApplication::sendEvent(sheet, &commit);
  QCoreApplication::processEvents();
  QCOMPARE(cellText(sheet->document(), 1, 1), QStringLiteral("**bold**!"));
}

void TestTablePreview::testABackgroundSheetLeavesTheFocusedCompositionAlone() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("Left"), QStringLiteral("Center")});
  cells.append({QStringLiteral("*italic*"), QStringLiteral("**bold**")});

  // Never shown, so it certainly does not own the input focus.
  TablePreviewWidget widget(nullptr, nullptr);
  QVERIFY(widget.setPreview(
      makeTable(cells, {PreviewTableAlignment::None, PreviewTableAlignment::None})));
  QVERIFY(sheetOf(widget));

  // Another widget owns the focus and is composing in it.
  QTextEdit other;
  other.resize(300, 100);
  other.setPlainText(QStringLiteral("elsewhere"));
  if (!giveInputFocus(&other, &other)) {
    QSKIP("the platform did not give the other widget the input focus");
  }

  QInputMethodEvent composing(QStringLiteral("composing"), QList<QInputMethodEvent::Attribute>());
  QCoreApplication::sendEvent(&other, &composing);
  QCoreApplication::processEvents();
  QCOMPARE(preeditOf(&other), QStringLiteral("composing"));

  // QInputMethod has no receiver - it acts on the application's focus object -
  // so a background sheet becoming a viewer must not reach for it. A sheet is
  // revoked on every preview rebuild, so this is not a rare shape.
  //
  // Necessary rather than sufficient: a synthetic preedit does not put the
  // platform input context into a composing state, so an unscoped reset()
  // would have nothing to cancel here either. What this pins down is that the
  // transition leaves another widget's state alone.
  widget.setReadOnly(true);
  QCoreApplication::processEvents();

  QCOMPARE(preeditOf(&other), QStringLiteral("composing"));
  QCOMPARE(other.toPlainText(), QStringLiteral("elsewhere"));

  // The same applies to a flush, which reaches the input method through
  // commitPreedit(): the host flushes every sheet it removes, and most of
  // those are not the focused one.
  widget.setReadOnly(false);
  widget.flushNow();
  widget.revokeAuthority();
  QCoreApplication::processEvents();

  QCOMPARE(preeditOf(&other), QStringLiteral("composing"));
  QCOMPARE(other.toPlainText(), QStringLiteral("elsewhere"));
}

void TestTablePreview::testASeparatorOnlyImeCommitKeepsTheSelection() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  QTextTable *table = tableOf(sheet->document());
  QVERIFY(table);

  // Select the whole cell, then commit a composition which is nothing but line
  // separators. A cell cannot hold one, so the payload is refused - and
  // refusing it must not delete what was selected, exactly as refusing the
  // same paste does not.
  const QTextTableCell cell = table->cellAt(1, 1);
  QTextCursor selection = sheet->textCursor();
  selection.setPosition(cell.firstPosition());
  selection.setPosition(cell.lastPosition(), QTextCursor::KeepAnchor);
  sheet->setTextCursor(selection);
  QVERIFY(sheet->textCursor().hasSelection());

  QInputMethodEvent event;
  event.setCommitString(QStringLiteral("\n\r\n") + QChar(0x2029));
  QCoreApplication::sendEvent(sheet, &event);
  QCoreApplication::processEvents();

  QCOMPARE(cellText(sheet->document(), 1, 1), QStringLiteral("**bold**"));
  QVERIFY2(sheet->textCursor().hasSelection(), "the refused commit dropped the selection");
  QCOMPARE(tableOf(sheet->document()), table);
}

// The host calls this when the focus goes back to the text editor: the
// selection has to collapse onto the caret, without the caret moving and
// without the document changing.
void TestTablePreview::testClearSelectionCollapsesOntoTheCaret() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  QTextTable *table = tableOf(sheet->document());
  QVERIFY(table);

  const QTextTableCell cell = table->cellAt(1, 1);
  QTextCursor selection = sheet->textCursor();
  selection.setPosition(cell.firstPosition());
  selection.setPosition(cell.lastPosition(), QTextCursor::KeepAnchor);
  sheet->setTextCursor(selection);
  QVERIFY(sheet->textCursor().hasSelection());

  const int caret = sheet->textCursor().position();
  const QString before = sheet->document()->toPlainText();

  widget->clearSelection();

  QVERIFY2(!sheet->textCursor().hasSelection(), "the selection survived");
  QCOMPARE(sheet->textCursor().position(), caret);
  QCOMPARE(sheet->document()->toPlainText(), before);
  QCOMPARE(tableOf(sheet->document()), table);
}

void TestTablePreview::testClearSelectionIsANoOpWithoutASelection() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  putCaretIn(sheet, 1, 0);
  const int caret = sheet->textCursor().position();
  const QString before = sheet->document()->toPlainText();

  widget->clearSelection();

  QVERIFY(!sheet->textCursor().hasSelection());
  QCOMPARE(sheet->textCursor().position(), caret);
  QCOMPARE(sheet->document()->toPlainText(), before);
}

void TestTablePreview::testAPurelySeparatorPayloadIsRefused() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  putCaretIn(sheet, 1, 0);
  const QString before = cellText(sheet->document(), 1, 0);

  auto data = new QMimeData();
  data->setText(QStringLiteral("\n\r\n") + QChar(0x2029));
  QApplication::clipboard()->setMimeData(data);
  sheet->paste();
  QCoreApplication::processEvents();

  // Nothing a cell could keep, so nothing is inserted - not even the space a
  // sanitized run would have become.
  QCOMPARE(cellText(sheet->document(), 1, 0), before);
}

void TestTablePreview::testDroppedTextGoesThroughTheSameValidator() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  putCaretIn(sheet, 1, 0);
  QTextCursor cursor = sheet->textCursor();
  cursor.setPosition(tableOf(sheet->document())->cellAt(1, 0).firstCursorPosition().position(),
                     QTextCursor::KeepAnchor);
  cursor.removeSelectedText();
  sheet->setTextCursor(cursor);

  const QRect cell = cellRect(sheet, 1, 0);
  const QPointF pos = QPointF(cell.center());

  QMimeData data;
  data.setText(QStringLiteral("one\ntwo"));

  QDragEnterEvent enter(pos.toPoint(), Qt::CopyAction, &data, Qt::LeftButton, Qt::NoModifier);
  QCoreApplication::sendEvent(sheet->viewport(), &enter);
  QDragMoveEvent move(pos.toPoint(), Qt::CopyAction, &data, Qt::LeftButton, Qt::NoModifier);
  QCoreApplication::sendEvent(sheet->viewport(), &move);
  QDropEvent drop(pos, Qt::CopyAction, &data, Qt::LeftButton, Qt::NoModifier);
  QCoreApplication::sendEvent(sheet->viewport(), &drop);
  QCoreApplication::processEvents();

  // A drop routes through the very same validator as a paste, so it cannot
  // smuggle a separator past it either.
  QVERIFY2(!cellText(sheet->document(), 1, 0).contains(QLatin1Char('\n')),
           qPrintable(cellText(sheet->document(), 1, 0)));
  QCOMPARE(tableOf(sheet->document())->rows(), 2);
}

// ---------------------------------------------------------------------------
// Commit machine
// ---------------------------------------------------------------------------

void TestTablePreview::testDebouncedCommit() {
  SheetHarness harness(makeCommittableTable());
  auto sheet = harness.sheet();
  QVERIFY(sheet);

  typeInto(sheet, 1, 0, QStringLiteral("1"));
  typeInto(sheet, 1, 0, QStringLiteral("2"));
  typeInto(sheet, 1, 0, QStringLiteral("3"));

  // Still inside the idle window: a burst of keystrokes must not become a
  // burst of document replacements.
  QTest::qWait(TablePreviewWidget::c_commitDebounceMs / 4);
  QCoreApplication::processEvents();
  QCOMPARE(harness.requestCount(), 0);

  waitForCommit();
  QCOMPARE(harness.requestCount(), 1);
  QVERIFY2(harness.lastRequest().contains(QStringLiteral("a123")),
           qPrintable(harness.lastRequest()));

  // And nothing further is owed.
  waitForCommit();
  QCOMPARE(harness.requestCount(), 1);
}

void TestTablePreview::testCellLeaveFlushesImmediately() {
  SheetHarness harness(makeCommittableTable());
  auto sheet = harness.sheet();
  QVERIFY(sheet);

  typeInto(sheet, 1, 0, QStringLiteral("!"));
  QCOMPARE(harness.requestCount(), 0);

  // Leaving the cell is a finished edit, so it does not wait for the idle
  // window.
  putCaretIn(sheet, 1, 1);
  QCoreApplication::processEvents();
  QCOMPARE(harness.requestCount(), 1);
  QVERIFY(harness.lastRequest().contains(QStringLiteral("a!")));
}

void TestTablePreview::testEnterAppendedRowIsCommitted() {
  SheetHarness harness(makeCommittableTable());
  auto sheet = harness.sheet();
  QVERIFY(sheet);

  QTextTable *table = tableOf(sheet->document());
  QVERIFY(table);
  const int rows = table->rows();
  const int columns = table->columns();

  putCaretIn(sheet, rows - 1, columns - 1);
  QTest::keyClick(sheet, Qt::Key_Return);
  QCoreApplication::processEvents();

  // Moving into the new row leaves the cell the user was in, and a finished
  // cell does not wait for the idle window.
  QCOMPARE(harness.requestCount(), 1);

  const QStringList lines = harness.lastRequest().split(QLatin1Char('\n'));
  // The header, the delimiter row, the original body row and exactly one new
  // one - whose prefix has to be there, or the serializer would have returned
  // an empty string and the sheet would have been reset from source.
  QCOMPARE(lines.size(), rows + 2);
  QCOMPARE(lines.last(), QStringLiteral("|  |  |"));

  // And nothing further is owed: the append is one edit, not two.
  waitForCommit();
  QCOMPARE(harness.requestCount(), 1);
}

void TestTablePreview::testFocusOutFlushesImmediately() {
  SheetHarness harness(makeCommittableTable());
  auto sheet = harness.sheet();
  QVERIFY(sheet);

  showOffScreen(*harness.widget(), 600);
  sheet->setFocus();
  typeInto(sheet, 1, 0, QStringLiteral("?"));
  QCOMPARE(harness.requestCount(), 0);

  QFocusEvent out(QEvent::FocusOut);
  QCoreApplication::sendEvent(sheet, &out);
  QCoreApplication::processEvents();

  QCOMPARE(harness.requestCount(), 1);
  QVERIFY(harness.lastRequest().contains(QStringLiteral("a?")));
}

void TestTablePreview::testAFocusEscapeFlushesImmediately() {
  SheetHarness harness(makeCommittableTable());
  auto sheet = harness.sheet();
  QVERIFY(sheet);

  showOffScreen(*harness.widget(), 600);
  typeInto(sheet, 1, 0, QStringLiteral("*"));
  QCOMPARE(harness.requestCount(), 0);

  // Driven by an edge arrow rather than Escape (decision D3), but the contract
  // is unchanged: handing the caret back is a visible end of the edit, so it
  // does not wait for the debounce.
  putCaretIn(sheet, 1, 0);
  QTest::keyClick(sheet, Qt::Key_Down);
  QCoreApplication::processEvents();

  QCOMPARE(harness.requestCount(), 1);
  QVERIFY(harness.lastRequest().contains(QStringLiteral("a*")));
}

void TestTablePreview::testEchoOfACommitKeepsANewerEdit() {
  SheetHarness harness(makeCommittableTable());
  auto sheet = harness.sheet();
  QVERIFY(sheet);

  // Commit A.
  typeInto(sheet, 1, 0, QStringLiteral("A"));
  waitForCommit();
  QCOMPARE(harness.requestCount(), 1);
  const QString committedA = harness.lastRequest();

  // Type B into the same cell before A's parse echo arrives.
  typeInto(sheet, 1, 0, QStringLiteral("B"));
  const int caret = sheet->textCursor().position();
  QCOMPARE(cellText(sheet->document(), 1, 0), QStringLiteral("aAB"));

  // The echo of A. It matches neither the bound source nor what the document
  // would serialize to right now, so without the committed-Markdown baseline
  // the sheet would rebuild from A and destroy both B and the caret.
  auto echo = parseCanonical(committedA, 1);
  QVERIFY(echo);
  QVERIFY(harness.deliver(echo));

  QCOMPARE(cellText(sheet->document(), 1, 0), QStringLiteral("aAB"));
  QCOMPARE(sheet->textCursor().position(), caret);

  // And B is not stranded: the debounce is re-armed, so A+B is committed next.
  waitForCommit();
  QCOMPARE(harness.requestCount(), 2);
  QVERIFY2(harness.lastRequest().contains(QStringLiteral("aAB")),
           qPrintable(harness.lastRequest()));
}

void TestTablePreview::testARevertToThePreCommitSourceIsHonoured() {
  SheetHarness harness(makeCommittableTable());
  auto sheet = harness.sheet();
  QVERIFY(sheet);

  const QString original = harness.boundSource();
  QVERIFY(!original.isEmpty());

  // Commit an edit, the way the undo relay does before it hands the editor its
  // undo.
  typeInto(sheet, 1, 0, QStringLiteral("A"));
  waitForCommit();
  QCOMPARE(harness.requestCount(), 1);
  QCOMPARE(cellText(sheet->document(), 1, 0), QStringLiteral("aA"));

  // The editor then undoes it, so the next parse generation delivers exactly
  // the pre-commit source again. The sheet's cached snapshot must not still be
  // describing that same source, or this authoritative revert looks like an
  // unchanged snapshot and the sheet keeps rendering the committed table over
  // a document which no longer holds it.
  auto reverted = parseCanonical(original, 1);
  QVERIFY(reverted);
  QVERIFY(harness.deliver(reverted));

  QCOMPARE(cellText(sheet->document(), 1, 0), QStringLiteral("a"));

  // And the sheet is settled: nothing is owed, so it does not immediately
  // write the reverted edit back.
  waitForCommit();
  QCOMPARE(harness.requestCount(), 1);
}

void TestTablePreview::testRejectionMakesTheSheetReadOnly() {
  SheetHarness harness(makeCommittableTable());
  auto sheet = harness.sheet();
  QVERIFY(sheet);

  harness.setNextStatus(PreviewReplacementResult::SourceMismatch);
  typeInto(sheet, 1, 0, QStringLiteral("X"));
  waitForCommit();

  QCOMPARE(harness.requestCount(), 1);
  // External source always wins: the sheet stops presenting itself as the
  // truth and waits for an authoritative snapshot, rather than restoring stale
  // values over it.
  QVERIFY(sheet->isReadOnly());
  QCOMPARE(cellText(sheet->document(), 1, 0), QStringLiteral("aX"));

  // The next snapshot restores it.
  harness.setNextStatus(PreviewReplacementResult::Accepted);
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("h1"), QStringLiteral("h2")});
  cells.append({QStringLiteral("z"), QStringLiteral("b")});
  QVERIFY(harness.deliver(
      makeSnapshot(cells, {PreviewTableAlignment::None, PreviewTableAlignment::None})));
  QVERIFY(!sheet->isReadOnly());
  QCOMPARE(cellText(sheet->document(), 1, 0), QStringLiteral("z"));
}

void TestTablePreview::testAnUntouchedDocumentDiscardsTheEdit() {
  SheetHarness harness(makeCommittableTable());
  auto sheet = harness.sheet();
  QVERIFY(sheet);

  harness.setNextStatus(PreviewReplacementResult::ParseFailure);
  typeInto(sheet, 1, 0, QStringLiteral("X"));
  waitForCommit();

  QCOMPARE(harness.requestCount(), 1);
  // The document was not touched, so the bound snapshot is still the source of
  // truth and the edit is discarded rather than left on screen.
  QCOMPARE(cellText(sheet->document(), 1, 0), QStringLiteral("a"));
  QVERIFY(!sheet->isReadOnly());
}

void TestTablePreview::testUndoUnwindsTheRingBeforeItReachesTheEditor() {
  SheetHarness harness(makeCommittableTable());
  auto sheet = harness.sheet();
  QVERIFY(sheet);
  showOffScreen(*harness.widget(), 600);

  QSignalSpy undoSpy(harness.widget(), &TablePreviewWidget::undoRequested);

  // Decision D2: the sheet owns a cell-text snapshot ring, and Ctrl+Z spends
  // that first. The typing is one step, so this undoes it locally and the
  // editor's own stack is not touched at all.
  typeInto(sheet, 1, 0, QStringLiteral("U"));
  QCOMPARE(cellText(sheet->document(), 1, 0), QStringLiteral("aU"));
  QCOMPARE(harness.requestCount(), 0);

  QTest::keyClick(sheet, Qt::Key_Z, Qt::ControlModifier);
  QCoreApplication::processEvents();

  QCOMPARE(cellText(sheet->document(), 1, 0), QStringLiteral("a"));
  QCOMPARE(undoSpy.count(), 0);

  // The replay put the cell back where the bound source had it, so the flush
  // finds nothing to write and the editor never sees a commit either.
  waitForCommit();
  QCOMPARE(harness.requestCount(), 0);

  // The ring is empty now, so the next Ctrl+Z is the editor's - and nothing is
  // owed, so it goes straight through.
  QTest::keyClick(sheet, Qt::Key_Z, Qt::ControlModifier);
  QCoreApplication::processEvents();
  QCOMPARE(harness.requestCount(), 0);
  QCOMPARE(undoSpy.count(), 1);

  // With a committed edit outstanding the relay still flushes first: forwarding
  // straight through would undo an unrelated earlier operation, and the pending
  // table edit would then be committed on top of whatever the undo restored.
  typeInto(sheet, 1, 1, QStringLiteral("V"));
  waitForCommit();
  QCOMPARE(harness.requestCount(), 1);

  // A successful commit clears the ring - a snapshot may never outlive the
  // source generation it was taken against - so this one relays too.
  QTest::keyClick(sheet, Qt::Key_Z, Qt::ControlModifier);
  QCoreApplication::processEvents();
  QCOMPARE(harness.requestCount(), 1);
  QCOMPARE(undoSpy.count(), 2);
}

void TestTablePreview::testTypingAfterACommitIsStillUndoable() {
  SheetHarness harness(makeCommittableTable());
  auto sheet = harness.sheet();
  QVERIFY(sheet);
  showOffScreen(*harness.widget(), 600);

  QSignalSpy undoSpy(harness.widget(), &TablePreviewWidget::undoRequested);

  // An accepted commit drops the ring - a cell snapshot may not outlive the
  // source generation it was taken against. What it must NOT drop is the
  // BASELINE: ordinary typing takes no checkpoint of its own, so a clear which
  // left none would make the very next edit unrecoverable, with the next
  // checkpoint recording the already-mutated cell as the state to go back to.
  typeInto(sheet, 1, 0, QStringLiteral("A"));
  waitForCommit();
  QCOMPARE(harness.requestCount(), 1);
  QCOMPARE(cellText(sheet->document(), 1, 0), QStringLiteral("aA"));

  // Typed into the same cell, without the caret ever leaving it.
  QTextCursor cursor = sheet->textCursor();
  cursor.insertText(QStringLiteral("B"));
  QCOMPARE(cellText(sheet->document(), 1, 0), QStringLiteral("aAB"));

  QTest::keyClick(sheet, Qt::Key_Z, Qt::ControlModifier);
  QCoreApplication::processEvents();

  QCOMPARE(cellText(sheet->document(), 1, 0), QStringLiteral("aA"));
  QCOMPARE(undoSpy.count(), 0);
}

void TestTablePreview::testRedoIsDroppedWhileDirty() {
  SheetHarness harness(makeCommittableTable());
  auto sheet = harness.sheet();
  QVERIFY(sheet);
  showOffScreen(*harness.widget(), 600);

  QSignalSpy redoSpy(harness.widget(), &TablePreviewWidget::redoRequested);

  // Ctrl+Shift+Z rather than Ctrl+Y: both are bound to QKeySequence::Redo on
  // Windows and on X11, but only this one is bound on every platform.
  const Qt::KeyboardModifiers redo = Qt::ControlModifier | Qt::ShiftModifier;

  // Nothing pending: the redo is the editor's.
  QTest::keyClick(sheet, Qt::Key_Z, redo);
  QCoreApplication::processEvents();
  QCOMPARE(redoSpy.count(), 1);

  // A pending edit necessarily clears the editor's redo stack when it is
  // flushed, so there is nothing left to redo afterwards.
  typeInto(sheet, 1, 0, QStringLiteral("R"));
  QTest::keyClick(sheet, Qt::Key_Z, redo);
  QCoreApplication::processEvents();

  QCOMPARE(harness.requestCount(), 1);
  QCOMPARE(redoSpy.count(), 1);
}

void TestTablePreview::testCommittedImeInputReachesTheFlush() {
  SheetHarness harness(makeCommittableTable());
  auto sheet = harness.sheet();
  QVERIFY(sheet);
  showOffScreen(*harness.widget(), 600);

  putCaretIn(sheet, 1, 0);

  QInputMethodEvent event;
  event.setCommitString(QStringLiteral("\u3042"));
  QCoreApplication::sendEvent(sheet, &event);
  QCoreApplication::processEvents();

  QCOMPARE(cellText(sheet->document(), 1, 0), QStringLiteral("a\u3042"));

  waitForCommit();
  QCOMPARE(harness.requestCount(), 1);
  QVERIFY2(harness.lastRequest().contains(QStringLiteral("a\u3042")),
           qPrintable(harness.lastRequest()));
}

void TestTablePreview::testAnActiveCompositionSurvivesTheRemovalFlush() {
  SheetHarness harness(makeCommittableTable());
  auto sheet = harness.sheet();
  QVERIFY(sheet);
  showOffScreen(*harness.widget(), 600);
  sheet->setFocus();

  putCaretIn(sheet, 1, 0);

  // A preedit is not in the document yet, so it has not advanced the edit
  // generation either. That is why the flush commits the composition *before*
  // it tests the generation: testing first would report a composing sheet as
  // clean, and the host's pre-removal protocol would revoke its authority and
  // lose it.
  //
  // Whether QInputMethod::commit() actually produces the commit event is a
  // platform input context concern, and the offscreen platform has none, so
  // what is exercised here is the rest of the path: a composition which has
  // reached the document through the platform's own commit event is still
  // owed a write-back at removal time, and the flush issues it.
  QList<QInputMethodEvent::Attribute> attributes;
  attributes.append(QInputMethodEvent::Attribute(QInputMethodEvent::Cursor, 2, 1, QVariant()));
  QInputMethodEvent preedit(QStringLiteral("\u3042\u3044"), attributes);
  QCoreApplication::sendEvent(sheet, &preedit);
  QCoreApplication::processEvents();
  QCOMPARE(harness.requestCount(), 0);

  QInputMethodEvent commit;
  commit.setCommitString(QStringLiteral("\u3042\u3044"));
  QCoreApplication::sendEvent(sheet, &commit);
  // Still inside the idle window.
  QCOMPARE(harness.requestCount(), 0);

  harness.widget()->flushNow();
  harness.widget()->revokeAuthority();

  QCOMPARE(harness.requestCount(), 1);
  QVERIFY2(harness.lastRequest().contains(QStringLiteral("a\u3042\u3044")),
           qPrintable(harness.lastRequest()));
}

void TestTablePreview::testRevokedAuthoritySilencesEveryCommit() {
  SheetHarness harness(makeCommittableTable());
  auto sheet = harness.sheet();
  QVERIFY(sheet);
  showOffScreen(*harness.widget(), 600);
  sheet->setFocus();

  typeInto(sheet, 1, 0, QStringLiteral("Q"));
  QCOMPARE(harness.requestCount(), 0);

  // The host is about to drop the identity: it flushes first, and everything
  // afterwards - a late timeout, the hide, the focus-out, the deferred
  // deletion - has to be a no-op, because the context and the anchor are no
  // longer authoritative.
  harness.widget()->flushNow();
  QCOMPARE(harness.requestCount(), 1);

  harness.widget()->revokeAuthority();
  QVERIFY(sheet->isReadOnly());

  typeInto(sheet, 1, 1, QStringLiteral("Z"));
  harness.widget()->hide();
  QFocusEvent out(QEvent::FocusOut);
  QCoreApplication::sendEvent(sheet, &out);
  waitForCommit();

  QCOMPARE(harness.requestCount(), 1);
}

// ---------------------------------------------------------------------------
// Row and column operations
// ---------------------------------------------------------------------------

namespace {
// A two by two document with the given alignments, built straight rather than
// through a widget: the invariants a structural change can break - the per-row
// prefix vector, the alignment vector and the declared column count - are only
// observable here, and breaking any of them makes toMarkdown() empty, which
// the commit machinery reads as a rejection and answers by throwing the edit
// away.
void buildDocument(TablePreviewDocument &p_document,
                   const QVector<PreviewTableAlignment> &p_alignments) {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("h1"), QStringLiteral("h2")});
  cells.append({QStringLiteral("a"), QStringLiteral("b")});
  p_document.setTable(makeTable(cells, p_alignments));
}

QVector<QTextLength> constraintsOf(const TablePreviewDocument &p_document) {
  return p_document.table()->format().toTableFormat().columnWidthConstraints();
}

QAction *actionNamed(QMenu *p_menu, const char *p_name) {
  return p_menu->findChild<QAction *>(QString::fromLatin1(p_name));
}

// The menu the sheet would show for a right click in one cell.
QMenu *menuForCell(TablePreviewSheet *p_sheet, int p_row, int p_column) {
  putCaretIn(p_sheet, p_row, p_column, false);
  return p_sheet->createContextMenu(cellRect(p_sheet, p_row, p_column).center());
}

// Deliver a real right click. The handler shows the menu with exec(), which
// spins its own event loop, so the popup is closed from a timer running inside
// it - the point of the test is what the handler does to the caret before the
// menu is up, not the menu itself.
void sendContextMenu(TablePreviewSheet *p_sheet, const QPoint &p_viewportPos) {
  QTimer closer;
  closer.setInterval(5);
  int attempts = 0;
  QObject::connect(&closer, &QTimer::timeout, [&closer, &attempts]() {
    if (QWidget *popup = QApplication::activePopupWidget()) {
      popup->close();
      closer.stop();
      return;
    }

    if (++attempts > 400) {
      closer.stop();
    }
  });
  closer.start();

  QContextMenuEvent event(QContextMenuEvent::Mouse, p_viewportPos,
                          p_sheet->viewport()->mapToGlobal(p_viewportPos));
  // To the viewport, which is where a real right click lands: the scroll area
  // forwards it to the sheet itself.
  QCoreApplication::sendEvent(p_sheet->viewport(), &event);
  closer.stop();
}
} // namespace

void TestTablePreview::testInsertRowKeepsThePrefixes() {
  TablePreviewDocument document;
  buildDocument(document, {PreviewTableAlignment::None, PreviewTableAlignment::Right});

  // Every state a change observer can see is the completed one: the row, its
  // prefix and its formats are one edit block.
  int changes = 0;
  bool complete = true;
  QObject::connect(
      document.document(), &QTextDocument::contentsChanged, document.document(), [&]() {
        ++changes;
        if (document.rowCount() != document.table()->rows() || document.toMarkdown().isEmpty()) {
          complete = false;
        }
      });

  QVERIFY(document.canInsertRow());
  QVERIFY(document.insertRow(1));

  QCOMPARE(changes, 1);
  QVERIFY(complete);
  QCOMPARE(document.rowCount(), 3);
  QCOMPARE(document.table()->rows(), 3);

  // The empty row is between the header and the old body row, and the round
  // trip proves the prefix vector kept one entry per row.
  QCOMPARE(document.toMarkdown(), QStringLiteral("| h1 | h2 |\n"
                                                 "| --- | ---: |\n"
                                                 "|  |  |\n"
                                                 "| a | b |"));

  // A new row carries no per-cell format of its own, so the column's
  // alignment is the thing most likely to be missing from it.
  QCOMPARE(document.table()->cellAt(1, 1).firstCursorPosition().blockFormat().alignment(),
           Qt::Alignment(Qt::AlignRight));
  // And the header weight must not leak down into a body row.
  QVERIFY(document.table()->cellAt(1, 0).firstCursorPosition().blockCharFormat().fontWeight() !=
          QFont::Bold);
}

void TestTablePreview::testRemoveRowKeepsThePrefixes() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("h1"), QStringLiteral("h2")});
  cells.append({QStringLiteral("a"), QStringLiteral("b")});
  cells.append({QStringLiteral("c"), QStringLiteral("d")});

  TablePreviewDocument document;
  document.setTable(makeTable(cells, {PreviewTableAlignment::None, PreviewTableAlignment::None}));

  int changes = 0;
  QObject::connect(document.document(), &QTextDocument::contentsChanged, document.document(),
                   [&]() { ++changes; });

  QVERIFY(document.canDeleteRow(1));
  QVERIFY(document.removeRow(1));

  QCOMPARE(changes, 1);
  QCOMPARE(document.rowCount(), 2);
  QCOMPARE(document.toMarkdown(), QStringLiteral("| h1 | h2 |\n"
                                                 "| --- | --- |\n"
                                                 "| c | d |"));

  // Down to the header alone, which is a legal table - and the last row which
  // may go.
  QVERIFY(document.removeRow(1));
  QCOMPARE(document.rowCount(), 1);
  QVERIFY(!document.canDeleteRow(0));
  QVERIFY(!document.removeRow(0));
  QCOMPARE(document.toMarkdown(), QStringLiteral("| h1 | h2 |\n"
                                                 "| --- | --- |"));
}

void TestTablePreview::testInsertColumnKeepsTheAlignmentsAndTheDeclaredWidth() {
  TablePreviewDocument document;
  buildDocument(document, {PreviewTableAlignment::None, PreviewTableAlignment::Right});

  QVERIFY(document.canInsertColumn());
  QVERIFY(document.insertColumn(1));

  QCOMPARE(document.columnCount(), 3);
  // The declared width has to move with the column: a stale one makes
  // isRoundTrippable() refuse, toMarkdown() empty and flushPendingCommit()
  // restore the source, so the column would vanish at commit time rather than
  // be refused visibly.
  QVERIFY(document.isRoundTrippable());
  const QString markdown = document.toMarkdown();
  QVERIFY(!markdown.isEmpty());
  QCOMPARE(markdown, QStringLiteral("| h1 |  | h2 |\n"
                                    "| --- | --- | ---: |\n"
                                    "| a |  | b |"));

  // The alignment moved with the column it belongs to rather than staying on
  // the index it used to sit at.
  QCOMPARE(document.columnAlignment(1), PreviewTableAlignment::None);
  QCOMPARE(document.columnAlignment(2), PreviewTableAlignment::Right);
  QCOMPARE(document.table()->cellAt(1, 2).firstCursorPosition().blockFormat().alignment(),
           Qt::Alignment(Qt::AlignRight));
  QCOMPARE(document.table()->cellAt(1, 1).firstCursorPosition().blockFormat().alignment(),
           Qt::Alignment(Qt::AlignLeft));
  // The header weight follows the shifted cells too.
  QCOMPARE(document.table()->cellAt(0, 1).firstCursorPosition().blockCharFormat().fontWeight(),
           int(QFont::Bold));
}

void TestTablePreview::testRemoveColumnKeepsTheAlignmentsAndTheDeclaredWidth() {
  TablePreviewDocument document;
  buildDocument(document, {PreviewTableAlignment::Center, PreviewTableAlignment::Right});

  QVERIFY(document.canDeleteColumn(0));
  QVERIFY(document.removeColumn(0));

  QCOMPARE(document.columnCount(), 1);
  QVERIFY(document.isRoundTrippable());
  QCOMPARE(document.toMarkdown(), QStringLiteral("| h2 |\n"
                                                 "| ---: |\n"
                                                 "| b |"));
  QCOMPARE(document.columnAlignment(0), PreviewTableAlignment::Right);

  // The last column may not go.
  QVERIFY(!document.canDeleteColumn(0));
  QVERIFY(!document.removeColumn(0));
  QCOMPARE(document.columnCount(), 1);
}

void TestTablePreview::testColumnConstraintsFollowTheColumnCount() {
  TablePreviewDocument document;
  buildDocument(document, {PreviewTableAlignment::None, PreviewTableAlignment::None});

  auto verify = [&](int p_expected) {
    const QVector<QTextLength> constraints = constraintsOf(document);
    QCOMPARE(constraints.size(), p_expected);
    for (const auto &length : constraints) {
      // VariableLength is what makes Qt's table layout share the band out by
      // content, which is the whole column-width policy of the sheet.
      QCOMPARE(length.type(), QTextLength::VariableLength);
    }
  };

  verify(2);
  QVERIFY(document.insertColumn(2));
  verify(3);
  QVERIFY(document.removeColumn(0));
  verify(2);
}

void TestTablePreview::testStructuralRefusalsChangeNothing() {
  TablePreviewDocument document;
  buildDocument(document, {PreviewTableAlignment::None, PreviewTableAlignment::None});

  const QString before = document.toMarkdown();
  QVERIFY(!before.isEmpty());

  int changes = 0;
  QObject::connect(document.document(), &QTextDocument::contentsChanged, document.document(),
                   [&]() { ++changes; });

  // Row 0 is the header, not an ordinary row: neither inserting above it nor
  // removing it has a meaning which keeps the prefixes the host re-validates.
  QVERIFY(!document.insertRow(0));
  QVERIFY(!document.removeRow(0));
  QVERIFY(!document.insertRow(-1));
  QVERIFY(!document.removeRow(-1));
  // Past the end: QTextTable clamps silently while QVector::insert() asserts,
  // so both are refused before either is reached.
  QVERIFY(!document.insertRow(document.rowCount() + 1));
  QVERIFY(!document.removeRow(document.rowCount()));
  QVERIFY(!document.insertColumn(-1));
  QVERIFY(!document.insertColumn(document.columnCount() + 1));
  QVERIFY(!document.removeColumn(-1));
  QVERIFY(!document.removeColumn(document.columnCount()));
  QVERIFY(!document.setColumnAlignment(-1, PreviewTableAlignment::Left));
  QVERIFY(!document.setColumnAlignment(document.columnCount(), PreviewTableAlignment::Left));
  // Unchanged, so no commit is armed for it.
  QVERIFY(!document.setColumnAlignment(0, PreviewTableAlignment::None));

  QCOMPARE(changes, 0);
  QCOMPARE(document.rowCount(), 2);
  QCOMPARE(document.columnCount(), 2);
  QCOMPARE(document.toMarkdown(), before);

  // A one-row table keeps its row and a one-column table keeps its column.
  TablePreviewDocument minimal;
  QVector<QVector<QString>> single;
  single.append({QStringLiteral("only")});
  minimal.setTable(makeTable(single, {PreviewTableAlignment::None}));
  QVERIFY(!minimal.removeRow(0));
  QVERIFY(!minimal.removeColumn(0));
  QCOMPARE(minimal.rowCount(), 1);
  QCOMPARE(minimal.columnCount(), 1);
}

void TestTablePreview::testStructuralBoundsAreEnforced() {
  // Exactly at the cell bound: one more row is one more full row of cells.
  const int rows = TablePreviewDocument::c_maxCells / 2;
  QVector<QVector<QString>> cells;
  for (int r = 0; r < rows; ++r) {
    cells.append({QStringLiteral("a"), QStringLiteral("b")});
  }

  TablePreviewDocument atCellBound;
  atCellBound.setTable(
      makeTable(cells, {PreviewTableAlignment::None, PreviewTableAlignment::None}));
  QCOMPARE(atCellBound.rowCount(), rows);
  QVERIFY(!atCellBound.canInsertRow());
  QVERIFY(!atCellBound.insertRow(1));
  QVERIFY(!atCellBound.canInsertColumn());
  QVERIFY(!atCellBound.insertColumn(1));

  // The column bound binds on its own for a short table, which is inside the
  // cell bound all the way to it.
  QVector<QVector<QString>> wide;
  wide.append(QVector<QString>(TablePreviewDocument::c_maxColumns, QStringLiteral("h")));
  TablePreviewDocument atColumnBound;
  atColumnBound.setTable(
      makeTable(wide, QVector<PreviewTableAlignment>(TablePreviewDocument::c_maxColumns,
                                                     PreviewTableAlignment::None)));
  QCOMPARE(atColumnBound.columnCount(), TablePreviewDocument::c_maxColumns);
  QVERIFY(!atColumnBound.canInsertColumn());
  QVERIFY(!atColumnBound.insertColumn(0));
}

void TestTablePreview::testSetColumnAlignmentRewritesTheDelimiterAndTheCells() {
  TablePreviewDocument document;
  buildDocument(document, {PreviewTableAlignment::None, PreviewTableAlignment::None});

  QVERIFY(document.setColumnAlignment(1, PreviewTableAlignment::Center));
  QCOMPARE(document.columnAlignment(1), PreviewTableAlignment::Center);
  QCOMPARE(document.toMarkdown(), QStringLiteral("| h1 | h2 |\n"
                                                 "| --- | :---: |\n"
                                                 "| a | b |"));

  for (int r = 0; r < document.rowCount(); ++r) {
    QCOMPARE(document.table()->cellAt(r, 1).firstCursorPosition().blockFormat().alignment(),
             Qt::Alignment(Qt::AlignHCenter));
    // The column which was not touched keeps what it had.
    QCOMPARE(document.table()->cellAt(r, 0).firstCursorPosition().blockFormat().alignment(),
             Qt::Alignment(Qt::AlignLeft));
  }

  // None and Left render identically, so only the delimiter row can show the
  // difference - which is exactly why the change has to reach the source.
  QVERIFY(document.setColumnAlignment(0, PreviewTableAlignment::Left));
  QCOMPARE(document.toMarkdown(), QStringLiteral("| h1 | h2 |\n"
                                                 "| :--- | :---: |\n"
                                                 "| a | b |"));
}

void TestTablePreview::testAPrefixedTableSurvivesARowInsert() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("h1"), QStringLiteral("h2")});
  cells.append({QStringLiteral("a"), QStringLiteral("b")});

  TablePreviewDocument document;
  document.setTable(makeTable(cells, {PreviewTableAlignment::None, PreviewTableAlignment::None},
                              {QStringLiteral("- "), QStringLiteral("  ")}, QStringLiteral("  ")));

  QVERIFY(document.insertRow(1));
  // The inserted row carries the delimiter prefix, which is the only prefix
  // arePrefixesSafe() allows a body row to have - the list marker stays on the
  // header row alone.
  QCOMPARE(document.toMarkdown(), QStringLiteral("- | h1 | h2 |\n"
                                                 "  | --- | --- |\n"
                                                 "  |  |  |\n"
                                                 "  | a | b |"));
}

// ---------------------------------------------------------------------------
// Context menu
// ---------------------------------------------------------------------------

void TestTablePreview::testTheContextMenuOffersTheTableOperations() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  QScopedPointer<QMenu> menu(menuForCell(sheet, 1, 1));
  QVERIFY(menu);

  // The table operations come first - they are what the sheet is right-clicked
  // for - and the standard menu is kept whole underneath them.
  QVERIFY(!menu->actions().isEmpty());
  auto tableMenu = menu->findChild<QMenu *>(QStringLiteral("TablePreviewTableMenu"));
  QVERIFY(tableMenu);
  QCOMPARE(menu->actions().first(), tableMenu->menuAction());
  QVERIFY(menu->actions().value(1) && menu->actions().value(1)->isSeparator());
  QVERIFY(menu->actions().size() > 2);

  for (const char *name :
       {"InsertRowAbove", "InsertRowBelow", "DeleteRow", "InsertColumnLeft", "InsertColumnRight",
        "MoveColumnLeft", "MoveColumnRight", "DeleteColumn", "ResizeTable", "DeleteTable"}) {
    QAction *action = actionNamed(menu.data(), name);
    QVERIFY2(action, name);
    QVERIFY2(action->isEnabled(), name);
  }
  // buildEditableSheet() has only one body row, so row moves are present but disabled.
  for (const char *name : {"MoveRowUp", "MoveRowDown"}) {
    QAction *action = actionNamed(menu.data(), name);
    QVERIFY2(action, name);
    QVERIFY2(!action->isEnabled(), name);
  }

  // The alignment entries are exclusive and the current column's is checked.
  // The sheet built by buildEditableSheet() is Left/Center/Right, so column 1
  // is the centered one.
  QCOMPARE(actionNamed(menu.data(), "AlignmentCenter")->isChecked(), true);
  QCOMPARE(actionNamed(menu.data(), "AlignmentLeft")->isChecked(), false);
  QCOMPARE(actionNamed(menu.data(), "AlignmentDefault")->isChecked(), false);
  QCOMPARE(actionNamed(menu.data(), "AlignmentRight")->isChecked(), false);
}

void TestTablePreview::testTheContextMenuReflectsWhereItWasOpened() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  // In the header row there is nothing above to insert into, and the header is
  // not an ordinary row, so it cannot be deleted either.
  {
    QScopedPointer<QMenu> menu(menuForCell(sheet, 0, 0));
    QVERIFY(!actionNamed(menu.data(), "InsertRowAbove")->isEnabled());
    QVERIFY(!actionNamed(menu.data(), "DeleteRow")->isEnabled());
    QVERIFY(actionNamed(menu.data(), "InsertRowBelow")->isEnabled());
    QVERIFY(actionNamed(menu.data(), "AlignmentLeft")->isChecked());
  }

  // A right click outside the current selection targets the clicked cell, so
  // "this row" and "this column" mean what the user pointed at rather than
  // where the caret happened to be left.
  putCaretIn(sheet, 0, 0, false);
  sendContextMenu(sheet, cellRect(sheet, 1, 2).center());
  QTextTable *table = tableOf(sheet->document());
  QVERIFY(table);
  QCOMPARE(table->cellAt(sheet->textCursor().position()).row(), 1);
  QCOMPARE(table->cellAt(sheet->textCursor().position()).column(), 2);

  // One inside a selection leaves it alone: the standard menu's Cut and Copy
  // are relative to it, and a row or column operation would act on something
  // the user is not pointing at - so the mutating entries are not offered at
  // all while a selection survives. Copying the whole table is a read, so the
  // submenu is still built and carries exactly the two copy entries.
  {
    const QTextTableCell cell = table->cellAt(1, 0);
    QTextCursor selection = cell.firstCursorPosition();
    selection.setPosition(cell.lastCursorPosition().position(), QTextCursor::KeepAnchor);
    sheet->setTextCursor(selection);
  }
  const QString selected = sheet->textCursor().selectedText();
  QVERIFY(!selected.isEmpty());
  const QPoint onSelection = cellRect(sheet, 1, 0).center();
  sendContextMenu(sheet, onSelection);
  QCOMPARE(sheet->textCursor().selectedText(), selected);

  {
    QScopedPointer<QMenu> selectionMenu(sheet->createContextMenu(onSelection));
    QVERIFY(selectionMenu);
    QCOMPARE(sheet->textCursor().selectedText(), selected);
    QVERIFY(selectionMenu->findChild<QMenu *>(QStringLiteral("TablePreviewTableMenu")));
    QVERIFY(actionNamed(selectionMenu.data(), "CopyAsMarkdown"));
    QVERIFY(actionNamed(selectionMenu.data(), "CopyAsHtml"));
    QVERIFY(actionNamed(selectionMenu.data(), "DeleteTable"));
    for (const char *name : {"InsertRowAbove", "InsertRowBelow", "MoveRowUp", "MoveRowDown",
                             "DeleteRow", "InsertColumnLeft", "InsertColumnRight", "MoveColumnLeft",
                             "MoveColumnRight", "DeleteColumn", "AlignmentRight", "ResizeTable"}) {
      QVERIFY2(!actionNamed(selectionMenu.data(), name), name);
    }
    QVERIFY(!selectionMenu->findChild<QMenu *>(QStringLiteral("TablePreviewAlignmentMenu")));
  }

  // A click outside it collapses the selection onto the clicked cell, and the
  // operations are back.
  {
    QScopedPointer<QMenu> movedMenu(sheet->createContextMenu(cellRect(sheet, 1, 2).center()));
    QVERIFY(sheet->textCursor().selectedText().isEmpty());
    QVERIFY(movedMenu->findChild<QMenu *>(QStringLiteral("TablePreviewTableMenu")));
  }

  // A click which is not in a cell at all - the shrunken block a QTextDocument
  // always keeps after a table - gets the standard menu unchanged. Clamping it
  // into the nearest cell would offer row and column operations relative to a
  // cell the user never pointed at.
  putCaretIn(sheet, 1, 1, false);
  const int caretBefore = sheet->textCursor().position();
  const QPoint below(cellRect(sheet, 1, 1).center().x(),
                     sheet->document()->documentLayout()->documentSize().height() - 1);
  QScopedPointer<QMenu> plain(sheet->createContextMenu(below));
  QVERIFY(plain);
  QVERIFY(!plain->findChild<QMenu *>(QStringLiteral("TablePreviewTableMenu")));
  QVERIFY(!actionNamed(plain.data(), "InsertRowBelow"));
  QCOMPARE(sheet->textCursor().position(), caretBefore);
}

void TestTablePreview::testAReadOnlySheetDisablesTableMutations() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  widget->setReadOnly(true);
  QVERIFY(sheet->isReadOnly());

  QScopedPointer<QMenu> menu(menuForCell(sheet, 1, 1));
  for (const char *name : {"InsertRowAbove", "InsertRowBelow", "MoveRowUp", "MoveRowDown",
                           "DeleteRow", "InsertColumnLeft", "InsertColumnRight", "MoveColumnLeft",
                           "MoveColumnRight", "DeleteColumn", "AlignmentDefault", "AlignmentLeft",
                           "AlignmentCenter", "AlignmentRight", "ResizeTable", "DeleteTable"}) {
    QAction *action = actionNamed(menu.data(), name);
    QVERIFY2(action, name);
    QVERIFY2(!action->isEnabled(), name);
  }
}

void TestTablePreview::testANonRoundTrippableSheetDisablesTableMutations() {
  // A body row wider than the header declares: writing it back would promote
  // its excess cell into the header and the delimiter row.
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("h1"), QStringLiteral("h2")});
  cells.append({QStringLiteral("a"), QStringLiteral("b"), QStringLiteral("c")});

  QScopedPointer<TablePreviewWidget> holder(new TablePreviewWidget(nullptr, nullptr));
  QVERIFY(holder->setPreview(
      makeTable(cells, {PreviewTableAlignment::None, PreviewTableAlignment::None})));
  showOffScreen(*holder, 600);
  settle();

  auto sheet = sheetOf(*holder);
  QVERIFY(sheet);
  QVERIFY(sheet->isReadOnly());

  QScopedPointer<QMenu> menu(menuForCell(sheet, 1, 1));
  QVERIFY(!actionNamed(menu.data(), "InsertRowBelow")->isEnabled());
  QVERIFY(!actionNamed(menu.data(), "InsertColumnLeft")->isEnabled());
  QVERIFY(!actionNamed(menu.data(), "AlignmentRight")->isEnabled());
  QVERIFY(!actionNamed(menu.data(), "ResizeTable")->isEnabled());

  // Copying is unaffected: nothing is written back, so widening the header to
  // the widest row is harmless and the table can still be taken away whole.
  QVERIFY(actionNamed(menu.data(), "CopyAsMarkdown")->isEnabled());
  QVERIFY(actionNamed(menu.data(), "CopyAsHtml")->isEnabled());

  // The same contents through the document, where both flavours are visible:
  // toMarkdown() refuses, the copy widens.
  TablePreviewDocument document;
  document.setTable(makeTable(cells, {PreviewTableAlignment::None, PreviewTableAlignment::None}));
  QVERIFY(document.toMarkdown().isEmpty());
  const QString standalone = document.toStandaloneMarkdown();
  QVERIFY2(standalone.contains(QStringLiteral("| a | b | c |")), qPrintable(standalone));
  QCOMPARE(standalone.count(QLatin1Char('\n')), 2);
}

// The copy-oriented Markdown is the same table without the block container
// prefixes the binding carried: a copy is meant to stand on its own, while
// toMarkdown() - what the commit path writes back - must keep them.
void TestTablePreview::testStandaloneMarkdownDropsThePrefixes() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("h1"), QStringLiteral("h2")});
  cells.append({QStringLiteral("a"), QStringLiteral("b")});

  TablePreviewDocument document;
  document.setTable(makeTable(cells, {PreviewTableAlignment::None, PreviewTableAlignment::None},
                              {QStringLiteral("> "), QStringLiteral("> ")}, QStringLiteral("> ")));

  QVERIFY(document.toMarkdown().contains(QStringLiteral("> | h1 | h2 |")));
  QCOMPARE(document.toStandaloneMarkdown(),
           QStringLiteral("| h1 | h2 |\n| --- | --- |\n| a | b |"));
}

// The alignments reach the rendered table as the inline styles cmark emits for
// the delimiter row the serializer wrote.
void TestTablePreview::testHtmlCarriesTheColumnAlignments() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("l"), QStringLiteral("c"), QStringLiteral("r")});
  cells.append({QStringLiteral("1"), QStringLiteral("2"), QStringLiteral("3")});

  TablePreviewDocument document;
  document.setTable(makeTable(cells, {PreviewTableAlignment::Left, PreviewTableAlignment::Center,
                                      PreviewTableAlignment::Right}));

  const QString html = document.toHtml();
  QVERIFY2(html.contains(QStringLiteral("<table style=\"border-collapse: collapse;\">")),
           qPrintable(html));
  QVERIFY2(html.contains(QStringLiteral("text-align: left")), qPrintable(html));
  QVERIFY2(html.contains(QStringLiteral("text-align: center")), qPrintable(html));
  QVERIFY2(html.contains(QStringLiteral("text-align: right")), qPrintable(html));
  // cmark terminates the table with a newline; exactly that one is stripped.
  QVERIFY(!html.endsWith(QLatin1Char('\n')));
}

// The cells hold raw Markdown, so the HTML flavour is what makes the inline
// markup visible - that is the whole point of rendering rather than escaping.
void TestTablePreview::testHtmlRendersInlineMarkdown() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("h1"), QStringLiteral("h2")});
  cells.append({QStringLiteral("**bold**"), QStringLiteral("b")});

  TablePreviewDocument document;
  document.setTable(makeTable(cells, {PreviewTableAlignment::None, PreviewTableAlignment::None}));

  const QString html = document.toHtml();
  QVERIFY2(html.contains(QStringLiteral("<strong>bold</strong>")), qPrintable(html));
}

// CMARK_OPT_DEFAULT is the safe mode: raw HTML typed into a cell must not be
// passed through into a payload which lands in another application.
void TestTablePreview::testHtmlOmitsRawHtmlCells() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("h1"), QStringLiteral("h2")});
  cells.append({QStringLiteral("<script>x</script>"), QStringLiteral("b")});

  TablePreviewDocument document;
  document.setTable(makeTable(cells, {PreviewTableAlignment::None, PreviewTableAlignment::None}));

  const QString html = document.toHtml();
  QVERIFY2(html.contains(QStringLiteral("<!-- raw HTML omitted -->")), qPrintable(html));
  QVERIFY2(!html.contains(QStringLiteral("<script>")), qPrintable(html));
}

// A pipe inside a cell is escaped on the way out and unescaped by the parser,
// so it stays one cell rather than splitting the row.
void TestTablePreview::testHtmlKeepsAnEscapedPipeInOneCell() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("h1"), QStringLiteral("h2")});
  cells.append({QStringLiteral("a|b"), QStringLiteral("b")});

  TablePreviewDocument document;
  document.setTable(makeTable(cells, {PreviewTableAlignment::None, PreviewTableAlignment::None}));

  QVERIFY(document.toStandaloneMarkdown().contains(QStringLiteral("a\\|b")));
  const QString html = document.toHtml();
  QVERIFY2(html.contains(QStringLiteral("a|b")), qPrintable(html));
  // Two body cells, not three: the escape survived the round trip.
  QCOMPARE(html.count(QStringLiteral("<td")), 2);
}

// Copying is a read, so the two entries ignore the flag which disables every
// mutating one - a viewer must still be able to take the table with it.
void TestTablePreview::testCopyActionsStayEnabledOnAReadOnlySheet() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  widget->setReadOnly(true);
  QVERIFY(sheet->isReadOnly());

  QScopedPointer<QMenu> menu(menuForCell(sheet, 1, 1));
  QVERIFY(!actionNamed(menu.data(), "InsertRowBelow")->isEnabled());

  for (const char *name : {"CopyAsMarkdown", "CopyAsHtml"}) {
    QAction *action = actionNamed(menu.data(), name);
    QVERIFY2(action, name);
    QVERIFY2(action->isEnabled(), name);
  }
}

void TestTablePreview::testCopyActionsPutThePayloadOnTheClipboard() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  QString markdown;
  {
    QScopedPointer<QMenu> menu(menuForCell(sheet, 1, 1));
    QApplication::clipboard()->clear();
    actionNamed(menu.data(), "CopyAsMarkdown")->trigger();
    markdown = QApplication::clipboard()->text();
  }
  QVERIFY2(markdown.startsWith(QStringLiteral("| ")), qPrintable(markdown));
  QCOMPARE(markdown.count(QLatin1Char('\n')), 2);
  // Prefix-free, whatever the binding carried.
  QVERIFY(!markdown.contains(QStringLiteral("> ")));

  {
    QScopedPointer<QMenu> menu(menuForCell(sheet, 1, 1));
    QApplication::clipboard()->clear();
    actionNamed(menu.data(), "CopyAsHtml")->trigger();
  }
  const QMimeData *mime = QApplication::clipboard()->mimeData();
  QVERIFY(mime);
  QVERIFY(mime->hasHtml());
  // Qt wraps the HTML flavour in a platform fragment header, so the payload is
  // asserted on through html()/text() rather than the raw clipboard bytes.
  QVERIFY2(mime->html().contains(QStringLiteral("<table style=\"border-collapse: collapse;\">")),
           qPrintable(mime->html()));
  QVERIFY2(mime->html().contains(QStringLiteral("border: 1px solid #888888;")),
           qPrintable(mime->html()));
  // The plain alternative carries the markup, so a plain-text target gets
  // something rather than nothing.
  QVERIFY2(QApplication::clipboard()->text().contains(
               QStringLiteral("<table style=\"border-collapse: collapse;\">")),
           qPrintable(QApplication::clipboard()->text()));
}

void TestTablePreview::testHtmlIncludesSolidCellBordersAndPreservesStyles() {
  // 1. Pipe table: keeps column alignment and gets solid borders, verifiable in QTextDocument.
  {
    QVector<QVector<QString>> cells;
    cells.append({QStringLiteral("l"), QStringLiteral("c"), QStringLiteral("r")});
    cells.append({QStringLiteral("1"), QStringLiteral("2"), QStringLiteral("3")});

    TablePreviewDocument document;
    document.setTable(makeTable(cells, {PreviewTableAlignment::Left, PreviewTableAlignment::Center,
                                        PreviewTableAlignment::Right}));

    const QString html = document.toHtml();
    QVERIFY2(html.contains(QStringLiteral("<table style=\"border-collapse: collapse;\">")),
             qPrintable(html));
    QVERIFY2(html.contains(QStringLiteral("text-align: left; border: 1px solid #888888;")),
             qPrintable(html));
    QVERIFY2(html.contains(QStringLiteral("text-align: center; border: 1px solid #888888;")),
             qPrintable(html));
    QVERIFY2(html.contains(QStringLiteral("text-align: right; border: 1px solid #888888;")),
             qPrintable(html));

    QTextDocument imported;
    imported.setHtml(html);
    QTextTable *table = tableOf(&imported);
    QVERIFY(table);
    QCOMPARE(table->rows(), 2);
    QCOMPARE(table->columns(), 3);
    QVERIFY(table->format().borderCollapse());
    for (int r = 0; r < table->rows(); ++r) {
      for (int c = 0; c < table->columns(); ++c) {
        const QTextTableCellFormat cf = table->cellAt(r, c).format().toTableCellFormat();
        QCOMPARE(cf.topBorder(), 1.0);
        QCOMPARE(cf.rightBorder(), 1.0);
        QCOMPARE(cf.bottomBorder(), 1.0);
        QCOMPARE(cf.leftBorder(), 1.0);
        QCOMPARE(cf.topBorderStyle(), QTextFrameFormat::BorderStyle_Solid);
        QCOMPARE(cf.rightBorderStyle(), QTextFrameFormat::BorderStyle_Solid);
        QCOMPARE(cf.bottomBorderStyle(), QTextFrameFormat::BorderStyle_Solid);
        QCOMPARE(cf.leftBorderStyle(), QTextFrameFormat::BorderStyle_Solid);
      }
    }
    QCOMPARE(table->cellAt(0, 0).firstCursorPosition().blockFormat().alignment() &
                 Qt::AlignHorizontal_Mask,
             Qt::AlignLeft);
    QCOMPARE(table->cellAt(0, 1).firstCursorPosition().blockFormat().alignment() &
                 Qt::AlignHorizontal_Mask,
             Qt::AlignHCenter);
    QCOMPARE(table->cellAt(0, 2).firstCursorPosition().blockFormat().alignment() &
                 Qt::AlignHorizontal_Mask,
             Qt::AlignRight);
  }

  // 2. HTML/merged table: overrides border: none / dashed / border-collapse: separate,
  // keeps unrelated inline styles, comments, quoted '>' in attributes, and leaves
  // toMarkdown() (note write-back) completely untouched.
  {
    const QVector<QVector<QString>> cells = {
        {QStringLiteral("H1"), QStringLiteral("H2")},
        {QStringLiteral("A"), QString()},
    };
    const QVector<QVector<QPoint>> spans = {
        {QPoint(1, 1), QPoint(1, 1)},
        {QPoint(2, 1), QPoint(0, 0)},
    };
    const QVector<QVector<QString>> cellTags = {
        {QStringLiteral("<th style='color: red; /* note */ border: none !important; border-bottom: "
                        "2px dashed blue'>"),
         QStringLiteral("<th data-hint=\"a><td>b\" style=\"background-image: "
                        "url('https://example.com/a;b.png')\">")},
        {QStringLiteral("<td style=\"padding: 4px; border: 0 !important\">"), QString()},
    };
    TableSnapshotData data;
    data.m_syntax = PreviewTableSyntax::Html;
    data.m_markdownBacked = true;
    data.m_hasHeaderRow = true;
    data.m_columnCount = 2;
    data.m_cells = cells;
    data.m_alignments = {PreviewTableAlignment::None, PreviewTableAlignment::None};
    data.m_rowPrefixes = {QString(), QString()};
    data.m_gridRowCount = 2;
    data.m_gridColumnCount = 2;
    data.m_openTag =
        QStringLiteral("<table class=\"t\" style=\"width: 100%; border-collapse: separate\">");
    data.m_rowTags = {QString(), QString()};
    data.m_cellTags = cellTags;
    data.m_slots.resize(4);
    data.m_slots[0] = {0, 0, 1, 1};
    data.m_slots[1] = {0, 1, 1, 1};
    data.m_slots[2] = {1, 0, 1, 2};
    data.m_slots[3] = {1, 0, 1, 2};

    auto preview = PreviewBuilder::createTable(1, 0, 10, QStringLiteral("source"), data)
                       .staticCast<const TablePreview>();
    TablePreviewDocument document;
    document.setTable(preview);

    const QString source = document.toMarkdown();
    QVERIFY2(source.contains(QStringLiteral("border-collapse: separate")), qPrintable(source));
    QVERIFY2(source.contains(QStringLiteral("border: none")), qPrintable(source));
    QVERIFY2(!source.contains(QStringLiteral("border: 1px solid #888888;")), qPrintable(source));

    const QString html = document.toHtml();
    QVERIFY2(html.contains(QStringLiteral("width: 100%; border-collapse: collapse;")),
             qPrintable(html));
    QVERIFY2(!html.contains(QStringLiteral("border-collapse: separate")), qPrintable(html));
    QVERIFY2(html.contains(QStringLiteral("color: red; border: 1px solid #888888;")),
             qPrintable(html));
    QVERIFY2(!html.contains(QStringLiteral("border: none")), qPrintable(html));
    QVERIFY2(!html.contains(QStringLiteral("dashed")), qPrintable(html));
    QVERIFY2(!html.contains(QStringLiteral("!important")), qPrintable(html));
    QVERIFY2(html.contains(QStringLiteral("data-hint=\"a><td>b\"")), qPrintable(html));
    QVERIFY2(html.contains(
                 QStringLiteral("background-image: url(&#39;https://example.com/a;b.png&#39;); "
                                "border: 1px solid #888888;")),
             qPrintable(html));
    QVERIFY2(html.contains(QStringLiteral("padding: 4px; border: 1px solid #888888;")),
             qPrintable(html));
    QVERIFY2(html.contains(QStringLiteral("colspan=\"2\"")), qPrintable(html));
    QVERIFY2(html.contains(QStringLiteral("<!--vte-md:H1-->")), qPrintable(html));

    QTextDocument imported;
    imported.setHtml(html);
    QTextTable *table = tableOf(&imported);
    QVERIFY(table);
    QCOMPARE(table->rows(), 2);
    QCOMPARE(table->columns(), 2);
    QVERIFY(table->format().borderCollapse());
    QCOMPARE(table->cellAt(1, 0).columnSpan(), 2);
    const QTextTableCellFormat cf = table->cellAt(1, 0).format().toTableCellFormat();
    QCOMPARE(cf.topBorder(), 1.0);
    QCOMPARE(cf.topBorderStyle(), QTextFrameFormat::BorderStyle_Solid);
  }
}

// The option reaches an already-created sheet, and a sheet created afterwards
// inherits it. The copy payload is what makes it observable without a host:
// it goes through the same flag the write-back does, so the two cannot
// disagree about the shape of the source.
void TestTablePreview::testTheFactoryPropagatesTheAlignOption() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("h1"), QStringLiteral("a longer header")});
  cells.append({QStringLiteral("a"), QStringLiteral("b")});
  auto preview = makeTable(cells, {PreviewTableAlignment::None, PreviewTableAlignment::None});

  auto copiedMarkdown = [](TablePreviewWidget *p_widget) {
    auto sheet = sheetOf(*p_widget);
    QScopedPointer<QMenu> menu(menuForCell(sheet, 1, 1));
    QApplication::clipboard()->clear();
    actionNamed(menu.data(), "CopyAsMarkdown")->trigger();
    return QApplication::clipboard()->text();
  };

  TablePreviewWidgetFactory factory;

  // Created while the option is off: compact.
  QScopedPointer<TablePreviewWidget> early(
      static_cast<TablePreviewWidget *>(factory.createWidget(nullptr, preview, nullptr)));
  QVERIFY(early);
  QVERIFY(early->setPreview(preview));
  showOffScreen(*early, 800);
  settle();
  QCOMPARE(copiedMarkdown(early.data()), QStringLiteral("| h1 | a longer header |\n"
                                                        "| --- | --- |\n"
                                                        "| a | b |"));

  // The flip reaches it, without rewriting anything by itself.
  factory.setSourceAlignEnabled(true);
  QCOMPARE(copiedMarkdown(early.data()), QStringLiteral("| h1  | a longer header |\n"
                                                        "| --- | --------------- |\n"
                                                        "| a   | b               |"));

  // And a sheet created afterwards inherits the state.
  QScopedPointer<TablePreviewWidget> late(
      static_cast<TablePreviewWidget *>(factory.createWidget(nullptr, preview, nullptr)));
  QVERIFY(late);
  QVERIFY(late->setPreview(preview));
  showOffScreen(*late, 800);
  settle();
  QCOMPARE(copiedMarkdown(late.data()), copiedMarkdown(early.data()));
}

void TestTablePreview::testTheMenuActionsMutateTheTable() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  // Where the caret ended up, and that it is in a cell at all: a structural
  // change can park it in the trailing block, and a selection which outlived
  // one would be free to cross a cell boundary.
  auto verifyCaret = [sheet](int p_row, int p_column) {
    QTextTable *table = tableOf(sheet->document());
    QVERIFY(table);
    const QTextTableCell cell = table->cellAt(sheet->textCursor().position());
    QVERIFY(cell.isValid());
    QCOMPARE(cell.row(), p_row);
    QCOMPARE(cell.column(), p_column);
    QVERIFY(sheet->textCursor().selectedText().isEmpty());
  };

  {
    QScopedPointer<QMenu> menu(menuForCell(sheet, 1, 1));
    actionNamed(menu.data(), "InsertRowBelow")->trigger();
  }
  QTextTable *table = tableOf(sheet->document());
  QVERIFY(table);
  QCOMPARE(table->rows(), 3);
  // The caret waits in the new row's cell, in the column it was opened on.
  verifyCaret(2, 1);

  {
    QScopedPointer<QMenu> menu(menuForCell(sheet, 2, 1));
    actionNamed(menu.data(), "DeleteRow")->trigger();
  }
  QCOMPARE(tableOf(sheet->document())->rows(), 2);
  // The row the caret was in is gone, so the index is clamped to the new
  // bounds rather than left pointing past them.
  verifyCaret(1, 1);

  // Insert Row Above is the riskier variant: every row from the target down
  // shifts, and so does its prefix.
  {
    QScopedPointer<QMenu> menu(menuForCell(sheet, 1, 1));
    actionNamed(menu.data(), "InsertRowAbove")->trigger();
  }
  QCOMPARE(tableOf(sheet->document())->rows(), 3);
  verifyCaret(1, 1);
  QVERIFY(cellText(sheet->document(), 1, 1).isEmpty());
  QCOMPARE(cellText(sheet->document(), 2, 1), QStringLiteral("**bold**"));

  {
    QScopedPointer<QMenu> menu(menuForCell(sheet, 1, 1));
    actionNamed(menu.data(), "DeleteRow")->trigger();
  }
  QCOMPARE(tableOf(sheet->document())->rows(), 2);

  {
    QScopedPointer<QMenu> menu(menuForCell(sheet, 1, 0));
    actionNamed(menu.data(), "InsertColumnRight")->trigger();
  }
  table = tableOf(sheet->document());
  QCOMPARE(table->columns(), 4);
  verifyCaret(1, 1);
  QVERIFY(cellText(sheet->document(), 0, 1).isEmpty());
  QCOMPARE(cellText(sheet->document(), 0, 2), QStringLiteral("Center"));

  {
    QScopedPointer<QMenu> menu(menuForCell(sheet, 1, 1));
    actionNamed(menu.data(), "DeleteColumn")->trigger();
  }
  table = tableOf(sheet->document());
  QCOMPARE(table->columns(), 3);
  verifyCaret(1, 1);
  QCOMPARE(cellText(sheet->document(), 0, 1), QStringLiteral("Center"));

  // And the mirror image, which shifts every column from the target right.
  {
    QScopedPointer<QMenu> menu(menuForCell(sheet, 1, 1));
    actionNamed(menu.data(), "InsertColumnLeft")->trigger();
  }
  table = tableOf(sheet->document());
  QCOMPARE(table->columns(), 4);
  verifyCaret(1, 1);
  QVERIFY(cellText(sheet->document(), 0, 1).isEmpty());
  QCOMPARE(cellText(sheet->document(), 0, 2), QStringLiteral("Center"));

  {
    QScopedPointer<QMenu> menu(menuForCell(sheet, 1, 1));
    actionNamed(menu.data(), "DeleteColumn")->trigger();
  }
  QCOMPARE(tableOf(sheet->document())->columns(), 3);

  {
    QScopedPointer<QMenu> menu(menuForCell(sheet, 1, 0));
    actionNamed(menu.data(), "AlignmentRight")->trigger();
  }
  QCOMPARE(tableOf(sheet->document())->cellAt(1, 0).firstCursorPosition().blockFormat().alignment(),
           Qt::Alignment(Qt::AlignRight));

  {
    QScopedPointer<QMenu> menu(menuForCell(sheet, 1, 0));
    actionNamed(menu.data(), "AlignmentDefault")->trigger();
  }
  QCOMPARE(tableOf(sheet->document())->cellAt(1, 0).firstCursorPosition().blockFormat().alignment(),
           Qt::Alignment(Qt::AlignLeft));
}

void TestTablePreview::testAnAlignmentOnlyChangeIsCommitted() {
  SheetHarness harness(makeCommittableTable());
  auto sheet = harness.sheet();
  QVERIFY(sheet);
  showOffScreen(*harness.widget(), 600);
  settle();

  // None -> Left is the case which proves the commit rides on the document's
  // format change rather than on any text: both render as Qt::AlignLeft, so
  // nothing about the table looks different afterwards.
  {
    QScopedPointer<QMenu> menu(menuForCell(sheet, 0, 0));
    QAction *action = actionNamed(menu.data(), "AlignmentLeft");
    QVERIFY(action);
    QVERIFY(action->isEnabled());
    QVERIFY(!action->isChecked());
    action->trigger();
  }

  waitForCommit();

  QCOMPARE(harness.requestCount(), 1);
  QCOMPARE(harness.lastRequest(), QStringLiteral("| h1 | h2 |\n"
                                                 "| :--- | --- |\n"
                                                 "| a | b |"));
}

void TestTablePreview::testMoveRowAndColumnInMarkdownAndHtml() {
  // 1. Markdown pipe table: move rows and columns, verify alignments and header protection.
  {
    TablePreviewDocument doc;
    const QVector<QVector<QString>> cells = {
        {QStringLiteral("H1"), QStringLiteral("H2"), QStringLiteral("H3")},
        {QStringLiteral("R1C1"), QStringLiteral("R1C2"), QStringLiteral("R1C3")},
        {QStringLiteral("R2C1"), QStringLiteral("R2C2"), QStringLiteral("R2C3")},
    };
    const QVector<PreviewTableAlignment> alignments = {
        PreviewTableAlignment::Left, PreviewTableAlignment::Center, PreviewTableAlignment::Right};
    doc.setTable(makeTable(cells, alignments));

    QVERIFY(!doc.canMoveRow(0, -1));
    QVERIFY(!doc.canMoveRow(0, 1));
    QVERIFY(!doc.canMoveRow(1, -1));
    QVERIFY(doc.canMoveRow(1, 1));
    QVERIFY(doc.canMoveRow(2, -1));
    QVERIFY(!doc.canMoveRow(2, 1));
    QVERIFY(!doc.canMoveRow(1, 0));
    QVERIFY(!doc.canMoveRow(1, 2));

    QVERIFY(!doc.canMoveColumn(0, -1));
    QVERIFY(doc.canMoveColumn(0, 1));
    QVERIFY(doc.canMoveColumn(1, -1));
    QVERIFY(doc.canMoveColumn(1, 1));
    QVERIFY(doc.canMoveColumn(2, -1));
    QVERIFY(!doc.canMoveColumn(2, 1));

    QVERIFY(doc.moveRow(1, 1));
    QCOMPARE(doc.toMarkdown(), QStringLiteral("| H1 | H2 | H3 |\n"
                                              "| :--- | :---: | ---: |\n"
                                              "| R2C1 | R2C2 | R2C3 |\n"
                                              "| R1C1 | R1C2 | R1C3 |"));
    QVERIFY(doc.moveRow(2, -1));
    QCOMPARE(doc.toMarkdown(), QStringLiteral("| H1 | H2 | H3 |\n"
                                              "| :--- | :---: | ---: |\n"
                                              "| R1C1 | R1C2 | R1C3 |\n"
                                              "| R2C1 | R2C2 | R2C3 |"));

    QVERIFY(doc.moveColumn(0, 1));
    QCOMPARE(doc.columnAlignment(0), PreviewTableAlignment::Center);
    QCOMPARE(doc.columnAlignment(1), PreviewTableAlignment::Left);
    QCOMPARE(doc.toMarkdown(), QStringLiteral("| H2 | H1 | H3 |\n"
                                              "| :---: | :--- | ---: |\n"
                                              "| R1C2 | R1C1 | R1C3 |\n"
                                              "| R2C2 | R2C1 | R2C3 |"));
    QVERIFY(doc.moveColumn(2, -1));
    QCOMPARE(doc.columnAlignment(1), PreviewTableAlignment::Right);
    QCOMPARE(doc.columnAlignment(2), PreviewTableAlignment::Left);
    QCOMPARE(doc.toMarkdown(), QStringLiteral("| H2 | H3 | H1 |\n"
                                              "| :---: | ---: | :--- |\n"
                                              "| R1C2 | R1C3 | R1C1 |\n"
                                              "| R2C2 | R2C3 | R2C1 |"));
  }

  // 2. HTML table with horizontal colspan and custom <tr>/<td> tags.
  {
    TableSnapshotData data;
    data.m_syntax = PreviewTableSyntax::Html;
    data.m_markdownBacked = false;
    data.m_hasHeaderRow = true;
    data.m_columnCount = 3;
    data.m_cells = {{QStringLiteral("H1"), QStringLiteral("H2"), QStringLiteral("H3")},
                    {QStringLiteral("AB"), QString(), QStringLiteral("C")},
                    {QStringLiteral("D"), QStringLiteral("EF"), QString()}};
    data.m_alignments = QVector<PreviewTableAlignment>(3, PreviewTableAlignment::None);
    data.m_rowPrefixes = QVector<QString>(3);
    data.m_gridRowCount = 3;
    data.m_gridColumnCount = 3;
    data.m_openTag = QStringLiteral("<table>");
    data.m_rowTags = {QStringLiteral("<tr class=\"hdr\">"), QStringLiteral("<tr class=\"r1\">"),
                      QStringLiteral("<tr class=\"r2\">")};
    data.m_cellTags = {{QStringLiteral("<th>"), QStringLiteral("<th>"), QStringLiteral("<th>")},
                       {QStringLiteral("<td colspan=\"2\" data-k=\"ab\">"), QString(),
                        QStringLiteral("<td data-k=\"c\">")},
                       {QStringLiteral("<td data-k=\"d\">"),
                        QStringLiteral("<td colspan=\"2\" data-k=\"ef\">"), QString()}};
    const QVector<QVector<QPoint>> spans = {{QPoint(1, 1), QPoint(1, 1), QPoint(1, 1)},
                                            {QPoint(2, 1), QPoint(0, 0), QPoint(1, 1)},
                                            {QPoint(1, 1), QPoint(2, 1), QPoint(0, 0)}};
    data.m_slots.resize(9);
    for (int r = 0; r < 3; ++r) {
      for (int c = 0; c < 3; ++c) {
        const QPoint span = spans.at(r).at(c);
        if (span.x() <= 0 || span.y() <= 0) {
          continue;
        }
        for (int dr = 0; dr < span.y(); ++dr) {
          for (int dc = 0; dc < span.x(); ++dc) {
            auto &slot = data.m_slots[(r + dr) * 3 + c + dc];
            slot.m_originRow = r;
            slot.m_originColumn = c;
            slot.m_rowSpan = span.y();
            slot.m_colSpan = span.x();
          }
        }
      }
    }
    auto preview = PreviewBuilder::createTable(1, 0, 10, QStringLiteral("source"), data)
                       .staticCast<const TablePreview>();

    TablePreviewDocument doc;
    doc.setTable(preview);
    // Horizontal spans within individual rows allow swapping the two rows,
    // while column moves across spanned columns are refused.
    QVERIFY(doc.canMoveRow(1, 1));
    QVERIFY(doc.canMoveRow(2, -1));
    QVERIFY(!doc.canMoveColumn(0, 1));
    QVERIFY(!doc.canMoveColumn(1, -1));
    QVERIFY(!doc.canMoveColumn(1, 1));
    QVERIFY(!doc.canMoveColumn(2, -1));

    QVERIFY(doc.moveRow(1, 1));
    QCOMPARE(doc.colSpanAt(1, 0), 1);
    QCOMPARE(doc.colSpanAt(1, 1), 2);
    QCOMPARE(doc.colSpanAt(2, 0), 2);
    QCOMPARE(doc.colSpanAt(2, 2), 1);
    const QString moved = doc.toMarkdown();
    QVERIFY2(moved.indexOf(QStringLiteral("<tr class=\"r2\">")) <
                 moved.indexOf(QStringLiteral("<tr class=\"r1\">")),
             qPrintable(moved));
    QVERIFY2(moved.contains(QStringLiteral("data-k=\"ef\"")), qPrintable(moved));
    QVERIFY2(moved.contains(QStringLiteral("data-k=\"ab\"")), qPrintable(moved));
  }

  // 3. HTML table with vertical rowspans in different columns: columns can swap, rows cannot.
  {
    TableSnapshotData data;
    data.m_syntax = PreviewTableSyntax::Html;
    data.m_markdownBacked = false;
    data.m_hasHeaderRow = true;
    data.m_columnCount = 3;
    data.m_cells = {{QStringLiteral("H1"), QStringLiteral("H2"), QStringLiteral("H3")},
                    {QStringLiteral("V1"), QStringLiteral("M1"), QStringLiteral("R1")},
                    {QString(), QStringLiteral("V2"), QStringLiteral("R2")},
                    {QStringLiteral("B1"), QString(), QStringLiteral("R3")}};
    data.m_alignments = QVector<PreviewTableAlignment>(3, PreviewTableAlignment::None);
    data.m_rowPrefixes = QVector<QString>(4);
    data.m_gridRowCount = 4;
    data.m_gridColumnCount = 3;
    data.m_openTag = QStringLiteral("<table>");
    data.m_rowTags = QVector<QString>(4);
    data.m_cellTags = {
        {QStringLiteral("<th>"), QStringLiteral("<th>"), QStringLiteral("<th>")},
        {QStringLiteral("<td rowspan=\"2\" data-k=\"v1\">"), QStringLiteral("<td data-k=\"m1\">"),
         QStringLiteral("<td data-k=\"r1\">")},
        {QString(), QStringLiteral("<td rowspan=\"2\" data-k=\"v2\">"),
         QStringLiteral("<td data-k=\"r2\">")},
        {QStringLiteral("<td data-k=\"b1\">"), QString(), QStringLiteral("<td data-k=\"r3\">")}};
    const QVector<QVector<QPoint>> spans = {{QPoint(1, 1), QPoint(1, 1), QPoint(1, 1)},
                                            {QPoint(1, 2), QPoint(1, 1), QPoint(1, 1)},
                                            {QPoint(0, 0), QPoint(1, 2), QPoint(1, 1)},
                                            {QPoint(1, 1), QPoint(0, 0), QPoint(1, 1)}};
    data.m_slots.resize(12);
    for (int r = 0; r < 4; ++r) {
      for (int c = 0; c < 3; ++c) {
        const QPoint span = spans.at(r).at(c);
        if (span.x() <= 0 || span.y() <= 0) {
          continue;
        }
        for (int dr = 0; dr < span.y(); ++dr) {
          for (int dc = 0; dc < span.x(); ++dc) {
            auto &slot = data.m_slots[(r + dr) * 3 + c + dc];
            slot.m_originRow = r;
            slot.m_originColumn = c;
            slot.m_rowSpan = span.y();
            slot.m_colSpan = span.x();
          }
        }
      }
    }
    auto preview = PreviewBuilder::createTable(1, 0, 10, QStringLiteral("source"), data)
                       .staticCast<const TablePreview>();

    TablePreviewDocument doc;
    doc.setTable(preview);
    QVERIFY(!doc.canMoveRow(1, 1));
    QVERIFY(!doc.canMoveRow(2, 1));
    QVERIFY(doc.canMoveColumn(0, 1));
    QVERIFY(doc.canMoveColumn(1, -1));

    QVERIFY(doc.moveColumn(0, 1));
    QCOMPARE(doc.rowSpanAt(1, 0), 1);
    QCOMPARE(doc.rowSpanAt(2, 0), 2);
    QCOMPARE(doc.rowSpanAt(1, 1), 2);
    QCOMPARE(doc.rowSpanAt(3, 1), 1);
    const QString moved = doc.toMarkdown();
    QVERIFY2(moved.contains(QStringLiteral("data-k=\"v1\"")), qPrintable(moved));
    QVERIFY2(moved.contains(QStringLiteral("data-k=\"v2\"")), qPrintable(moved));
    QVERIFY2(moved.indexOf(QStringLiteral("<th>H2</th>")) <
                 moved.indexOf(QStringLiteral("<th>H1</th>")),
             qPrintable(moved));
  }
}

void TestTablePreview::testResizeTableInMarkdownAndHtml() {
  // 1. Markdown pipe table: grow, shrink, simultaneous grow+shrink, no-op, bounds, prefixes.
  {
    TablePreviewDocument doc;
    const QVector<QVector<QString>> cells = {
        {QStringLiteral("H1"), QStringLiteral("H2")},
        {QStringLiteral("R1C1"), QStringLiteral("R1C2")},
        {QStringLiteral("R2C1"), QStringLiteral("R2C2")},
    };
    const QVector<PreviewTableAlignment> alignments = {PreviewTableAlignment::Left,
                                                       PreviewTableAlignment::Right};
    doc.setTable(makeTable(cells, alignments,
                           {QStringLiteral("> "), QStringLiteral("> "), QStringLiteral("> ")},
                           QStringLiteral("> ")));

    QVERIFY(doc.canResizeTable());
    QCOMPARE(doc.minimumRowCount(), 1);
    QVERIFY(!doc.canResizeTable(0, 2));
    QVERIFY(!doc.canResizeTable(2, 0));
    QVERIFY(!doc.canResizeTable(1, TablePreviewDocument::c_maxColumns + 1));
    QVERIFY(!doc.canResizeTable(10, 31)); // 310 > 300
    QVERIFY(doc.canResizeTable(10, 30));  // 300 == c_maxCells

    const quint64 gen0 = doc.structureGeneration();
    QVERIFY(!doc.resizeTable(3, 2)); // unchanged is a no-op
    QCOMPARE(doc.structureGeneration(), gen0);

    // Grow rows and columns together.
    QVERIFY(doc.resizeTable(4, 3));
    QCOMPARE(doc.structureGeneration(), gen0 + 1);
    QCOMPARE(doc.rowCount(), 4);
    QCOMPARE(doc.columnCount(), 3);
    QCOMPARE(doc.columnAlignment(0), PreviewTableAlignment::Left);
    QCOMPARE(doc.columnAlignment(1), PreviewTableAlignment::Right);
    QCOMPARE(doc.columnAlignment(2), PreviewTableAlignment::None);
    QCOMPARE(doc.toMarkdown(), QStringLiteral("> | H1 | H2 |  |\n"
                                              "> | :--- | ---: | --- |\n"
                                              "> | R1C1 | R1C2 |  |\n"
                                              "> | R2C1 | R2C2 |  |\n"
                                              "> |  |  |  |"));

    // Shrink rows to header-only and columns to 1.
    QVERIFY(doc.resizeTable(1, 1));
    QCOMPARE(doc.rowCount(), 1);
    QCOMPARE(doc.columnCount(), 1);
    QCOMPARE(doc.toMarkdown(), QStringLiteral("> | H1 |\n"
                                              "> | :--- |"));
  }

  // 2. Mixed-axis boundary resize (1x200 -> 300x1) shrinks before growing.
  {
    TablePreviewDocument doc;
    QVector<QString> wideRow(200);
    wideRow[0] = QStringLiteral("Keep");
    QVector<PreviewTableAlignment> alignments(200, PreviewTableAlignment::None);
    doc.setTable(makeTable({wideRow}, alignments));
    QCOMPARE(doc.rowCount(), 1);
    QCOMPARE(doc.columnCount(), 200);
    QVERIFY(doc.resizeTable(300, 1));
    QCOMPARE(doc.rowCount(), 300);
    QCOMPARE(doc.columnCount(), 1);
    QCOMPARE(doc.cells().at(0).at(0), QStringLiteral("Keep"));
  }

  // 3. HTML table with merged cells: multi-row rowspan shrink, rectangular span clip,
  //    dropped origin, and growing columns beside a covered row.
  {
    TableSnapshotData data;
    data.m_syntax = PreviewTableSyntax::Html;
    data.m_markdownBacked = false;
    data.m_hasHeaderRow = true;
    data.m_columnCount = 4;
    data.m_cells = {
        {QStringLiteral("H1"), QStringLiteral("H2"), QStringLiteral("H3"), QStringLiteral("H4")},
        {QStringLiteral("V3"), QStringLiteral("BOX"), QString(), QStringLiteral("R1")},
        {QString(), QString(), QString(), QStringLiteral("R2")},
        {QString(), QStringLiteral("DROP"), QString(), QStringLiteral("R3")},
    };
    data.m_alignments = QVector<PreviewTableAlignment>(4, PreviewTableAlignment::None);
    data.m_rowPrefixes = QVector<QString>(4);
    data.m_gridRowCount = 4;
    data.m_gridColumnCount = 4;
    data.m_openTag = QStringLiteral("<table>");
    data.m_rowTags = QVector<QString>(4);
    data.m_cellTags = {
        {QStringLiteral("<th>"), QStringLiteral("<th>"), QStringLiteral("<th>"),
         QStringLiteral("<th>")},
        {QStringLiteral("<td rowspan=\"3\" data-k=\"v3\">"),
         QStringLiteral("<td rowspan=\"2\" colspan=\"2\" data-k=\"box\">"), QString(),
         QStringLiteral("<td data-k=\"r1\">")},
        {QString(), QString(), QString(), QStringLiteral("<td data-k=\"r2\">")},
        {QString(), QStringLiteral("<td colspan=\"2\" data-k=\"drop\">"), QString(),
         QStringLiteral("<td data-k=\"r3\">")},
    };
    const QVector<QVector<QPoint>> spans = {
        {QPoint(1, 1), QPoint(1, 1), QPoint(1, 1), QPoint(1, 1)},
        {QPoint(1, 3), QPoint(2, 2), QPoint(0, 0), QPoint(1, 1)},
        {QPoint(0, 0), QPoint(0, 0), QPoint(0, 0), QPoint(1, 1)},
        {QPoint(0, 0), QPoint(2, 1), QPoint(0, 0), QPoint(1, 1)},
    };
    data.m_slots.resize(16);
    for (int r = 0; r < 4; ++r) {
      for (int c = 0; c < 4; ++c) {
        const QPoint span = spans.at(r).at(c);
        if (span.x() <= 0 || span.y() <= 0) {
          continue;
        }
        for (int dr = 0; dr < span.y(); ++dr) {
          for (int dc = 0; dc < span.x(); ++dc) {
            auto &slot = data.m_slots[(r + dr) * 4 + c + dc];
            slot.m_originRow = r;
            slot.m_originColumn = c;
            slot.m_rowSpan = span.y();
            slot.m_colSpan = span.x();
          }
        }
      }
    }
    auto preview = PreviewBuilder::createTable(1, 0, 10, QStringLiteral("source"), data)
                       .staticCast<const TablePreview>();

    // Shrink to 2x2: removes 2 rows (clipping 3-row V3 to 1x1, dropping DROP),
    // removes 2 cols (clipping 2x2 BOX to 1x1).
    {
      TablePreviewDocument doc;
      doc.setTable(preview);
      QVERIFY(doc.resizeTable(2, 2));
      QCOMPARE(doc.rowCount(), 2);
      QCOMPARE(doc.columnCount(), 2);
      QCOMPARE(doc.rowSpanAt(1, 0), 1);
      QCOMPARE(doc.colSpanAt(1, 0), 1);
      QCOMPARE(doc.rowSpanAt(1, 1), 1);
      QCOMPARE(doc.colSpanAt(1, 1), 1);
      const QString html = doc.toMarkdown();
      QVERIFY2(html.contains(QStringLiteral("data-k=\"v3\"")), qPrintable(html));
      QVERIFY2(html.contains(QStringLiteral("V3")), qPrintable(html));
      QVERIFY2(html.contains(QStringLiteral("data-k=\"box\"")), qPrintable(html));
      QVERIFY2(html.contains(QStringLiteral("BOX")), qPrintable(html));
      QVERIFY2(!html.contains(QStringLiteral("DROP")), qPrintable(html));
      QVERIFY2(!html.contains(QStringLiteral("rowspan")), qPrintable(html));
      QVERIFY2(!html.contains(QStringLiteral("colspan")), qPrintable(html));
    }

    // Shrink to 3x2: V3 becomes rowspan=2, BOX becomes rowspan=2 colspan=1,
    // leaving row 2 completely covered by rowspans. Verify immediate serialization
    // and scanner round-trip BEFORE growing again.
    {
      TablePreviewDocument doc;
      doc.setTable(preview);
      QVERIFY(doc.resizeTable(3, 2));
      QCOMPARE(doc.rowCount(), 3);
      QCOMPARE(doc.columnCount(), 2);
      QCOMPARE(doc.rowSpanAt(1, 0), 2);
      QCOMPARE(doc.colSpanAt(1, 0), 1);
      QCOMPARE(doc.rowSpanAt(1, 1), 2);
      QCOMPARE(doc.colSpanAt(1, 1), 1);
      QVERIFY(!doc.isOrigin(2, 0));
      QVERIFY(!doc.isOrigin(2, 1));
      const QString clippedHtml = doc.toMarkdown();
      QVERIFY2(!clippedHtml.isEmpty(), "3x2 table with fully covered row 2 must serialize");
      QCOMPARE(doc.cells().at(1).at(0), QStringLiteral("V3"));
      QCOMPARE(doc.cells().at(1).at(1), QStringLiteral("BOX"));
      QVERIFY2(clippedHtml.contains(QStringLiteral("<td rowspan=\"2\" data-k=\"v3\">V3</td>")),
               qPrintable(clippedHtml));
      QVERIFY2(clippedHtml.contains(QStringLiteral("<td rowspan=\"2\" data-k=\"box\">BOX</td>")),
               qPrintable(clippedHtml));
      QVERIFY2(!clippedHtml.contains(QStringLiteral("colspan")), qPrintable(clippedHtml));

      // Now grow columns beside the fully covered row 2.
      QVERIFY(doc.resizeTable(3, 3));
      QCOMPARE(doc.rowCount(), 3);
      QCOMPARE(doc.columnCount(), 3);
      QCOMPARE(doc.rowSpanAt(1, 0), 2);
      QCOMPARE(doc.rowSpanAt(1, 1), 2);
      QVERIFY(doc.isOrigin(2, 2));
      QCOMPARE(doc.cells().at(1).at(0), QStringLiteral("V3"));
      QCOMPARE(doc.cells().at(1).at(1), QStringLiteral("BOX"));
      const QString grownHtml = doc.toMarkdown();
      QVERIFY2(!grownHtml.isEmpty(), "3x3 table after growing beside covered row must serialize");
      QVERIFY2(grownHtml.contains(QStringLiteral("<td rowspan=\"2\" data-k=\"v3\">V3</td>")),
               qPrintable(grownHtml));
      QVERIFY2(grownHtml.contains(QStringLiteral("<td rowspan=\"2\" data-k=\"box\">BOX</td>")),
               qPrintable(grownHtml));
    }
  }
}

void TestTablePreview::testResizeTableMenuDialogAndLifecycle() {
  auto withResizeDialog = [](TablePreviewSheet *p_sheet, int p_row, int p_col,
                             std::function<void(QDialog *)> p_onDialog) {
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
    QScopedPointer<QMenu> menu(menuForCell(p_sheet, p_row, p_col));
    QAction *action = actionNamed(menu.data(), "ResizeTable");
    QVERIFY(action && action->isEnabled());
    action->trigger();
  };

  // 1. Accept dialog via OK button resizes table, emits one structural commit;
  //    subsequent shrink clamps caret into remaining bounds.
  {
    SheetHarness harness(makeCommittableTable());
    auto sheet = harness.sheet();
    QVERIFY(sheet);
    showOffScreen(*harness.widget(), 600);
    settle();

    withResizeDialog(sheet, 1, 1, [](QDialog *p_dlg) {
      auto *rowSpin = p_dlg->findChild<QSpinBox *>(QStringLiteral("RowCountSpinBox"));
      auto *colSpin = p_dlg->findChild<QSpinBox *>(QStringLiteral("ColumnCountSpinBox"));
      auto *buttons = p_dlg->findChild<QDialogButtonBox *>(QStringLiteral("ResizeDialogButtons"));
      QVERIFY(rowSpin && colSpin && buttons);
      QCOMPARE(rowSpin->value(), 2);
      QCOMPARE(colSpin->value(), 2);
      QPushButton *okBtn = buttons->button(QDialogButtonBox::Ok);
      QVERIFY(okBtn && okBtn->isEnabled());

      // Exceeding c_maxCells disables OK.
      rowSpin->setValue(30);
      colSpin->setValue(11);
      QVERIFY(!okBtn->isEnabled());

      // Valid size re-enables OK.
      rowSpin->setValue(3);
      colSpin->setValue(3);
      QVERIFY(okBtn->isEnabled());
      okBtn->click();
    });

    QCOMPARE(tableOf(sheet->document())->rows(), 3);
    QCOMPARE(tableOf(sheet->document())->columns(), 3);
    waitForCommit();
    QCOMPARE(harness.requestCount(), 1);
    QCOMPARE(harness.lastRequest(), QStringLiteral("| h1 | h2 |  |\n"
                                                   "| --- | --- | --- |\n"
                                                   "| a | b |  |\n"
                                                   "|  |  |  |"));

    // Shrink from bottom-right cell (2, 2) to 1x1 -> caret clamps to (0, 0).
    withResizeDialog(sheet, 2, 2, [](QDialog *p_dlg) {
      auto *rowSpin = p_dlg->findChild<QSpinBox *>(QStringLiteral("RowCountSpinBox"));
      auto *colSpin = p_dlg->findChild<QSpinBox *>(QStringLiteral("ColumnCountSpinBox"));
      QVERIFY(rowSpin && colSpin);
      rowSpin->setValue(1);
      colSpin->setValue(1);
      p_dlg->accept();
    });
    QCOMPARE(tableOf(sheet->document())->rows(), 1);
    QCOMPARE(tableOf(sheet->document())->columns(), 1);
    const QTextTableCell caretCell =
        tableOf(sheet->document())->cellAt(sheet->textCursor().position());
    QVERIFY(caretCell.isValid());
    QCOMPARE(caretCell.row(), 0);
    QCOMPARE(caretCell.column(), 0);
  }

  // 2. Cancel dialog via Cancel button or unchanged dimensions produces no commit.
  {
    SheetHarness harness(makeCommittableTable());
    auto sheet = harness.sheet();
    QVERIFY(sheet);
    showOffScreen(*harness.widget(), 600);
    settle();

    withResizeDialog(sheet, 1, 1, [](QDialog *p_dlg) {
      auto *rowSpin = p_dlg->findChild<QSpinBox *>(QStringLiteral("RowCountSpinBox"));
      auto *buttons = p_dlg->findChild<QDialogButtonBox *>(QStringLiteral("ResizeDialogButtons"));
      QVERIFY(rowSpin && buttons);
      rowSpin->setValue(4);
      QPushButton *cancelBtn = buttons->button(QDialogButtonBox::Cancel);
      QVERIFY(cancelBtn);
      cancelBtn->click();
    });
    QCOMPARE(tableOf(sheet->document())->rows(), 2);
    QCOMPARE(harness.requestCount(), 0);

    // Accept unchanged dimensions -> no-op.
    withResizeDialog(sheet, 1, 1, [](QDialog *p_dlg) { p_dlg->accept(); });
    waitForCommit();
    QCOMPARE(harness.requestCount(), 0);
  }

  // 3. Revoking authority while dialog is open closes dialog and prevents mutation.
  {
    SheetHarness harness(makeCommittableTable());
    auto sheet = harness.sheet();
    auto widget = harness.widget();
    QVERIFY(sheet && widget);
    showOffScreen(*widget, 600);
    settle();

    withResizeDialog(sheet, 1, 1, [widget](QDialog *p_dlg) {
      auto *rowSpin = p_dlg->findChild<QSpinBox *>(QStringLiteral("RowCountSpinBox"));
      QVERIFY(rowSpin);
      rowSpin->setValue(5);
      widget->revokeAuthority();
    });
    QCOMPARE(tableOf(sheet->document())->rows(), 2);
    QCOMPARE(harness.requestCount(), 0);
  }

  // 4. Document rebuild while dialog is open ignores stale accepted resize.
  {
    SheetHarness harness(makeCommittableTable());
    auto sheet = harness.sheet();
    auto widget = harness.widget();
    QVERIFY(sheet && widget);
    showOffScreen(*widget, 600);
    settle();

    withResizeDialog(sheet, 1, 1, [&harness](QDialog *p_dlg) {
      auto *rowSpin = p_dlg->findChild<QSpinBox *>(QStringLiteral("RowCountSpinBox"));
      QVERIFY(rowSpin);
      rowSpin->setValue(5);
      QVector<QVector<QString>> replacement = {{QStringLiteral("x"), QStringLiteral("y")},
                                               {QStringLiteral("1"), QStringLiteral("2")}};
      QVERIFY(harness.deliver(makeSnapshot(
          replacement, {PreviewTableAlignment::None, PreviewTableAlignment::None}, 2)));
      p_dlg->accept();
    });
    QCOMPARE(tableOf(sheet->document())->rows(), 2);
    QCOMPARE(cellText(sheet->document(), 0, 0), QStringLiteral("x"));
  }
}

void TestTablePreview::testMoveRowAndColumnMenuActions() {
  const QVector<QVector<QString>> cells = {
      {QStringLiteral("Left"), QStringLiteral("Center"), QStringLiteral("Right")},
      {QStringLiteral("r1a"), QStringLiteral("r1b"), QStringLiteral("r1c")},
      {QStringLiteral("r2a"), QStringLiteral("r2b"), QStringLiteral("r2c")},
  };
  const QVector<PreviewTableAlignment> alignments = {
      PreviewTableAlignment::Left, PreviewTableAlignment::Center, PreviewTableAlignment::Right};
  SheetHarness harness(makeSnapshot(cells, alignments));
  auto sheet = harness.sheet();
  QVERIFY(sheet);
  showOffScreen(*harness.widget(), 600);
  settle();

  auto verifyCaret = [sheet](int p_row, int p_column) {
    QTextTable *table = tableOf(sheet->document());
    QVERIFY(table);
    const QTextTableCell cell = table->cellAt(sheet->textCursor().position());
    QVERIFY(cell.isValid());
    QCOMPARE(cell.row(), p_row);
    QCOMPARE(cell.column(), p_column);
  };

  // Boundary checks in header row (0, 0) and last cell (2, 2).
  {
    QScopedPointer<QMenu> menu(menuForCell(sheet, 0, 0));
    QVERIFY(!actionNamed(menu.data(), "MoveRowUp")->isEnabled());
    QVERIFY(!actionNamed(menu.data(), "MoveRowDown")->isEnabled());
    QVERIFY(!actionNamed(menu.data(), "MoveColumnLeft")->isEnabled());
    QVERIFY(actionNamed(menu.data(), "MoveColumnRight")->isEnabled());
  }
  {
    QScopedPointer<QMenu> menu(menuForCell(sheet, 2, 2));
    QVERIFY(actionNamed(menu.data(), "MoveRowUp")->isEnabled());
    QVERIFY(!actionNamed(menu.data(), "MoveRowDown")->isEnabled());
    QVERIFY(actionNamed(menu.data(), "MoveColumnLeft")->isEnabled());
    QVERIFY(!actionNamed(menu.data(), "MoveColumnRight")->isEnabled());
  }

  // Move Row Down from (1, 1) -> caret follows to (2, 1).
  {
    QScopedPointer<QMenu> menu(menuForCell(sheet, 1, 1));
    QVERIFY(!actionNamed(menu.data(), "MoveRowUp")->isEnabled());
    QVERIFY(actionNamed(menu.data(), "MoveRowDown")->isEnabled());
    actionNamed(menu.data(), "MoveRowDown")->trigger();
  }
  verifyCaret(2, 1);
  QCOMPARE(cellText(sheet->document(), 1, 1), QStringLiteral("r2b"));
  QCOMPARE(cellText(sheet->document(), 2, 1), QStringLiteral("r1b"));

  // Move Row Up from (2, 1) -> caret returns to (1, 1).
  {
    QScopedPointer<QMenu> menu(menuForCell(sheet, 2, 1));
    actionNamed(menu.data(), "MoveRowUp")->trigger();
  }
  verifyCaret(1, 1);
  QCOMPARE(cellText(sheet->document(), 1, 1), QStringLiteral("r1b"));

  // Move Column Left from (1, 1) -> caret follows to (1, 0).
  {
    QScopedPointer<QMenu> menu(menuForCell(sheet, 1, 1));
    actionNamed(menu.data(), "MoveColumnLeft")->trigger();
  }
  verifyCaret(1, 0);
  QCOMPARE(cellText(sheet->document(), 0, 0), QStringLiteral("Center"));
  QCOMPARE(cellText(sheet->document(), 0, 1), QStringLiteral("Left"));

  // Move Column Right from (1, 0) -> caret returns to (1, 1), then commit.
  {
    QScopedPointer<QMenu> menu(menuForCell(sheet, 1, 0));
    actionNamed(menu.data(), "MoveColumnRight")->trigger();
  }
  verifyCaret(1, 1);
  QCOMPARE(cellText(sheet->document(), 0, 0), QStringLiteral("Left"));
  QCOMPARE(cellText(sheet->document(), 0, 1), QStringLiteral("Center"));

  // Perform one net move and verify commit delivers updated Markdown.
  {
    QScopedPointer<QMenu> menu(menuForCell(sheet, 1, 1));
    actionNamed(menu.data(), "MoveRowDown")->trigger();
  }
  waitForCommit();
  QVERIFY(harness.requestCount() >= 1);
  QCOMPARE(harness.lastRequest(), QStringLiteral("| Left | Center | Right |\n"
                                                 "| :--- | :---: | ---: |\n"
                                                 "| r2a | r2b | r2c |\n"
                                                 "| r1a | r1b | r1c |"));
}

// ---------------------------------------------------------------------------
// Palette
// ---------------------------------------------------------------------------

void TestTablePreview::testDarkPaletteReachesTheSheet() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  QPalette dark;
  dark.setColor(QPalette::Text, QColor(230, 230, 230));
  dark.setColor(QPalette::Base, QColor(30, 30, 30));
  dark.setColor(QPalette::Mid, QColor(90, 90, 90));
  dark.setColor(QPalette::Highlight, QColor(0, 90, 180));
  dark.setColor(QPalette::HighlightedText, QColor(255, 255, 255));
  widget->setPalette(dark);
  settle();

  // The host propagates only the editor font, so every colour has to be
  // resolved from the sheet's own effective palette.
  QCOMPARE(sheet->palette().color(QPalette::Text), QColor(230, 230, 230));
  QCOMPARE(sheet->palette().color(QPalette::Highlight), QColor(0, 90, 180));
  QCOMPARE(sheet->palette().color(QPalette::HighlightedText), QColor(255, 255, 255));

  // The band belongs to the editor: a sheet which filled its own background
  // would paint an opaque rectangle over whatever the editor draws there.
  QCOMPARE(sheet->palette().color(QPalette::Base).alpha(), 0);
  QVERIFY(!sheet->viewport()->autoFillBackground());

  // Without a TABLEBORDER foreground, the grid follows the readable text colour.
  QTextTable *table = tableOf(sheet->document());
  QVERIFY(table);
  QCOMPARE(table->format().toTableFormat().borderBrush(), dark.brush(QPalette::Text));

  // A later theme change still reaches the sheet: applying a palette must not
  // pin it to the one it was given.
  QPalette light = dark;
  light.setColor(QPalette::Text, QColor(20, 20, 20));
  light.setColor(QPalette::Mid, QColor(200, 200, 200));
  widget->setPalette(light);
  settle();

  QCOMPARE(sheet->palette().color(QPalette::Text), QColor(20, 20, 20));
  QCOMPARE(table->format().toTableFormat().borderBrush(), light.brush(QPalette::Text));
}

void TestTablePreview::testTableBorderStyleAndFallback() {
  const auto snapshot = makeCommittableTable();
  QVector<QTextCharFormat> styles(Theme::MaxMarkdownSyntaxStyle);
  styles[Theme::TABLEBORDER].setForeground(Qt::green);
  styles[Theme::TABLEBORDER].setBackground(Qt::red);

  // The factory supplies syntax styles before the first table is bound.
  TablePreviewWidget initial(nullptr, nullptr);
  initial.setSyntaxStyles(styles);
  QVERIFY(initial.setPreview(snapshot));
  auto initialSheet = sheetOf(initial);
  QVERIFY(initialSheet);
  auto initialTable = tableOf(initialSheet->document());
  QVERIFY(initialTable);
  QCOMPARE(initialTable->format().toTableFormat().borderBrush().color(), QColor(Qt::green));

  SheetHarness harness(snapshot);
  auto widget = harness.widget();
  auto sheet = harness.sheet();
  QVERIFY(sheet);
  auto document = sheet->tableDocument();
  QVERIFY(document);
  auto table = document->table();
  QVERIFY(table);
  QPalette palette;
  palette.setColor(QPalette::Text, QColor(230, 230, 230));
  palette.setColor(QPalette::Mid, QColor(30, 30, 30));
  widget->setPalette(palette);
  widget->setSyntaxStyles(styles);
  QCOMPARE(table->format().toTableFormat().borderBrush().color(), QColor(Qt::green));

  // A palette update must not override an explicit syntax foreground.
  palette.setColor(QPalette::Text, QColor(20, 20, 20));
  widget->setPalette(palette);
  QCOMPARE(table->format().toTableFormat().borderBrush().color(), QColor(Qt::green));

  const auto cell = table->cellAt(1, 0);
  QTextCursor cursor = cell.firstCursorPosition();
  cursor.setPosition(cell.lastCursorPosition().position(), QTextCursor::KeepAnchor);
  const QString edited = QStringLiteral("uncommitted");
  sheet->setTextCursor(cursor);
  cursor.insertText(edited);
  cursor.setPosition(cell.firstCursorPosition().position(), QTextCursor::KeepAnchor);
  sheet->setTextCursor(cursor);
  const int caret = cursor.position();
  const int anchor = cursor.anchor();
  const QString selected = cursor.selectedText();
  const QString source = document->toMarkdown();
  QCOMPARE(harness.requestCount(), 0);

  styles[Theme::TABLEBORDER].setForeground(Qt::blue);
  widget->setSyntaxStyles(styles);
  QCOMPARE(table->format().toTableFormat().borderBrush().color(), QColor(Qt::blue));
  QCOMPARE(sheet->textCursor().position(), caret);
  QCOMPARE(sheet->textCursor().anchor(), anchor);
  QCOMPARE(sheet->textCursor().selectedText(), selected);
  QCOMPARE(cellText(sheet->document(), 1, 0), edited);
  QCOMPARE(document->toMarkdown(), source);
  QCOMPARE(harness.requestCount(), 0);
  QCOMPARE(harness.boundSource(), snapshot->sourceMarkdown());

  // A background-only style is not a border colour.
  styles[Theme::TABLEBORDER].clearForeground();
  widget->setSyntaxStyles(styles);
  QCOMPARE(table->format().toTableFormat().borderBrush(), palette.brush(QPalette::Text));
  palette.setColor(QPalette::Text, QColor(210, 210, 210));
  widget->setPalette(palette);
  QCOMPARE(table->format().toTableFormat().borderBrush(), palette.brush(QPalette::Text));

  // Older/partial style arrays may not contain the TABLEBORDER slot at all.
  styles.resize(Theme::TABLEBORDER);
  widget->setSyntaxStyles(styles);
  QCOMPARE(table->format().toTableFormat().borderBrush(), palette.brush(QPalette::Text));
  widget->setSyntaxStyles({});
  QCOMPARE(table->format().toTableFormat().borderBrush(), palette.brush(QPalette::Text));
}

void TestTablePreview::testTableHeaderFormatAndPainting() {
  const auto snapshot = makeCommittableTable();
  SheetHarness harness(snapshot);
  auto widget = harness.widget();
  auto sheet = harness.sheet();
  QVERIFY(sheet);
  auto document = sheet->tableDocument();
  QVERIFY(document);
  auto table = document->table();
  QVERIFY(table);

  // Default header: bold text, no cell background.
  QCOMPARE(table->cellAt(0, 0).format().background().style(), Qt::NoBrush);
  QCOMPARE(formatAt(sheet->document(), 0, 0, 0).fontWeight(), int(QFont::Bold));
  QCOMPARE(table->cellAt(1, 0).format().background().style(), Qt::NoBrush);

  // Apply a themed header format with background + foreground (bold omitted -> stays bold).
  QTextCharFormat headerFmt;
  const QColor headerBg(0xE8, 0xF0, 0xFE);
  const QColor headerFg(0x1A, 0x3B, 0x5D);
  headerFmt.setBackground(headerBg);
  headerFmt.setForeground(headerFg);
  widget->setHeaderFormat(headerFmt);

  QCOMPARE(table->cellAt(0, 0).format().background().color(), headerBg);
  QCOMPARE(table->cellAt(0, 1).format().background().color(), headerBg);
  QCOMPARE(table->cellAt(1, 0).format().background().style(), Qt::NoBrush);
  QCOMPARE(formatAt(sheet->document(), 0, 0, 0).foreground().color(), headerFg);
  QCOMPARE(formatAt(sheet->document(), 0, 0, 0).fontWeight(), int(QFont::Bold));
  // Background belongs on the cell box, not on the text run.
  QCOMPARE(formatAt(sheet->document(), 0, 0, 0).background().style(), Qt::NoBrush);

  // Render the sheet and verify actual painted pixels in header padding vs body padding.
  widget->resize(480, 200);
  widget->show();
  settle();
  QImage canvas(sheet->viewport()->size(), QImage::Format_ARGB32_Premultiplied);
  canvas.fill(Qt::white);
  sheet->viewport()->render(&canvas, QPoint(), QRegion(), QWidget::DrawChildren);
  const auto headerBlock = table->cellAt(0, 0).firstCursorPosition().block();
  const auto bodyBlock = table->cellAt(1, 0).firstCursorPosition().block();
  const QRectF headerRect = document->documentLayout()->blockBoundingRect(headerBlock);
  const QRectF bodyRect = document->documentLayout()->blockBoundingRect(bodyBlock);
  // Sample inside the cell's top padding (above the text baseline, below the border).
  const QPoint headerSample(int(headerRect.left()) + 2, int(headerRect.top()) - 2);
  const QPoint bodySample(int(bodyRect.left()) + 2, int(bodyRect.top()) - 2);
  QCOMPARE(canvas.pixelColor(headerSample), headerBg);
  QCOMPARE(canvas.pixelColor(bodySample), QColor(Qt::white));
  // Calling setHeaderFormat() with an identical format is a no-op (no document revision bump).
  const int revBefore = sheet->document()->revision();
  widget->setHeaderFormat(headerFmt);
  QCOMPARE(sheet->document()->revision(), revBefore);

  // Explicit bold: false overrides default bold, and live edit/caret survive a theme change.
  const auto bodyCell = table->cellAt(1, 0);
  QTextCursor cursor = bodyCell.firstCursorPosition();
  cursor.setPosition(bodyCell.lastPosition(), QTextCursor::KeepAnchor);
  sheet->setTextCursor(cursor);
  cursor.insertText(QStringLiteral("keep"));
  const int caret = sheet->textCursor().position();

  QTextCharFormat nonBoldHeader;
  const QColor nextBg(0xDD, 0xEE, 0xDD);
  nonBoldHeader.setBackground(nextBg);
  nonBoldHeader.setFontWeight(QFont::Normal);
  widget->setHeaderFormat(nonBoldHeader);
  QCOMPARE(table->cellAt(0, 0).format().background().color(), nextBg);
  QCOMPARE(formatAt(sheet->document(), 0, 0, 0).fontWeight(), int(QFont::Normal));
  QCOMPARE(cellText(sheet->document(), 1, 0), QStringLiteral("keep"));
  QCOMPARE(sheet->textCursor().position(), caret);

  // Resetting to an empty format clears background and restores default bold.
  widget->setHeaderFormat(QTextCharFormat());
  QCOMPARE(table->cellAt(0, 0).format().background().style(), Qt::NoBrush);
  QCOMPARE(formatAt(sheet->document(), 0, 0, 0).fontWeight(), int(QFont::Bold));
}

// ---------------------------------------------------------------------------
// Merge, split, and the HTML write-back they force
// ---------------------------------------------------------------------------

namespace {
// An HTML-syntax snapshot over an explicit logical grid.
//
// @p_spans carries (colSpan, rowSpan) at each ORIGIN and (0, 0) at a covered
// slot, exactly as TableSnapshotData spells it.
QSharedPointer<const TablePreview>
makeHtmlSnapshot(const QVector<QVector<QString>> &p_cells, const QVector<QVector<QPoint>> &p_spans,
                 bool p_hasHeaderRow, bool p_markdownBacked,
                 const QVector<QVector<QString>> &p_cellTags = QVector<QVector<QString>>()) {
  const int rows = p_cells.size();
  const int columns = rows > 0 ? p_cells.first().size() : 0;

  TableSnapshotData data;
  data.m_syntax = PreviewTableSyntax::Html;
  data.m_markdownBacked = p_markdownBacked;
  data.m_hasHeaderRow = p_hasHeaderRow;
  data.m_columnCount = columns;
  data.m_cells = p_cells;
  data.m_alignments = QVector<PreviewTableAlignment>(columns, PreviewTableAlignment::None);
  data.m_rowPrefixes = QVector<QString>(rows);
  data.m_gridRowCount = rows;
  data.m_gridColumnCount = columns;
  data.m_openTag = QStringLiteral("<table>");
  data.m_rowTags = QVector<QString>(rows);
  data.m_cellTags = p_cellTags.isEmpty()
                        ? QVector<QVector<QString>>(rows, QVector<QString>(columns))
                        : p_cellTags;

  data.m_slots.resize(rows * columns);
  for (int r = 0; r < rows; ++r) {
    for (int c = 0; c < columns; ++c) {
      const QPoint span = p_spans.at(r).at(c);
      if (span.x() <= 0 || span.y() <= 0) {
        continue;
      }
      for (int dr = 0; dr < span.y(); ++dr) {
        for (int dc = 0; dc < span.x(); ++dc) {
          auto &slot = data.m_slots[(r + dr) * columns + c + dc];
          slot.m_originRow = r;
          slot.m_originColumn = c;
          slot.m_rowSpan = span.y();
          slot.m_colSpan = span.x();
        }
      }
    }
  }

  return PreviewBuilder::createTable(1, 0, 10, QStringLiteral("source"), data)
      .staticCast<const TablePreview>();
}

// Select the grid rectangle [p_top, p_left] .. [p_bottom, p_right] as a cell
// rectangle, which is what QTextCursor calls a COMPLEX selection.
QTextCursor selectCells(const TablePreviewDocument &p_document, int p_top, int p_left, int p_bottom,
                        int p_right) {
  QTextTable *table = p_document.table();
  QTextCursor cursor = table->cellAt(p_top, p_left).firstCursorPosition();
  cursor.setPosition(table->cellAt(p_bottom, p_right).lastCursorPosition().position(),
                     QTextCursor::KeepAnchor);
  return cursor;
}
} // namespace

void TestTablePreview::testHtmlSnapshotBuildsSpanningGrid() {
  // A 2x2 grid whose first row is one cell spanning both columns.
  QVector<QVector<QString>> cells{{QStringLiteral("wide"), QString()},
                                  {QStringLiteral("a"), QStringLiteral("b")}};
  QVector<QVector<QPoint>> spans{{QPoint(2, 1), QPoint(0, 0)}, {QPoint(1, 1), QPoint(1, 1)}};

  TablePreviewDocument document;
  document.setTable(makeHtmlSnapshot(cells, spans, false, false));

  QCOMPARE(document.rowCount(), 2);
  QCOMPARE(document.columnCount(), 2);
  QVERIFY(document.isOrigin(0, 0));
  QVERIFY(!document.isOrigin(0, 1));
  QCOMPARE(document.colSpanAt(0, 0), 2);
  QCOMPARE(document.colSpanAt(0, 1), 2);
  QVERIFY(document.hasMergedCells());
  QVERIFY(document.isColumnSpanned(0));

  // cells() projects the grid: the origin's text at its origin slot and an
  // EMPTY string at every covered slot.
  QCOMPARE(document.cells(), cells);

  // An all-`td` table has no header row at all, so nothing is bolded.
  QVERIFY(!document.hasHeaderRow());
  QCOMPARE(document.document()->rootFrame()->childFrames().size(), 1);
}

void TestTablePreview::testStructuralChangesReuseCellHighlighting() {
  // Exercise both conversion from a pipe table and preservation of authored
  // HTML metadata. In both cases the widget owns the coherent-change refresh.
  for (bool html : {false, true}) {
    auto styles = makeSyntaxStyles(Qt::red);
    styles[STYLE_CODE].setForeground(Qt::blue);
    TablePreviewWidget widget(nullptr, nullptr);
    widget.setSyntaxStyles(styles);
    QSharedPointer<const TablePreview> snapshot;
    if (html) {
      const QVector<QVector<QPoint>> spans{{QPoint(1, 1), QPoint(1, 1)},
                                           {QPoint(1, 1), QPoint(1, 1)}};
      const QVector<QVector<QString>> tags{{QStringLiteral("<th>"), QStringLiteral("<th>")},
                                           {QStringLiteral("<td class=\"keep\" data-x=\"1\">"),
                                            QStringLiteral("<td class=\"other\">")}};
      snapshot = makeHtmlSnapshot(syntaxCells(), spans, true, true, tags);
    } else {
      snapshot =
          makeSnapshot(syntaxCells(), {PreviewTableAlignment::Left, PreviewTableAlignment::Left});
    }
    QVERIFY(widget.setPreview(snapshot));
    auto sheet = sheetOf(widget);
    QVERIFY(sheet);
    auto document = sheet->tableDocument();
    QVERIFY(document);
    quint64 parses = md::inlineSnippetParseCount();
    QCOMPARE(formatAt(sheet->document(), 1, 0, 2).foreground().color(), QColor(Qt::red));
    QCOMPARE(formatAt(sheet->document(), 1, 1, 1).foreground().color(), QColor(Qt::blue));

    QVERIFY(document->insertRow(1));
    QCOMPARE(md::inlineSnippetParseCount(), parses);
    QCOMPARE(cellText(sheet->document(), 2, 0), QStringLiteral("**a**"));
    QCOMPARE(formatAt(sheet->document(), 2, 0, 2).foreground().color(), QColor(Qt::red));
    QVERIFY(document->insertColumn(0));
    QCOMPARE(md::inlineSnippetParseCount(), parses);
    QCOMPARE(cellText(sheet->document(), 2, 2), QStringLiteral("`b`"));
    QCOMPARE(formatAt(sheet->document(), 2, 1, 2).foreground().color(), QColor(Qt::red));
    QCOMPARE(formatAt(sheet->document(), 2, 2, 1).foreground().color(), QColor(Qt::blue));
    QVERIFY(document->removeRow(1));
    QCOMPARE(md::inlineSnippetParseCount(), parses);
    QCOMPARE(formatAt(sheet->document(), 1, 1, 2).foreground().color(), QColor(Qt::red));
    QVERIFY(document->removeColumn(0));
    QCOMPARE(md::inlineSnippetParseCount(), parses);
    QCOMPARE(document->cells(), syntaxCells());
    QCOMPARE(formatAt(sheet->document(), 1, 0, 2).foreground().color(), QColor(Qt::red));
    QCOMPARE(formatAt(sheet->document(), 1, 1, 1).foreground().color(), QColor(Qt::blue));
    if (html) {
      const QString shifted = document->toMarkdown();
      QVERIFY2(shifted.contains(QStringLiteral("class=\"keep\"")), qPrintable(shifted));
      QVERIFY2(shifted.contains(QStringLiteral("data-x=\"1\"")), qPrintable(shifted));
      QVERIFY2(shifted.contains(QStringLiteral("class=\"other\"")), qPrintable(shifted));
    }

    // Text added AFTER a nested structural edit still belongs to the one
    // outer change. Refreshing at insertRow() alone would miss this new cell.
    QTextCursor edit(sheet->document());
    edit.beginEditBlock();
    const bool inserted = document->insertRow(1);
    if (inserted) {
      document->table()->cellAt(1, 0).firstCursorPosition().insertText(
          QStringLiteral("`late`"), document->baselineCellFormat(1));
    }
    edit.endEditBlock();
    QVERIFY(inserted);
    QCOMPARE(md::inlineSnippetParseCount(), parses + 1);
    ++parses;
    QCOMPARE(cellText(sheet->document(), 1, 0), QStringLiteral("`late`"));
    QCOMPARE(formatAt(sheet->document(), 1, 0, 1).foreground().color(), QColor(Qt::blue));
    QCOMPARE(formatAt(sheet->document(), 2, 0, 2).foreground().color(), QColor(Qt::red));
    QCOMPARE(formatAt(sheet->document(), 2, 1, 1).foreground().color(), QColor(Qt::blue));
    QVERIFY(document->removeRow(1));
    QCOMPARE(md::inlineSnippetParseCount(), parses);

    QVERIFY(document->mergeCells(selectCells(*document, 1, 0, 1, 1)));
    QCOMPARE(md::inlineSnippetParseCount(), parses + 1);
    ++parses;
    const QString joined = QStringLiteral("**a** `b`");
    QCOMPARE(cellText(sheet->document(), 1, 0), joined);
    QCOMPARE(document->colSpanAt(1, 0), 2);
    QVERIFY(!document->isOrigin(1, 1));
    for (int i = 0; i < 5; ++i) {
      QCOMPARE(formatAt(sheet->document(), 1, 0, i).foreground().color(), QColor(Qt::red));
      QCOMPARE(formatAt(sheet->document(), 1, 0, i).fontWeight(), static_cast<int>(QFont::Bold));
    }
    QVERIFY(!formatAt(sheet->document(), 1, 0, 5).hasProperty(QTextFormat::ForegroundBrush));
    for (int i = 6; i < joined.size(); ++i) {
      QCOMPARE(formatAt(sheet->document(), 1, 0, i).foreground().color(), QColor(Qt::blue));
      QVERIFY(formatAt(sheet->document(), 1, 0, i).fontWeight() != QFont::Bold);
    }
    QCOMPARE(document->syntax(), PreviewTableSyntax::Html);
    QVERIFY(document->isMarkdownBacked());
    const QString merged = document->toMarkdown();
    QVERIFY2(merged.contains(QStringLiteral("colspan=\"2\"")), qPrintable(merged));
    const auto rescanned = scanHtmlTables(merged, 0, nullptr);
    QCOMPARE(rescanned.size(), 1);
    QVERIFY(rescanned.first().cellAt(1, 0));
    QCOMPARE(rescanned.first().cellAt(1, 0)->m_payload, joined);
    if (html) {
      QVERIFY2(merged.contains(QStringLiteral("class=\"keep\"")), qPrintable(merged));
      QVERIFY2(merged.contains(QStringLiteral("data-x=\"1\"")), qPrintable(merged));
      QVERIFY2(!merged.contains(QStringLiteral("class=\"other\"")), qPrintable(merged));
    }

    QVERIFY(document->splitCell(1, 0));
    QCOMPARE(md::inlineSnippetParseCount(), parses);
    QVERIFY(document->isOrigin(1, 1));
    QVERIFY(cellText(sheet->document(), 1, 1).isEmpty());
    const QTextCursor exposed = document->table()->cellAt(1, 1).firstCursorPosition();
    QVERIFY(!exposed.charFormat().hasProperty(QTextFormat::ForegroundBrush));
    QVERIFY(!exposed.blockCharFormat().hasProperty(QTextFormat::ForegroundBrush));
    QVERIFY(exposed.charFormat().fontWeight() != QFont::Bold);
    QCOMPARE(cellText(sheet->document(), 1, 0), joined);
    QCOMPARE(formatAt(sheet->document(), 1, 0, 2).foreground().color(), QColor(Qt::red));
    QCOMPARE(formatAt(sheet->document(), 1, 0, 7).foreground().color(), QColor(Qt::blue));
    QCOMPARE(document->syntax(), PreviewTableSyntax::Html);
    const QString split = document->toMarkdown();
    QCOMPARE(scanHtmlTables(split, 0, nullptr).size(), 1);
    if (html) {
      QVERIFY2(split.contains(QStringLiteral("class=\"keep\"")), qPrintable(split));
      QVERIFY2(split.contains(QStringLiteral("data-x=\"1\"")), qPrintable(split));
    }
    document->refreshCellSyntaxFormats();
    QCOMPARE(md::inlineSnippetParseCount(), parses);
  }
}

void TestTablePreview::testMergeJoinsTextAndConvertsToHtml() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("h1"), QStringLiteral("h2")});
  cells.append({QStringLiteral("a"), QStringLiteral("b")});

  TablePreviewDocument document;
  document.setTable(makeTable(cells, {PreviewTableAlignment::None, PreviewTableAlignment::None}));
  QCOMPARE(document.syntax(), PreviewTableSyntax::Markdown);

  const QTextCursor selection = selectCells(document, 1, 0, 1, 1);
  QVERIFY(document.canMergeCells(selection));
  QVERIFY(document.mergeCells(selection));

  // Decision D-k: the non-empty texts in grid order, joined with ONE space -
  // never QTextTable::mergeCells()' own concatenation, which introduces
  // paragraph breaks the serializer rejects.
  QCOMPARE(document.cells().at(1).at(0), QStringLiteral("a b"));
  QVERIFY(document.cells().at(1).at(1).isEmpty());
  QCOMPARE(document.colSpanAt(1, 0), 2);

  // Decision D-h / D-e: the first merge converts the table to HTML, and it
  // stays HTML.
  QCOMPARE(document.syntax(), PreviewTableSyntax::Html);
  const QString source = document.toMarkdown();
  QVERIFY2(source.startsWith(QStringLiteral("<table>")), qPrintable(source));
  QVERIFY2(source.contains(QStringLiteral("colspan=\"2\"")), qPrintable(source));
  // Every cell of the pipe table it came from is Markdown source, so the
  // converted table is Markdown-backed and carries a payload per cell.
  QVERIFY2(source.contains(QStringLiteral("<!--vte-md:a b-->")), qPrintable(source));

  // And what it emits is inside the canonical subset the scanner accepts, which
  // is what makes the commit recoverable at all.
  const auto rescanned = vte::scanHtmlTables(source, 0, nullptr);
  QCOMPARE(rescanned.size(), 1);
  QCOMPARE(rescanned.first().m_rowCount, 2);
  QCOMPARE(rescanned.first().m_columnCount, 2);
  QVERIFY(rescanned.first().m_anyPayloadPresent);
  QVERIFY(!rescanned.first().m_anyPayloadMalformed);

  // Splitting every merge does NOT convert it back (D-e).
  QVERIFY(document.splitCell(1, 0));
  QVERIFY(!document.hasMergedCells());
  QCOMPARE(document.syntax(), PreviewTableSyntax::Html);
  QVERIFY(document.toMarkdown().startsWith(QStringLiteral("<table>")));
}

void TestTablePreview::testMergedCellMathRoundTrip() {
  TablePreviewDocument document;
  document.setTable(makeTable(
      {{QStringLiteral("h1"), QStringLiteral("h2")}, {QStringLiteral("$p_1$"), QString()}},
      {PreviewTableAlignment::None, PreviewTableAlignment::None}));
  QVERIFY(document.mergeCells(selectCells(document, 1, 0, 1, 1)));
  QCOMPARE(document.cells().at(1).at(0), QStringLiteral("$p_1$"));
  QVERIFY(document.cells().at(1).at(1).isEmpty());
  QCOMPARE(document.colSpanAt(1, 0), 2);

  const QString source = document.toMarkdown();
  const auto scanned = scanHtmlTables(source, 0, nullptr);
  QCOMPARE(scanned.size(), 1);
  QCOMPARE(scanned.first().m_rowCount, 2);
  QCOMPARE(scanned.first().m_columnCount, 2);
  QVERIFY(scanned.first().m_anyPayloadPresent);
  QVERIFY(!scanned.first().m_anyPayloadMalformed);
  const auto *origin = scanned.first().cellAt(1, 0);
  QVERIFY(origin);
  QCOMPARE(origin->m_colSpan, 2);
  QCOMPARE(origin->m_payload, QStringLiteral("$p_1$"));
  QCOMPARE(origin->m_inner,
           QStringLiteral("<!--vte-md:$p_1$--><eq class=\"tex-to-render\">$p_1$</eq>"));

  const auto parsed = md::walkAndConvert(source.toUtf8(), source.count(QLatin1Char('\n')) + 1);
  QCOMPARE(parsed.tableElements.size(), 1);
  const auto &table = parsed.tableElements.first();
  QCOMPARE(table.m_syntax, md::TableElement::Syntax::Html);
  QVERIFY(table.m_markdownBacked);
  QCOMPARE(table.m_rows.at(1).m_cells.at(0), QStringLiteral("$p_1$"));
  QCOMPARE(table.m_rows.at(1).m_colSpans.at(0), 2);

  QString altered = source;
  altered.replace(QStringLiteral(">$p_1$</eq>"), QStringLiteral(">$q_2$</eq>"));
  QVERIFY(altered != source);
  const auto reparsed = md::walkAndConvert(altered.toUtf8(), altered.count(QLatin1Char('\n')) + 1);
  QCOMPARE(reparsed.tableElements.size(), 1);
  QCOMPARE(reparsed.tableElements.first().m_rows.at(1).m_cells.at(0), QStringLiteral("$p_1$"));

  QVERIFY(document.splitCell(1, 0));
  QCOMPARE(document.syntax(), PreviewTableSyntax::Html);
  QCOMPARE(document.cells().at(1).at(0), QStringLiteral("$p_1$"));
  QVERIFY(document.cells().at(1).at(1).isEmpty());
  const QString splitSource = document.toMarkdown();
  const auto splitScan = scanHtmlTables(splitSource, 0, nullptr);
  QCOMPARE(splitScan.size(), 1);
  QCOMPARE(splitScan.first().cellAt(1, 0)->m_colSpan, 1);
  QCOMPARE(splitSource.count(QStringLiteral("<eq class=\"tex-to-render\">")), 1);

  const auto cell = document.table()->cellAt(1, 0);
  QTextCursor cursor = cell.firstCursorPosition();
  cursor.setPosition(cell.lastCursorPosition().position(), QTextCursor::KeepAnchor);
  cursor.insertText(QStringLiteral("$q_2$"));
  const QString edited = document.toMarkdown();
  const auto editedScan = scanHtmlTables(edited, 0, nullptr);
  QCOMPARE(editedScan.size(), 1);
  QCOMPARE(editedScan.first().cellAt(1, 0)->m_payload, QStringLiteral("$q_2$"));
  QCOMPARE(editedScan.first().cellAt(1, 0)->m_inner,
           QStringLiteral("<!--vte-md:$q_2$--><eq class=\"tex-to-render\">$q_2$</eq>"));
  QVERIFY(!edited.contains(QStringLiteral("p_1")));
  const auto editedParse = md::walkAndConvert(edited.toUtf8(), edited.count(QLatin1Char('\n')) + 1);
  QCOMPARE(editedParse.tableElements.size(), 1);
  QCOMPARE(editedParse.tableElements.first().m_rows.at(1).m_cells.at(0), QStringLiteral("$q_2$"));
}

void TestTablePreview::testMergeRefusals() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("h1"), QStringLiteral("h2")});
  cells.append({QStringLiteral("a"), QStringLiteral("b")});

  {
    TablePreviewDocument document;
    document.setTable(makeTable(cells, {PreviewTableAlignment::None, PreviewTableAlignment::None}));

    // A caret with no selection resolves to a 1x1 rectangle.
    QVERIFY(!document.canMergeCells(document.table()->cellAt(0, 0).firstCursorPosition()));

    // Across the header boundary: one cell cannot be both a header and a body
    // cell.
    QVERIFY(!document.canMergeCells(selectCells(document, 0, 0, 1, 0)));

    // Nothing to split on an unmerged table.
    QVERIFY(!document.canSplitCell(0, 0));
  }

  {
    // Decision D-l: merge and split are disabled on a Markdown table carrying
    // container prefixes, because the conversion could only emit source which
    // no longer previews.
    const QVector<QString> prefixes{QStringLiteral("> "), QStringLiteral("> ")};
    auto preview = PreviewBuilder::createTable(
        1, 0, 10, QStringLiteral("source"), 2, cells,
        {PreviewTableAlignment::None, PreviewTableAlignment::None}, prefixes, QStringLiteral("> "));

    TablePreviewDocument document;
    document.setTable(preview.staticCast<const TablePreview>());
    QVERIFY(!document.canMergeCells(selectCells(document, 1, 0, 1, 1)));
  }
}

void TestTablePreview::testMergeContainmentRefusal() {
  // An imported HTML table can already carry spans. A selection whose edge CUTS
  // one is refused outright: QTextTable::mergeCells() silently refuses such a
  // request, so clearing the texts first and then not merging would erase
  // content and leave the metadata describing geometry that never changed.
  QVector<QVector<QString>> cells{{QStringLiteral("a"), QStringLiteral("wide"), QString()},
                                  {QStringLiteral("d"), QStringLiteral("e"), QStringLiteral("f")}};
  QVector<QVector<QPoint>> spans{{QPoint(1, 1), QPoint(2, 1), QPoint(0, 0)},
                                 {QPoint(1, 1), QPoint(1, 1), QPoint(1, 1)}};

  TablePreviewDocument document;
  document.setTable(makeHtmlSnapshot(cells, spans, false, false));
  QCOMPARE(document.colSpanAt(0, 1), 2);

  // The rectangle (0,0)-(1,1) reaches only the LEFT half of the colspan in row
  // 0, so its right edge cuts that cell in two.
  const QTextCursor cutting = selectCells(document, 0, 0, 1, 1);
  QVERIFY(!document.canMergeCells(cutting));
  QVERIFY(!document.mergeCells(cutting));

  // Nothing was touched.
  QCOMPARE(document.cells(), cells);
  QCOMPARE(document.colSpanAt(0, 1), 2);

  // The whole box IS mergeable.
  QVERIFY(document.canMergeCells(selectCells(document, 0, 0, 1, 2)));
}

void TestTablePreview::testSplitCellRestoresTheGrid() {
  QVector<QVector<QString>> cells{{QStringLiteral("tall"), QStringLiteral("a")},
                                  {QString(), QStringLiteral("b")}};
  QVector<QVector<QPoint>> spans{{QPoint(1, 2), QPoint(1, 1)}, {QPoint(0, 0), QPoint(1, 1)}};

  TablePreviewDocument document;
  document.setTable(makeHtmlSnapshot(cells, spans, false, false));
  QCOMPARE(document.rowSpanAt(0, 0), 2);
  QVERIFY(document.canSplitCell(1, 0));

  QVERIFY(document.splitCell(1, 0));
  QCOMPARE(document.rowSpanAt(0, 0), 1);
  QVERIFY(document.isOrigin(1, 0));
  // The origin keeps its text; the newly exposed slot is empty.
  QCOMPARE(document.cells().at(0).at(0), QStringLiteral("tall"));
  QVERIFY(document.cells().at(1).at(0).isEmpty());
  QVERIFY(!document.hasMergedCells());
}

void TestTablePreview::testHtmlSerializerKeepsCellsSingleLine() {
  // cmark terminates every block with a newline, and one line of Markdown can
  // render to MULTI-LINE HTML. A multi-line cell fails the scanner's one-line
  // rule, and the table would then stop previewing altogether.
  const QStringList payloads{QStringLiteral("plain"), QStringLiteral("*em*"),
                             QStringLiteral("# x"),   QStringLiteral("- x"),
                             QStringLiteral("---"),   QStringLiteral("    indented"),
                             QStringLiteral("a | b")};

  for (const auto &payload : payloads) {
    const QString rendered = TablePreviewHtmlSerializer::renderCellHtml(payload);
    QVERIFY2(!rendered.contains(QLatin1Char('\n')), qPrintable(payload));
    QVERIFY2(!rendered.contains(QLatin1Char('\r')), qPrintable(payload));
  }

  // Inside a `<pre>` a newline is meaningful, so it is encoded as `&#10;` --
  // whitespace-collapsed like a newline outside one, preserved exactly like one
  // inside. A literal space would silently rewrite the code's content.
  const QString indented = TablePreviewHtmlSerializer::renderCellHtml(QStringLiteral("    x"));
  QVERIFY2(indented.contains(QStringLiteral("<pre>")), qPrintable(indented));
  QVERIFY2(indented.contains(QStringLiteral("&#10;")), qPrintable(indented));

  // Ordinary prose is unwrapped from its single paragraph.
  QCOMPARE(TablePreviewHtmlSerializer::renderCellHtml(QStringLiteral("*em*")),
           QStringLiteral("<em>em</em>"));

  // And a whole serialized table with such a payload still round trips through
  // the scanner.
  QVector<QVector<QString>> cells{{QStringLiteral("    x"), QStringLiteral("# h")}};
  QVector<QVector<QPoint>> spans{{QPoint(1, 1), QPoint(1, 1)}};
  TablePreviewDocument document;
  document.setTable(makeHtmlSnapshot(cells, spans, false, true));

  const QString source = document.toMarkdown();
  QVERIFY(!source.isEmpty());
  const auto rescanned = vte::scanHtmlTables(source, 0, nullptr);
  QCOMPARE(rescanned.size(), 1);
  QCOMPARE(rescanned.first().cellAt(0, 0)->m_payload, QStringLiteral("    x"));
  QCOMPARE(rescanned.first().cellAt(0, 1)->m_payload, QStringLiteral("# h"));
}

void TestTablePreview::testHtmlMathCellEscaping() {
  const QString source = QStringLiteral("$\\alpha_{1} < x & y > z$");
  QCOMPARE(TablePreviewHtmlSerializer::renderCellHtml(source),
           QStringLiteral("<eq class=\"tex-to-render\">$\\alpha_{1} &lt; x &amp; y &gt; z$</eq>"));

  const QString tagShaped = QStringLiteral("$\\text{</eq><img>}$");
  QCOMPARE(TablePreviewHtmlSerializer::renderCellHtml(tagShaped),
           QStringLiteral("<eq class=\"tex-to-render\">$\\text{&lt;/eq&gt;&lt;img&gt;}$</eq>"));
  const QString escapedDollar = QStringLiteral("$a\\$b$");
  QCOMPARE(TablePreviewHtmlSerializer::renderCellHtml(escapedDollar),
           QStringLiteral("<eq class=\"tex-to-render\">$a\\$b$</eq>"));

  for (const auto &payload : {tagShaped, escapedDollar}) {
    TablePreviewDocument document;
    document.setTable(makeHtmlSnapshot({{payload}}, {{QPoint(1, 1)}}, false, true));
    const QString serialized = document.toMarkdown();
    const auto scanned = scanHtmlTables(serialized, 0, nullptr);
    QCOMPARE(scanned.size(), 1);
    QVERIFY(scanned.first().m_anyPayloadPresent);
    QVERIFY(!scanned.first().m_anyPayloadMalformed);
    const auto *cell = scanned.first().cellAt(0, 0);
    QVERIFY(cell);
    QCOMPARE(cell->m_payload, payload);
    QCOMPARE(serialized.count(QStringLiteral("<eq class=\"tex-to-render\">")), 1);
  }

  QCOMPARE(TablePreviewHtmlSerializer::renderCellHtml(QStringLiteral("`$p_1$`")),
           QStringLiteral("<code>$p_1$</code>"));
  TablePreviewDocument literal;
  literal.setTable(makeHtmlSnapshot({{QStringLiteral("$p_1$")}}, {{QPoint(1, 1)}}, false, false));
  const QString literalSource = literal.toMarkdown();
  const auto literalScan = scanHtmlTables(literalSource, 0, nullptr);
  QCOMPARE(literalScan.size(), 1);
  QCOMPARE(literalScan.first().cellAt(0, 0)->m_inner, QStringLiteral("$p_1$"));
  QVERIFY(!literalScan.first().m_anyPayloadPresent);
  QVERIFY(!literalSource.contains(QStringLiteral("tex-to-render")));
}

void TestTablePreview::testRowSpannedMathCellRoundTrip() {
  TablePreviewDocument document;
  document.setTable(makeHtmlSnapshot(
      {{QStringLiteral("$p_1$"), QStringLiteral("a")}, {QString(), QStringLiteral("b")}},
      {{QPoint(1, 2), QPoint(1, 1)}, {QPoint(0, 0), QPoint(1, 1)}}, false, true));
  QCOMPARE(document.rowSpanAt(0, 0), 2);
  const QString source = document.toMarkdown();
  const auto scanned = scanHtmlTables(source, 0, nullptr);
  QCOMPARE(scanned.size(), 1);
  QCOMPARE(scanned.first().m_rowCount, 2);
  QCOMPARE(scanned.first().m_columnCount, 2);
  QCOMPARE(scanned.first().cellAt(0, 0)->m_rowSpan, 2);
  QCOMPARE(scanned.first().cellAt(0, 0)->m_payload, QStringLiteral("$p_1$"));
  QCOMPARE(scanned.first().cellAt(0, 0)->m_inner,
           QStringLiteral("<!--vte-md:$p_1$--><eq class=\"tex-to-render\">$p_1$</eq>"));
  QCOMPARE(source.count(QStringLiteral("<eq class=\"tex-to-render\">")), 1);
  const auto parsed = md::walkAndConvert(source.toUtf8(), source.count(QLatin1Char('\n')) + 1);
  QCOMPARE(parsed.tableElements.size(), 1);
  const auto &table = parsed.tableElements.first();
  QCOMPARE(table.m_syntax, md::TableElement::Syntax::Html);
  QVERIFY(table.m_markdownBacked);
  QCOMPARE(table.m_rows.at(0).m_cells.at(0), QStringLiteral("$p_1$"));
  QCOMPARE(table.m_rows.at(0).m_rowSpans.at(0), 2);

  QVERIFY(document.splitCell(1, 0));
  QCOMPARE(document.cells().at(0).at(0), QStringLiteral("$p_1$"));
  QVERIFY(document.cells().at(1).at(0).isEmpty());
  QCOMPARE(document.rowSpanAt(0, 0), 1);
  const QString splitSource = document.toMarkdown();
  const auto splitScan = scanHtmlTables(splitSource, 0, nullptr);
  QCOMPARE(splitScan.size(), 1);
  QCOMPARE(splitScan.first().cellAt(0, 0)->m_payload, QStringLiteral("$p_1$"));
  QVERIFY(splitScan.first().cellAt(1, 0)->m_payload.isEmpty());
  QCOMPARE(splitSource.count(QStringLiteral("<eq class=\"tex-to-render\">")), 1);
}

void TestTablePreview::testHtmlOnlyTableWritesBackVerbatim() {
  // Decision D-d: an HTML-only table's cells are literal text both ways, and no
  // payload comment is EVER synthesized for one.
  QVector<QVector<QString>> cells{{QStringLiteral("<b>x</b>"), QStringLiteral("plain")}};
  QVector<QVector<QPoint>> spans{{QPoint(1, 1), QPoint(1, 1)}};
  QVector<QVector<QString>> tags{
      {QStringLiteral("<td class=\"k\" colspan=\"1\">"), QStringLiteral("<td>")}};

  TablePreviewDocument document;
  document.setTable(makeHtmlSnapshot(cells, spans, false, false, tags));

  const QString source = document.toMarkdown();
  QVERIFY2(!source.contains(QStringLiteral("vte-md")), qPrintable(source));
  QVERIFY2(source.contains(QStringLiteral("<b>x</b>")), qPrintable(source));
  // Decision D-g: the authored attributes survive, and only `colspan` is
  // rewritten - here, dropped, because the span is 1.
  QVERIFY2(source.contains(QStringLiteral("<td class=\"k\">")), qPrintable(source));

  cells[0][1] = QStringLiteral("*plain* a|b & C++");
  document.setTable(makeHtmlSnapshot(cells, spans, false, false, tags));
  QCOMPARE(document.toStandaloneMarkdown(false),
           QStringLiteral("| \\<b>x\\</b> | \\*plain* a\\|b & C++ |\n| --- | --- |"));
  document.setTable(makeHtmlSnapshot(cells, spans, false, true, tags));
  QCOMPARE(document.toStandaloneMarkdown(false),
           QStringLiteral("| <b>x</b> | *plain* a\\|b & C++ |\n| --- | --- |"));

  cells[0] = {QStringLiteral("a\\|b"), QStringLiteral("a\\\\|b")};
  document.setTable(makeHtmlSnapshot(cells, spans, false, false, tags));
  const auto copy = MarkdownDocument::parse(document.toStandaloneMarkdown(true).toUtf8(),
                                            MarkdownDocument::viewerParseOptions(true, true));
  QVERIFY(copy);
  const auto html = copy->renderHtml({}, false, true);
  QCOMPARE(html.count(QStringLiteral("<th>")), 2);
  QVERIFY(html.contains(QStringLiteral(">a\\|b</th>")));
  QVERIFY(html.contains(QStringLiteral(">a\\\\|b</th>")));
}

// The flag is forwarded to the Markdown serializer only. An HTML-backed or
// merged table has to match the scanner's canonical subset exactly, and the
// rendered HTML is layout independent, so neither is padded.
// previewRenderEquals() is the measurement cache's key, so the thing it must
// never do is call two snapshots equal when they would render differently.
//
void TestTablePreview::testRenderEqualsSeparatesSourceFromRenderedState() {
  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("h1"), QStringLiteral("h2")});
  cells.append({QStringLiteral("a"), QStringLiteral("b")});
  const QVector<PreviewTableAlignment> alignments{PreviewTableAlignment::None,
                                                  PreviewTableAlignment::None};

  auto plain = makeTable(cells, alignments);

  // Same everything, so the cache may reuse the measurement.
  auto samePlain = makeTable(cells, alignments);
  QVERIFY(previewRenderEquals(plain.data(), samePlain.data()));
  QCOMPARE(plain->sourceMarkdown(), samePlain->sourceMarkdown());

  // A changed cell is caught too, which is the easy direction.
  QVector<QVector<QString>> edited = cells;
  edited[1][0] = QStringLiteral("aaaaaaaaaaaaaaaaaaaa");
  auto grown = makeTable(edited, alignments);
  QVERIFY(!previewRenderEquals(plain.data(), grown.data()));

  // Degenerate inputs. A missing snapshot is never equal to anything, not even
  // to another missing one: the caller is asking whether a previous
  // measurement may be reused, and there is none to reuse.
  QVERIFY(previewRenderEquals(plain.data(), plain.data()));
  QVERIFY(!previewRenderEquals(plain.data(), nullptr));
  QVERIFY(!previewRenderEquals(nullptr, plain.data()));
  QVERIFY(!previewRenderEquals(nullptr, nullptr));
}

void TestTablePreview::testEstimatedSizeTracksTheRealizedHeight() {
  // The estimator is what reserves a band for a table whose sheet has not been
  // built yet. Its output and the real measurement are computed by two
  // completely separate pieces of code from the same geometry constants, so
  // nothing but this test stops them drifting apart - and drift shows up to the
  // user as the document jumping when a preview is scrolled into view.
  const int width = 800;
  TablePreviewWidgetFactory factory;

  struct Shape {
    const char *m_name;
    int m_rows;
    int m_cols;
  };

  const QVector<Shape> shapes = {
      {"2x2", 2, 2}, {"3x4", 3, 4}, {"10x3", 10, 3}, {"1 header only", 1, 3}, {"20x6", 20, 6}};

  for (const auto &shape : shapes) {
    QVector<QVector<QString>> cells;
    for (int r = 0; r < shape.m_rows; ++r) {
      QVector<QString> row;
      for (int c = 0; c < shape.m_cols; ++c) {
        row.append(QStringLiteral("r%1c%2").arg(r).arg(c));
      }
      cells.append(row);
    }

    QVector<PreviewTableAlignment> alignments(shape.m_cols, PreviewTableAlignment::None);
    auto preview = makeTable(cells, alignments);

    QScopedPointer<TablePreviewWidget> widget(
        static_cast<TablePreviewWidget *>(factory.createWidget(nullptr, preview, nullptr)));
    QVERIFY(widget);
    QVERIFY(widget->setPreview(preview));
    showOffScreen(*widget, width);

    const qreal real = widget->heightForWidth(width);
    const QSizeF estimate = factory.estimatedSize(preview, width, widget->font());

    QVERIFY2(estimate.isValid(),
             qPrintable(QStringLiteral("no estimate for %1").arg(QLatin1String(shape.m_name))));

    // A generous tolerance on purpose: the estimate shares the table's chrome
    // constants but approximates the column split and the frame, so it is an
    // approximation by construction. What it must not be is wrong by enough to
    // be visible - and it must never UNDER-estimate badly, because a band that
    // is too short makes the following text jump down on realization, which is
    // the more disorienting direction.
    const qreal tolerance = qMax<qreal>(20, real * 0.25);
    const qreal delta = estimate.height() - real;

    qInfo() << shape.m_name << "estimate" << estimate.height() << "real" << real << "delta"
            << delta;

    QVERIFY2(qAbs(delta) <= tolerance,
             qPrintable(QStringLiteral("%1: estimate %2 vs real %3 (tolerance %4)")
                            .arg(QLatin1String(shape.m_name))
                            .arg(estimate.height())
                            .arg(real)
                            .arg(tolerance)));
  }
}

void TestTablePreview::testEstimatedSizeDeclinesWhatTheSheetWouldRefuse() {
  TablePreviewWidgetFactory factory;
  const QFont font;

  // A non-table snapshot, and a zero width, are both "cannot say".
  QVERIFY(!factory.estimatedSize(nullptr, 800, font).isValid());

  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("h1"), QStringLiteral("h2")});
  cells.append({QStringLiteral("a"), QStringLiteral("b")});
  auto ordinary = makeTable(cells, {PreviewTableAlignment::None, PreviewTableAlignment::None});
  QVERIFY(!factory.estimatedSize(ordinary, 0, font).isValid());
  QVERIFY(factory.estimatedSize(ordinary, 800, font).isValid());

  // A table the sheet itself would refuse MUST NOT get an estimate. If it did,
  // the host would reserve a band from it and then find that every factory
  // declines to build the widget - leaving an element claiming a band no widget
  // will ever fill, with the painted source fallback suppressed behind it.
  QVector<QVector<QString>> huge;
  const int columns = TablePreviewDocument::c_maxColumns + 1;
  QVector<QString> row;
  for (int c = 0; c < columns; ++c) {
    row.append(QStringLiteral("c%1").arg(c));
  }
  huge.append(row);
  huge.append(row);

  QVector<PreviewTableAlignment> alignments(columns, PreviewTableAlignment::None);
  auto oversized = makeTable(huge, alignments);

  QVERIFY2(!TablePreviewDocument::isWithinLimits(*oversized),
           "the fixture is not actually past the sheet's limits");
  QVERIFY2(!factory.estimatedSize(oversized, 800, font).isValid(),
           "a table the sheet would refuse was given an estimate");
}

void TestTablePreview::testAlignedDocumentPathsAndHtmlAreUnaffected() {
  {
    QVector<QVector<QString>> cells{{QStringLiteral("<b>x</b>"), QStringLiteral("plain")}};
    QVector<QVector<QPoint>> spans{{QPoint(1, 1), QPoint(1, 1)}};

    TablePreviewDocument document;
    document.setTable(makeHtmlSnapshot(cells, spans, false, false));
    // The write-back is HTML, which has to match the scanner's canonical
    // subset exactly, so the flag never reaches it. The standalone copy is a
    // FLATTENED pipe view of the same table, so it is padded like any other
    // pipe table.
    QCOMPARE(document.toMarkdown(true), document.toMarkdown(false));
  }

  // The other HTML branch: a MERGED table, which pipe syntax cannot express at
  // all. Its write-back is byte-identical with the flag on.
  {
    QVector<QVector<QString>> cells{{QStringLiteral("wide"), QString()},
                                    {QStringLiteral("a longer cell"), QStringLiteral("b")}};
    QVector<QVector<QPoint>> spans{{QPoint(2, 1), QPoint(0, 0)}, {QPoint(1, 1), QPoint(1, 1)}};

    TablePreviewDocument document;
    document.setTable(makeHtmlSnapshot(cells, spans, false, false));
    QVERIFY(document.hasMergedCells());
    const QString compact = document.toMarkdown(false);
    QVERIFY(!compact.isEmpty());
    QCOMPARE(document.toMarkdown(true), compact);
  }

  QVector<QVector<QString>> cells;
  cells.append({QStringLiteral("h1"), QStringLiteral("a longer header")});
  cells.append({QStringLiteral("a"), QStringLiteral("b")});

  TablePreviewDocument document;
  document.setTable(makeTable(cells, {PreviewTableAlignment::None, PreviewTableAlignment::None}));

  // The pipe paths do change...
  QVERIFY(document.toMarkdown(true) != document.toMarkdown(false));
  QVERIFY(document.toStandaloneMarkdown(true) != document.toStandaloneMarkdown(false));
  QVERIFY2(document.toMarkdown(true).contains(QStringLiteral("| a   | b               |")),
           qPrintable(document.toMarkdown(true)));

  // ... and toHtml() does not: it deliberately renders the compact form, so no
  // meaningless whitespace lands in a cell payload.
  const QString html = document.toHtml();
  QVERIFY2(html.contains(QStringLiteral("b</td>")), qPrintable(html));
  // No padding run reached a payload.
  QVERIFY2(!html.contains(QStringLiteral("  ")), qPrintable(html));
}

void TestTablePreview::testMergeMenuEntriesAndAlignmentGating() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  QTextTable *table = tableOf(sheet->document());
  QVERIFY(table);

  // With a caret and no selection Merge is offered but disabled, and Split too.
  putCaretIn(sheet, 1, 0);
  QScopedPointer<QMenu> menu(sheet->createContextMenu(QPoint(5, 5)));
  QVERIFY(menu);
  auto findAction = [](QMenu *p_menu, const QString &p_name) -> QAction * {
    return p_menu->findChild<QAction *>(p_name, Qt::FindChildrenRecursively);
  };
  QAction *merge = findAction(menu.data(), QStringLiteral("MergeCells"));
  QAction *split = findAction(menu.data(), QStringLiteral("SplitCell"));
  QVERIFY(merge);
  QVERIFY(split);
  QVERIFY(!merge->isEnabled());
  QVERIFY(!split->isEnabled());

  // Alignment is available while nothing spans the column (decision D-m).
  QAction *alignLeft = findAction(menu.data(), QStringLiteral("AlignmentLeft"));
  QVERIFY(alignLeft);
  QVERIFY(alignLeft->isEnabled());
}

void TestTablePreview::testLiveRectangleSurvivesCopyAndGatesMutations() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  QTextTable *table = tableOf(sheet->document());
  QVERIFY(table);

  // A LIVE cell rectangle, not a selectAll() the signal-driven clamp has
  // already confined. This is the shape the old single clamp used to destroy
  // and which decision D-f now keeps alive.
  auto installRectangle = [&]() {
    QTextCursor cursor = table->cellAt(1, 0).firstCursorPosition();
    cursor.setPosition(table->cellAt(1, 2).lastCursorPosition().position(),
                       QTextCursor::KeepAnchor);
    sheet->setTextCursor(cursor);
    QCoreApplication::processEvents();
    return sheet->textCursor().hasComplexSelection();
  };

  QVERIFY(installRectangle());

  // Copy must NOT collapse it: the copy actions and Merge are exactly what the
  // rectangle is kept for.
  QApplication::clipboard()->clear();
  QKeyEvent copyEvent(QEvent::KeyPress, Qt::Key_C, Qt::ControlModifier);
  QApplication::sendEvent(sheet, &copyEvent);
  QCoreApplication::processEvents();
  QVERIFY(sheet->textCursor().hasComplexSelection());
  QVERIFY(tableOf(sheet->document()) != nullptr);
  // And the rectangle really was what got copied.
  QVERIFY(!QApplication::clipboard()->text().isEmpty());

  // Every text-mutating path collapses it first, and the table survives each
  // one. Removing a selection which crosses a frame boundary removes the FRAME,
  // so "still intact" is the whole question.
  const auto expectIntact = [&](const char *p_what) {
    QCoreApplication::processEvents();
    QVERIFY2(tableOf(sheet->document()) != nullptr, p_what);
    QVERIFY2(tableOf(sheet->document()) != nullptr, p_what);
    QVERIFY2(!sheet->textCursor().hasComplexSelection(), p_what);
  };

  QVERIFY(installRectangle());
  QKeyEvent del(QEvent::KeyPress, Qt::Key_Delete, Qt::NoModifier);
  QApplication::sendEvent(sheet, &del);
  expectIntact("Delete");

  QVERIFY(installRectangle());
  QKeyEvent backspace(QEvent::KeyPress, Qt::Key_Backspace, Qt::NoModifier);
  QApplication::sendEvent(sheet, &backspace);
  expectIntact("Backspace");

  QVERIFY(installRectangle());
  QKeyEvent wordDelete(QEvent::KeyPress, Qt::Key_Delete, Qt::ControlModifier);
  QApplication::sendEvent(sheet, &wordDelete);
  expectIntact("Ctrl+Delete");

  QVERIFY(installRectangle());
  QKeyEvent wordBackspace(QEvent::KeyPress, Qt::Key_Backspace, Qt::ControlModifier);
  QApplication::sendEvent(sheet, &wordBackspace);
  expectIntact("Ctrl+Backspace");

  // The standard context menu's Cut and Delete never reach keyPressEvent(), so
  // they are triggered as the ACTIONS the user would click.
  for (const auto &name : {QStringLiteral("edit-cut"), QStringLiteral("edit-delete")}) {
    QVERIFY(installRectangle());
    QScopedPointer<QMenu> standard(sheet->createContextMenu(QPoint(5, 5)));
    QVERIFY(standard);
    QAction *action = nullptr;
    for (QAction *candidate : standard->actions()) {
      if (candidate->objectName() == name) {
        action = candidate;
        break;
      }
    }
    if (!action || !action->isEnabled()) {
      // The standard menu suppresses an entry it cannot offer; nothing to test.
      continue;
    }
    action->trigger();
    expectIntact(qPrintable(name));
  }

  QVERIFY(installRectangle());
  QKeyEvent typed(QEvent::KeyPress, Qt::Key_X, Qt::NoModifier, QStringLiteral("x"));
  QApplication::sendEvent(sheet, &typed);
  expectIntact("typing");

  QVERIFY(installRectangle());
  sheet->cut();
  expectIntact("programmatic cut()");

  QVERIFY(installRectangle());
  {
    auto data = new QMimeData();
    data->setText(QStringLiteral("pasted"));
    QApplication::clipboard()->setMimeData(data);
  }
  sheet->paste();
  expectIntact("programmatic paste()");

  QVERIFY(installRectangle());
  {
    QMimeData source;
    source.setText(QStringLiteral("dropped"));
    QDropEvent drop(QPointF(5, 5), Qt::MoveAction, &source, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(sheet->viewport(), &drop);
  }
  QCoreApplication::processEvents();
  // A synthetic drop without a live drag is not necessarily delivered to
  // dropEvent() at all, so only the invariant that matters is asserted: the
  // frame survives whether or not the handler ran.
  QVERIFY(tableOf(sheet->document()) != nullptr);

  QVERIFY(installRectangle());
  {
    // A preedit-only input method event installs a composition, and installing
    // one removes the current selection first.
    QInputMethodEvent preedit(QStringLiteral("composing"), QList<QInputMethodEvent::Attribute>());
    QApplication::sendEvent(sheet, &preedit);
  }
  expectIntact("preedit-only input method event");

  QVERIFY(installRectangle());
  {
    // The press that arms an EXTERNAL move-drag. Nothing else on the sheet sees
    // one: QWidgetTextControlPrivate::startDrag() removes the source selection
    // after the drag returns, without passing through dropEvent(),
    // insertFromMimeData() or keyPressEvent().
    const QPoint inside = sheet->cursorRect(sheet->textCursor()).center();
    QMouseEvent press(QEvent::MouseButtonPress, inside, sheet->viewport()->mapToGlobal(inside),
                      Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(sheet->viewport(), &press);
    QMouseEvent release(QEvent::MouseButtonRelease, inside, sheet->viewport()->mapToGlobal(inside),
                        Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(sheet->viewport(), &release);
  }
  QCoreApplication::processEvents();
  QVERIFY(tableOf(sheet->document()) != nullptr);
  QVERIFY(!sheet->textCursor().hasComplexSelection());
}

void TestTablePreview::testBulkMutatorsAreRefused() {
  // The inherited bulk mutators are NOT selection-mediated, so the collapse gate
  // does not cover them at all: each would replace or empty the whole document
  // and take the QTextTable with it. They are hidden and refused.
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  const QString before = tableOf(sheet->document()) ? sheet->document()->toPlainText() : QString();

  // Reached the way an external caller would: through the public name on the
  // sheet, which the private shadow hides. QMetaObject is the only route left,
  // and it must not reach the base implementation either.
  QMetaObject::invokeMethod(sheet, "clear", Qt::DirectConnection);
  QMetaObject::invokeMethod(sheet, "setPlainText", Qt::DirectConnection,
                            Q_ARG(QString, QStringLiteral("gone")));
  QMetaObject::invokeMethod(sheet, "setHtml", Qt::DirectConnection,
                            Q_ARG(QString, QStringLiteral("<p>gone</p>")));
  QMetaObject::invokeMethod(sheet, "append", Qt::DirectConnection,
                            Q_ARG(QString, QStringLiteral("gone")));
  QMetaObject::invokeMethod(sheet, "insertPlainText", Qt::DirectConnection,
                            Q_ARG(QString, QStringLiteral("gone")));
  QMetaObject::invokeMethod(sheet, "insertHtml", Qt::DirectConnection,
                            Q_ARG(QString, QStringLiteral("<b>gone</b>")));
  QMetaObject::invokeMethod(sheet, "setText", Qt::DirectConnection,
                            Q_ARG(QString, QStringLiteral("gone")));
#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0)
  QMetaObject::invokeMethod(sheet, "setMarkdown", Qt::DirectConnection,
                            Q_ARG(QString, QStringLiteral("# gone")));
#endif
  QCoreApplication::processEvents();

  {
    // An external setDocument() would leave TablePreviewDocument holding a
    // QTextTable belonging to a document the sheet no longer renders - a
    // dangling pointer no backstop can recover from.
    QTextDocument stranger;
    QMetaObject::invokeMethod(sheet, "setDocument", Qt::DirectConnection,
                              Q_ARG(QTextDocument *, &stranger));
    QCoreApplication::processEvents();
    QVERIFY(sheet->document() != &stranger);
  }

  QVERIFY(tableOf(sheet->document()) != nullptr);
  QCOMPARE(sheet->document()->toPlainText(), before);
}

void TestTablePreview::testMergedGridRowColumnOpsKeepTags() {
  // Decision D-g: an origin whose span is CLIPPED by a row or column removal
  // keeps its authored tag - including when the row or column holding its
  // ORIGIN coordinates is the one removed, in which case Qt keeps the cell and
  // moves its origin. A positional edit of the metadata would discard the only
  // copy of the tag and silently destroy `class`, `style` and `data-*`.
  QVector<QVector<QString>> cells{{QStringLiteral("h"), QStringLiteral("i")},
                                  {QStringLiteral("tall"), QStringLiteral("a")},
                                  {QString(), QStringLiteral("b")}};
  QVector<QVector<QPoint>> spans{
      {QPoint(1, 1), QPoint(1, 1)}, {QPoint(1, 2), QPoint(1, 1)}, {QPoint(0, 0), QPoint(1, 1)}};
  QVector<QVector<QString>> tags{
      {QStringLiteral("<td>"), QStringLiteral("<td>")},
      {QStringLiteral("<td class=\"keep\" style=\"s\" data-x=\"1\" rowspan=\"2\">"),
       QStringLiteral("<td>")},
      {QString(), QStringLiteral("<td>")}};

  TablePreviewDocument document;
  document.setTable(makeHtmlSnapshot(cells, spans, false, false, tags));
  QCOMPARE(document.rowSpanAt(1, 0), 2);

  // Remove the row that holds the rowspan's OWN ORIGIN. Qt keeps the cell,
  // clips the span to 1 and moves the origin down into the surviving row; a
  // positional edit of the metadata would discard the only copy of the tag.
  QVERIFY(document.removeRow(1));
  QCOMPARE(document.rowCount(), 2);
  const QString source = document.toMarkdown();
  QVERIFY2(!source.isEmpty(), "the clipped table must still serialize");
  QVERIFY2(source.contains(QStringLiteral("class=\"keep\"")), qPrintable(source));
  QVERIFY2(source.contains(QStringLiteral("style=\"s\"")), qPrintable(source));
  QVERIFY2(source.contains(QStringLiteral("data-x=\"1\"")), qPrintable(source));

  // An inserted column's cells are generated, so they carry no verbatim tag -
  // and the surviving authored one is still there.
  QVERIFY(document.insertColumn(1));
  const QString widened = document.toMarkdown();
  QVERIFY2(!widened.isEmpty(), qPrintable(widened));
  QVERIFY2(widened.contains(QStringLiteral("class=\"keep\"")), qPrintable(widened));

  // And whatever it emitted is still inside the canonical subset.
  QCOMPARE(vte::scanHtmlTables(widened, 0, nullptr).size(), 1);

  // The same question for a COLSPAN whose origin column is the one removed.
  {
    QVector<QVector<QString>> wide{{QStringLiteral("span"), QString(), QStringLiteral("z")},
                                   {QStringLiteral("p"), QStringLiteral("q"), QStringLiteral("r")}};
    QVector<QVector<QPoint>> wideSpans{{QPoint(2, 1), QPoint(0, 0), QPoint(1, 1)},
                                       {QPoint(1, 1), QPoint(1, 1), QPoint(1, 1)}};
    QVector<QVector<QString>> wideTags{
        {QStringLiteral("<td class=\"wide\" colspan=\"2\">"), QString(), QStringLiteral("<td>")},
        {QStringLiteral("<td>"), QStringLiteral("<td>"), QStringLiteral("<td>")}};

    TablePreviewDocument spanned;
    spanned.setTable(makeHtmlSnapshot(wide, wideSpans, false, false, wideTags));
    QCOMPARE(spanned.colSpanAt(0, 0), 2);

    QVERIFY(spanned.removeColumn(0));
    const QString clipped = spanned.toMarkdown();
    QVERIFY2(!clipped.isEmpty(), "the clipped table must still serialize");
    QVERIFY2(clipped.contains(QStringLiteral("class=\"wide\"")), qPrintable(clipped));
    QCOMPARE(vte::scanHtmlTables(clipped, 0, nullptr).size(), 1);
  }
}

void TestTablePreview::testMalformedPayloadTableStaysWritable() {
  // Decision D-n: one malformed payload makes the WHOLE table HTML-only, whose
  // cells are then literal text both ways. That is a legitimate, editable
  // state - so the serializer's self-check must classify its own output exactly
  // as the walker would, and must not reject a malformed comment it is itself
  // reproducing verbatim. Rejecting it would leave the table previewable but
  // permanently unwritable.
  QVector<QVector<QString>> cells{{QStringLiteral("<!--vte-md:bad\\-->"), QStringLiteral("plain")}};
  QVector<QVector<QPoint>> spans{{QPoint(1, 1), QPoint(1, 1)}};

  TablePreviewDocument document;
  document.setTable(makeHtmlSnapshot(cells, spans, false, false));

  const QString source = document.toMarkdown();
  QVERIFY2(!source.isEmpty(), "an HTML-only table with a malformed payload must still write back");
  // Verbatim: no comment is ever synthesized for an HTML-only table, and the
  // one already in the cell text is reproduced as spelled.
  QVERIFY2(source.contains(QStringLiteral("<!--vte-md:bad\\-->")), qPrintable(source));

  const auto rescanned = vte::scanHtmlTables(source, 0, nullptr);
  QCOMPARE(rescanned.size(), 1);
  QVERIFY(rescanned.first().m_anyPayloadMalformed);
  QVERIFY(!rescanned.first().m_anyPayloadPresent);

  // A table mixing a valid and a malformed payload is HTML-only too, and is
  // equally writable.
  QVector<QVector<QString>> mixed{
      {QStringLiteral("<!--vte-md:ok-->"), QStringLiteral("<!--vte-md:bad\\-->")}};
  TablePreviewDocument mixedDocument;
  mixedDocument.setTable(makeHtmlSnapshot(mixed, spans, false, false));
  QVERIFY(!mixedDocument.toMarkdown().isEmpty());
}

void TestTablePreview::testAlignmentIsRefusedOnASpannedColumn() {
  // Decision D-m, at the MODEL level rather than only in the menu that disables
  // the entry: a cell spanning the column carries ONE `align` attribute, so a
  // per-column alignment is not representable. Accepting it would update the
  // alignment vector, write no cell format (the slot is not an origin) and then
  // serialize from the spanning origin's column - an edit that looks taken and
  // is silently dropped.
  QVector<QVector<QString>> cells{{QStringLiteral("wide"), QString()},
                                  {QStringLiteral("a"), QStringLiteral("b")}};
  QVector<QVector<QPoint>> spans{{QPoint(2, 1), QPoint(0, 0)}, {QPoint(1, 1), QPoint(1, 1)}};

  TablePreviewDocument document;
  document.setTable(makeHtmlSnapshot(cells, spans, false, false));
  QVERIFY(document.isColumnSpanned(0));
  QVERIFY(document.isColumnSpanned(1));

  QVERIFY(!document.setColumnAlignment(0, PreviewTableAlignment::Right));
  QVERIFY(!document.setColumnAlignment(1, PreviewTableAlignment::Right));
  QCOMPARE(document.columnAlignment(0), PreviewTableAlignment::None);
  QCOMPARE(document.columnAlignment(1), PreviewTableAlignment::None);

  // Splitting the cell restores the control, and only then does the alignment
  // reach the source.
  QVERIFY(document.splitCell(0, 0));
  QVERIFY(!document.isColumnSpanned(1));
  QVERIFY(document.setColumnAlignment(1, PreviewTableAlignment::Right));
  QCOMPARE(document.columnAlignment(1), PreviewTableAlignment::Right);
  const QString source = document.toMarkdown();
  QVERIFY2(source.contains(QStringLiteral("align=\"right\"")), qPrintable(source));

  // And the menu agrees with the model on a merged table.
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  QTextTable *table = tableOf(sheet->document());
  QVERIFY(table);
  QTextCursor selection = table->cellAt(1, 0).firstCursorPosition();
  selection.setPosition(table->cellAt(1, 1).lastCursorPosition().position(),
                        QTextCursor::KeepAnchor);
  sheet->setTextCursor(selection);
  QCoreApplication::processEvents();
  QVERIFY2(sheet->textCursor().hasComplexSelection(), "the rectangle must survive the clamp");

  // Strictly INSIDE the rectangle. createContextMenu() retargets the caret for
  // a click that lands OUTSIDE the selection, which would collapse it before
  // Merge could ever see it - and (5, 5) is in the header row.
  const QPoint insideSelection =
      sheet->cursorRect(table->cellAt(1, 1).firstCursorPosition()).center();
  QScopedPointer<QMenu> menu(sheet->createContextMenu(insideSelection));
  QVERIFY(menu);
  QVERIFY2(sheet->textCursor().hasComplexSelection(),
           "a click inside the rectangle must not retarget the caret");
  QAction *merge =
      menu->findChild<QAction *>(QStringLiteral("MergeCells"), Qt::FindChildrenRecursively);
  QVERIFY(merge);
  QVERIFY2(merge->isEnabled(), "a live rectangle must offer Merge");
  merge->trigger();
  QCoreApplication::processEvents();

  QVERIFY(tableOf(sheet->document()) != nullptr);
  QCOMPARE(tableOf(sheet->document())->cellAt(1, 0).columnSpan(), 2);

  // Every alignment entry is now disabled for the spanned column.
  putCaretIn(sheet, 1, 0);
  const QPoint inMergedCell =
      sheet->cursorRect(tableOf(sheet->document())->cellAt(1, 0).firstCursorPosition()).center();
  QScopedPointer<QMenu> merged(sheet->createContextMenu(inMergedCell));
  QVERIFY(merged);
  for (const auto &name : {QStringLiteral("AlignmentDefault"), QStringLiteral("AlignmentLeft"),
                           QStringLiteral("AlignmentCenter"), QStringLiteral("AlignmentRight")}) {
    QAction *action = merged->findChild<QAction *>(name, Qt::FindChildrenRecursively);
    QVERIFY2(action, qPrintable(name));
    QVERIFY2(!action->isEnabled(), qPrintable(name));
  }

  QAction *split =
      merged->findChild<QAction *>(QStringLiteral("SplitCell"), Qt::FindChildrenRecursively);
  QVERIFY(split);
  QVERIFY2(split->isEnabled(), "a merged cell must offer Split");
}

namespace {
QPixmap inlinePixmap(const QSize &p_logicalSize, const QColor &p_color, qreal p_dpr = 1) {
  QPixmap image(qRound(p_logicalSize.width() * p_dpr), qRound(p_logicalSize.height() * p_dpr));
  image.setDevicePixelRatio(p_dpr);
  image.fill(p_color);
  return image;
}

TableCellInlinePreview inlinePreview(int p_row, int p_column, const QString &p_sourceCell,
                                     const QString &p_elementSource, PreviewData::Source p_source,
                                     const QSize &p_size = QSize(24, 18),
                                     const QColor &p_color = Qt::red, qreal p_dpr = 1) {
  TableCellInlinePreview preview;
  preview.m_row = p_row;
  preview.m_column = p_column;
  preview.m_start = p_sourceCell.indexOf(p_elementSource);
  preview.m_end = preview.m_start + p_elementSource.size();
  preview.m_sourceCell = p_sourceCell;
  preview.m_elementSource = p_elementSource;
  preview.m_source = p_source;
  preview.m_image = inlinePixmap(p_size, p_color, p_dpr);
  preview.m_logicalSize = p_size;
  preview.m_backgroundColor = 0;
  return preview;
}

struct InlineObject {
  int m_sourceOffset = -1;
  QTextImageFormat m_format;
};

QVector<InlineObject> inlineObjects(const TablePreviewDocument &p_document, int p_row,
                                    int p_column) {
  QVector<InlineObject> result;
  const auto cell = p_document.table()->cellAt(p_row, p_column);
  const auto block = cell.firstCursorPosition().block();
  const auto previewData = BlockPreviewData::get(block);
  if (!previewData) {
    return result;
  }
  for (const auto *item : previewData->getPreviewData()) {
    const auto *img = item ? item->getImageData() : nullptr;
    if (!img || !img->m_inline) {
      continue;
    }
    InlineObject object;
    object.m_sourceOffset = img->m_endPos;
    QTextImageFormat fmt;
    fmt.setName(img->m_imageName);
    fmt.setWidth(img->m_imageSize.width());
    fmt.setHeight(img->m_imageSize.height());
    object.m_format = fmt;
    result.append(object);
  }
  return result;
}

QPixmap inlineResource(const TablePreviewDocument &p_document, const QTextImageFormat &p_format) {
  const QPixmap *pix = p_document.resourceMgr()->findImage(p_format.name());
  return pix ? *pix : QPixmap();
}

void selectSource(TablePreviewSheet *p_sheet, int p_row, int p_column, int p_anchor, int p_caret) {
  const auto document = p_sheet->tableDocument();
  QTextCursor cursor(document->document());
  cursor.setPosition(document->documentPosition(p_row, p_column, p_anchor));
  cursor.setPosition(document->documentPosition(p_row, p_column, p_caret), QTextCursor::KeepAnchor);
  p_sheet->setTextCursor(cursor);
}
} // namespace

void TestTablePreview::testInlineBindingsSourceRemovalAndDropStayFrameSafe() {
  const QString image = QStringLiteral("![x](a.png)");
  const QString math = QStringLiteral("$x$");
  const QString source = image + QLatin1Char(' ') + math;
  SheetHarness harness(
      makeSnapshot({{QStringLiteral("h"), QStringLiteral("j")}, {source, QString()}},
                   {PreviewTableAlignment::None, PreviewTableAlignment::None}));
  auto sheet = harness.sheet();
  QVERIFY(sheet);
  showOffScreen(*harness.widget(), 700);
  auto document = sheet->tableDocument();
  harness.widget()->setInlinePreviews(PreviewData::ImageLink,
                                      {inlinePreview(1, 0, source, image, PreviewData::ImageLink)});
  harness.widget()->setInlinePreviews(PreviewData::MathBlock,
                                      {inlinePreview(1, 0, source, math, PreviewData::MathBlock)});
  QTextCursor selection(sheet->document());
  selection.setPosition(document->documentPosition(1, 0, 0));
  selection.setPosition(document->documentPosition(1, 0, image.size()), QTextCursor::KeepAnchor);
  sheet->setTextCursor(selection);
  sheet->copy();
  const QString copied = QApplication::clipboard()->text();
  QCOMPARE(copied, image);
  // Qt's external move-drag removes its selected source directly, bypassing
  // the explicit sheet mutators. Exercise that same document mutation boundary.
  selection.removeSelectedText();
  sheet->setTextCursor(selection);
  QCOMPARE(document->cells()[1][0], QStringLiteral(" ") + math);
  QCOMPARE(inlineObjects(*document, 1, 0).size(), 1);
  QVERIFY(document->isIntact());

  QMimeData data;
  data.setText(copied + QStringLiteral("\ntext"));
  const QPoint position = cellRect(sheet, 1, 1).center();
  QDragEnterEvent enter(position, Qt::MoveAction, &data, Qt::LeftButton, Qt::NoModifier);
  QApplication::sendEvent(sheet->viewport(), &enter);
  QDragMoveEvent move(position, Qt::MoveAction, &data, Qt::LeftButton, Qt::NoModifier);
  QApplication::sendEvent(sheet->viewport(), &move);
  QDropEvent drop(position, Qt::MoveAction, &data, Qt::LeftButton, Qt::NoModifier);
  QApplication::sendEvent(sheet->viewport(), &drop);
  QCOMPARE(document->cells()[1][1], image + QStringLiteral(" text"));
  QCOMPARE(document->cells()[1][0], QStringLiteral(" ") + math);
  QVERIFY(document->isIntact());
  QVERIFY(!document->toMarkdown().contains(QChar::ObjectReplacementCharacter));
  QVERIFY(!document->toMarkdown().contains(QStringLiteral("vte-table-preview:")));
}

void TestTablePreview::testInlineBindingsPlaceImageAndMathAtLogicalSize() {
  const QString imageSource = QStringLiteral("![x](asset.png)");
  const QString mathSource = QStringLiteral("$x^2$");
  const QString source = QStringLiteral("A ") + imageSource + QStringLiteral(" B ") + mathSource +
                         QStringLiteral(" C");
  SheetHarness harness(
      makeSnapshot({{QStringLiteral("h")}, {source}}, {PreviewTableAlignment::None}));
  auto sheet = harness.sheet();
  QVERIFY(sheet);
  showOffScreen(*harness.widget(), 800);
  auto document = sheet->tableDocument();
  const int sourceOnlyHeight = harness.widget()->heightForWidth(800);
  selectSource(sheet, 1, 0, source.size(), 2);
  QSignalSpy geometry(sheet, &TablePreviewSheet::preferredGeometryChanged);
  auto image =
      inlinePreview(1, 0, source, imageSource, PreviewData::ImageLink, QSize(32, 48), Qt::red, 2);
  const auto math =
      inlinePreview(1, 0, source, mathSource, PreviewData::MathBlock, QSize(26, 20), Qt::blue, 2);
  harness.widget()->setInlinePreviews(PreviewData::ImageLink, {image});
  harness.widget()->setInlinePreviews(PreviewData::MathBlock, {math});
  settle();

  const auto objects = inlineObjects(*document, 1, 0);
  QCOMPARE(objects.size(), 2);
  QCOMPARE(objects[0].m_sourceOffset, image.m_end);
  QCOMPARE(objects[1].m_sourceOffset, math.m_end);
  QCOMPARE(objects[0].m_format.width(), qreal(32));
  QCOMPARE(objects[0].m_format.height(), qreal(48));
  QCOMPARE(objects[1].m_format.width(), qreal(26));
  QCOMPARE(objects[1].m_format.height(), qreal(20));
  const QPixmap raster = inlineResource(*document, objects[0].m_format);
  QVERIFY(!raster.isNull());
  QCOMPARE(raster.devicePixelRatio(), qreal(2));
  QCOMPARE(raster.size(), QSize(64, 96));
  QCOMPARE(raster.toImage().pixelColor(0, 0), QColor(Qt::red));
  QCOMPARE(inlineResource(*document, objects[1].m_format).toImage().pixelColor(0, 0),
           QColor(Qt::blue));
  // Pure unmodified source text in the cell (zero U+FFFC injected).
  QCOMPARE(cellText(sheet->document(), 1, 0), source);
  QCOMPARE(document->cells()[1][0], source);
  QCOMPARE(document->sourceOffset(1, 0, sheet->textCursor().anchor()), source.size());
  QCOMPARE(document->sourceOffset(1, 0, sheet->textCursor().position()), 2);
  const auto block = document->table()->cellAt(1, 0).firstCursorPosition().block();
  QVERIFY(sheet->document()->documentLayout()->blockBoundingRect(block).height() >= 48);
  const int decoratedHeight = harness.widget()->heightForWidth(800);
  QVERIFY(decoratedHeight > sourceOnlyHeight);
  QVERIFY(geometry.count() > 0);

  // A density-only replacement changes the actual resource, not its logical box.
  image.m_image = inlinePixmap(image.m_logicalSize, Qt::green);
  harness.widget()->setInlinePreviews(PreviewData::ImageLink, {image});
  settle();
  const auto replaced = inlineObjects(*document, 1, 0);
  QCOMPARE(replaced.size(), 2);
  QCOMPARE(replaced[0].m_format.name(), objects[0].m_format.name());
  QCOMPARE(replaced[0].m_format.width(), qreal(32));
  QCOMPARE(replaced[0].m_format.height(), qreal(48));
  const QPixmap replacement = inlineResource(*document, replaced[0].m_format);
  QCOMPARE(replacement.size(), QSize(32, 48));
  QCOMPARE(replacement.devicePixelRatio(), qreal(1));
  QCOMPARE(replacement.toImage().pixelColor(0, 0), QColor(Qt::green));
  QCOMPARE(harness.widget()->heightForWidth(800), decoratedHeight);
  QCOMPARE(document->cells()[1][0], source);
  QCOMPARE(document->sourceOffset(1, 0, sheet->textCursor().position()), 2);
}

void TestTablePreview::testInlineBindingsFitWidthAndReflow() {
  const QString source = QStringLiteral("![x](a.png)");
  TablePreviewWidget widget(nullptr, nullptr);
  QVERIFY(widget.setPreview(
      makeSnapshot({{QStringLiteral("h"), QStringLiteral("j")}, {source, QStringLiteral("b")}},
                   {PreviewTableAlignment::None, PreviewTableAlignment::None})));
  auto sheet = sheetOf(widget);
  QVERIFY(sheet);
  auto document = sheet->tableDocument();
  showOffScreen(widget, 700);
  auto image = inlinePreview(1, 0, source, source, PreviewData::ImageLink, QSize(60, 40));
  image.m_logicalSize = QSize(900, 600);
  widget.setInlinePreviews(PreviewData::ImageLink, {image});
  settle();
  const auto wide = inlineObjects(*document, 1, 0);
  QCOMPARE(wide.size(), 1);
  QVERIFY(wide[0].m_format.width() > 0);
  QVERIFY(wide[0].m_format.width() < sheet->document()->textWidth() / 2);
  QVERIFY(wide[0].m_format.width() < image.m_logicalSize.width());
  QVERIFY(qAbs(wide[0].m_format.height() / wide[0].m_format.width() - 2.0 / 3.0) < 0.01);
  const int wideHeight = widget.heightForWidth(700);
  QVERIFY(wideHeight >= wide[0].m_format.height());
  showOffScreen(widget, 360);
  settle();
  const auto narrow = inlineObjects(*document, 1, 0);
  QCOMPARE(narrow.size(), 1);
  QVERIFY(narrow[0].m_format.width() < wide[0].m_format.width());
  QVERIFY(narrow[0].m_format.width() < sheet->document()->textWidth() / 2);
  QVERIFY(qAbs(narrow[0].m_format.height() / narrow[0].m_format.width() - 2.0 / 3.0) < 0.01);
  QVERIFY(widget.heightForWidth(360) < wideHeight);
  const auto bounds = sheet->document()->documentLayout()->frameBoundingRect(document->table());
  QVERIFY(bounds.width() <= sheet->document()->textWidth() + 2);
  // Host-assigned resize suppresses redundant geometry notifications. A
  // producer size change must notify the host so its reserved band is measured.
  QSignalSpy geometry(sheet, &TablePreviewSheet::preferredGeometryChanged);
  // A small result is never enlarged to fill the column share.
  image.m_logicalSize = QSize(20, 12);
  widget.setInlinePreviews(PreviewData::ImageLink, {image});
  settle();
  QTRY_VERIFY(geometry.count() > 0);
  const auto small = inlineObjects(*document, 1, 0);
  QCOMPARE(small.size(), 1);
  QCOMPARE(small[0].m_format.width(), qreal(20));
  QCOMPARE(small[0].m_format.height(), qreal(12));
  QCOMPARE(document->cells()[1][0], source);
}

void TestTablePreview::testInlineBindingsKeepClipboardAndSerializationSourceOnly() {
  const QString image = QStringLiteral("![x](asset.png)");
  const QString math = QStringLiteral("$x^2$");
  const QString source = QStringLiteral("A ") + image + QStringLiteral(" B ") + math +
                         QStringLiteral(" C") + QChar::ObjectReplacementCharacter;
  const QVector<QVector<QString>> cells{{QStringLiteral("h"), QStringLiteral("j")},
                                        {source, QStringLiteral("b")}};
  TablePreviewWidget widget(nullptr, nullptr);
  QVERIFY(widget.setPreview(
      makeSnapshot(cells, {PreviewTableAlignment::None, PreviewTableAlignment::None})));
  auto sheet = sheetOf(widget);
  QVERIFY(sheet);
  showOffScreen(widget, 900);
  auto document = sheet->tableDocument();
  const QString markdown = document->toMarkdown();
  const QString standalone = document->toStandaloneMarkdown();
  const QString html = document->toHtml();
  widget.setInlinePreviews(PreviewData::ImageLink,
                           {inlinePreview(1, 0, source, image, PreviewData::ImageLink)});
  widget.setInlinePreviews(PreviewData::MathBlock,
                           {inlinePreview(1, 0, source, math, PreviewData::MathBlock)});
  QCOMPARE(inlineObjects(*document, 1, 0).size(), 2);
  QCOMPARE(document->cells(), cells);
  QCOMPARE(document->toMarkdown(), markdown);
  QCOMPARE(document->toStandaloneMarkdown(), standalone);
  QCOMPARE(document->toHtml(), html);
  QVERIFY(!markdown.contains(QStringLiteral("vte-table-preview:")));
  QCOMPARE(markdown.count(QChar::ObjectReplacementCharacter), 1);

  const auto cell = document->table()->cellAt(1, 0);
  QTextCursor selection = cell.firstCursorPosition();
  selection.setPosition(cell.lastPosition(), QTextCursor::KeepAnchor);
  sheet->setTextCursor(selection);
  sheet->copy();
  QCOMPARE(QApplication::clipboard()->text(), source);
  QVERIFY(!QApplication::clipboard()->mimeData()->hasImage());
  QVERIFY(!QApplication::clipboard()->mimeData()->hasHtml());

  sheet->setTextCursor(selectCells(*document, 0, 0, 1, 1));
  QVERIFY(sheet->textCursor().hasComplexSelection());
  sheet->copy();
  QCOMPARE(QApplication::clipboard()->text(),
           QStringLiteral("h\tj\n") + source + QStringLiteral("\tb"));
  QVERIFY(sheet->textCursor().hasComplexSelection());
  QVERIFY(!QApplication::clipboard()->mimeData()->hasImage());
  QVERIFY(!QApplication::clipboard()->mimeData()->hasHtml());

  {
    QScopedPointer<QMenu> menu(menuForCell(sheet, 1, 0));
    auto action = actionNamed(menu.data(), "CopyAsMarkdown");
    QVERIFY(action);
    action->trigger();
    QCOMPARE(QApplication::clipboard()->text(), standalone);
  }
  {
    QScopedPointer<QMenu> menu(menuForCell(sheet, 1, 0));
    auto action = actionNamed(menu.data(), "CopyAsHtml");
    QVERIFY(action);
    action->trigger();
    const auto mime = QApplication::clipboard()->mimeData();
    QVERIFY(mime->hasHtml());
    QCOMPARE(mime->text(), html);
    QVERIFY(mime->html().contains(QStringLiteral("src=\"asset.png\"")));
    QCOMPARE(mime->html(), html);
    QVERIFY(!mime->html().contains(QStringLiteral("vte-table-preview:")));
    QVERIFY(!mime->hasImage());
  }
  QCOMPARE(document->cells(), cells);
}

void TestTablePreview::testInlineBindingsSourceUndoAndRedo() {
  const QString image = QStringLiteral("![x](a.png)");
  const QString math = QStringLiteral("$x^2$");
  const QString source = image + QStringLiteral(" ") + math;
  SheetHarness harness(
      makeSnapshot({{QStringLiteral("h")}, {source}}, {PreviewTableAlignment::None}));
  auto sheet = harness.sheet();
  QVERIFY(sheet);
  showOffScreen(*harness.widget(), 600);
  putCaretIn(sheet, 1, 0);
  auto document = sheet->tableDocument();
  harness.widget()->setInlinePreviews(PreviewData::ImageLink,
                                      {inlinePreview(1, 0, source, image, PreviewData::ImageLink)});
  harness.widget()->setInlinePreviews(PreviewData::MathBlock,
                                      {inlinePreview(1, 0, source, math, PreviewData::MathBlock)});
  QCOMPARE(inlineObjects(*document, 1, 0).size(), 2);
  QCOMPARE(sheet->undoRingDepth(), 0);
  QSignalSpy undo(harness.widget(), &TablePreviewWidget::undoRequested);
  QSignalSpy redo(harness.widget(), &TablePreviewWidget::redoRequested);
  QTest::keyClicks(sheet, QStringLiteral(" tail"));
  QCOMPARE(document->cells()[1][0], source + QStringLiteral(" tail"));
  QCOMPARE(inlineObjects(*document, 1, 0).size(), 2);
  QCOMPARE(sheet->undoRingDepth(), 1);
  QTest::keyClick(sheet, Qt::Key_Z, Qt::ControlModifier);
  QCOMPARE(document->cells()[1][0], source);
  QCOMPARE(sheet->undoRingDepth(), 0);
  QCOMPARE(sheet->redoRingDepth(), 1);
  QCOMPARE(undo.count(), 0);
  QTest::keyClick(sheet, Qt::Key_Z, Qt::ControlModifier | Qt::ShiftModifier);
  QCOMPARE(document->cells()[1][0], source + QStringLiteral(" tail"));
  QCOMPARE(sheet->undoRingDepth(), 1);
  QCOMPARE(sheet->redoRingDepth(), 0);
  QCOMPARE(redo.count(), 0);
  QCOMPARE(harness.requestCount(), 0);
  harness.widget()->flushNow();
  QCOMPARE(harness.requestCount(), 1);
  QCOMPARE(harness.lastRequest(),
           QStringLiteral("| h |\n| --- |\n| ") + source + QStringLiteral(" tail |"));
  QVERIFY(!harness.lastRequest().contains(QChar::ObjectReplacementCharacter));
  QVERIFY(!harness.lastRequest().contains(QStringLiteral("vte-table-preview:")));
}

void TestTablePreview::testInlineBindingsFormattingKeepsTypedElements() {
  const QString image = QStringLiteral("![x](a.png)");
  const QString math = QStringLiteral("$x^2$");
  const QString source = image + QStringLiteral(" ") + math;
  SheetHarness harness(
      makeSnapshot({{QStringLiteral("h")}, {source}}, {PreviewTableAlignment::None}));
  auto sheet = harness.sheet();
  QVERIFY(sheet);
  showOffScreen(*harness.widget(), 700);
  auto document = sheet->tableDocument();
  harness.widget()->setInlinePreviews(PreviewData::ImageLink,
                                      {inlinePreview(1, 0, source, image, PreviewData::ImageLink)});
  harness.widget()->setInlinePreviews(PreviewData::MathBlock,
                                      {inlinePreview(1, 0, source, math, PreviewData::MathBlock)});
  selectSource(sheet, 1, 0, 0, source.size());
  sheet->handleTypeAction(TypeAction::TypeBold);
  QCOMPARE(document->cells()[1][0], QStringLiteral("**") + source + QStringLiteral("**"));
  QVERIFY(!sheet->textCursor().hasSelection());
  auto objects = inlineObjects(*document, 1, 0);
  QCOMPARE(objects.size(), 2);
  QCOMPARE(objects[0].m_sourceOffset, int(image.size()) + 2);
  QCOMPARE(objects[1].m_sourceOffset, int(source.size()) + 2);
  QCOMPARE(sheet->undoRingDepth(), 1);
  sheet->refreshFormats();
  harness.widget()->setSyntaxStyles(makeSyntaxStyles(Qt::blue));
  objects = inlineObjects(*document, 1, 0);
  QCOMPARE(objects.size(), 2);
  QVERIFY(!inlineResource(*document, objects[0].m_format).isNull());
  QCOMPARE(objects[0].m_format.width(), qreal(24));
  QCOMPARE(objects[0].m_format.height(), qreal(18));
  QCOMPARE(sheet->undoRingDepth(), 1);
  selectSource(sheet, 1, 0, 0, document->cells()[1][0].size());
  sheet->handleTypeAction(TypeAction::TypeBold);
  QCOMPARE(document->cells()[1][0], source);
  QCOMPARE(inlineObjects(*document, 1, 0).size(), 2);
  QVERIFY(!sheet->textCursor().hasSelection());
  selectSource(sheet, 1, 0, 0, document->cells()[1][0].size());
  sheet->handleTypeAction(TypeAction::TypeCode);
  QCOMPARE(document->cells()[1][0], QStringLiteral("`") + source + QStringLiteral("`"));
  QVERIFY(!sheet->textCursor().hasSelection());
  QCOMPARE(inlineObjects(*document, 1, 0).size(), 0);
  QVERIFY(!document->toMarkdown().contains(QChar::ObjectReplacementCharacter));
}

void TestTablePreview::testInlineBindingsTrackEditsAndRejectStaleCells() {
  const QString image = QStringLiteral("![x](a.png)");
  const QString math = QStringLiteral("$x^2$");
  const QString source = image + QStringLiteral(" ") + math + QStringLiteral(" tail");
  SheetHarness harness(
      makeSnapshot({{QStringLiteral("h")}, {source}}, {PreviewTableAlignment::None}));
  auto sheet = harness.sheet();
  QVERIFY(sheet);
  showOffScreen(*harness.widget(), 800);
  auto document = sheet->tableDocument();
  const auto imageRecord = inlinePreview(1, 0, source, image, PreviewData::ImageLink);
  const auto mathRecord = inlinePreview(1, 0, source, math, PreviewData::MathBlock);
  harness.widget()->setInlinePreviews(PreviewData::ImageLink, {imageRecord});
  harness.widget()->setInlinePreviews(PreviewData::MathBlock, {mathRecord});
  selectSource(sheet, 1, 0, 0, 0);
  QTest::keyClicks(sheet, QStringLiteral("pre "));
  QString live = QStringLiteral("pre ") + source;
  QCOMPARE(document->cells()[1][0], live);
  auto objects = inlineObjects(*document, 1, 0);
  QCOMPARE(objects.size(), 2);
  QCOMPARE(objects[0].m_sourceOffset, imageRecord.m_end + 4);
  QCOMPARE(objects[1].m_sourceOffset, mathRecord.m_end + 4);

  // Old offsets cannot be reapplied to this ahead cell, but its live bindings
  // are still valid and must not blink out when an older publication arrives.
  harness.widget()->setInlinePreviews(PreviewData::ImageLink, {imageRecord});
  harness.widget()->setInlinePreviews(PreviewData::MathBlock, {mathRecord});
  objects = inlineObjects(*document, 1, 0);
  QCOMPARE(objects.size(), 2);
  QCOMPARE(objects[0].m_sourceOffset, imageRecord.m_end + 4);
  QCOMPARE(objects[1].m_sourceOffset, mathRecord.m_end + 4);
  harness.widget()->setInlinePreviews(PreviewData::ImageLink, {});
  harness.widget()->setInlinePreviews(PreviewData::ImageLink, {imageRecord});
  objects = inlineObjects(*document, 1, 0);
  QCOMPARE(objects.size(), 1);
  QCOMPARE(objects[0].m_sourceOffset, mathRecord.m_end + 4);

  const auto currentImage = inlinePreview(1, 0, live, image, PreviewData::ImageLink);
  harness.widget()->setInlinePreviews(PreviewData::ImageLink, {currentImage});
  QCOMPARE(inlineObjects(*document, 1, 0).size(), 2);
  const int alt = live.indexOf(QStringLiteral("[x]")) + 1;
  selectSource(sheet, 1, 0, alt, alt + 1);
  QTest::keyClicks(sheet, QStringLiteral("y"));
  live.replace(alt, 1, QStringLiteral("y"));
  QCOMPARE(document->cells()[1][0], live);
  objects = inlineObjects(*document, 1, 0);
  QCOMPARE(objects.size(), 1);
  QCOMPARE(objects[0].m_sourceOffset, mathRecord.m_end + 4);
  harness.widget()->setInlinePreviews(PreviewData::ImageLink, {currentImage});
  QCOMPARE(inlineObjects(*document, 1, 0).size(), 1);

  const int mathStart = live.indexOf(math);
  selectSource(sheet, 1, 0, mathStart, mathStart + math.size());
  sheet->handleTypeAction(TypeAction::TypeCode);
  live.replace(mathStart, math.size(), QStringLiteral("`") + math + QStringLiteral("`"));
  QCOMPARE(document->cells()[1][0], live);
  QCOMPARE(inlineObjects(*document, 1, 0).size(), 0);
  QVERIFY(document->isIntact());
}

void TestTablePreview::testInlineBindingsCanonicalCellMapping_data() {
  QTest::addColumn<QString>("live");
  QTest::addColumn<QString>("published");
  QTest::addColumn<QString>("element");
  QTest::addColumn<QString>("publishedElement");
  QTest::newRow("bare-pipe-before")
      << QStringLiteral("| ![x](a.png)") << QStringLiteral("\\| ![x](a.png)")
      << QStringLiteral("![x](a.png)") << QStringLiteral("![x](a.png)");
  QTest::newRow("bare-pipe-in-alt")
      << QStringLiteral("![a|b](a.png)") << QStringLiteral("![a\\|b](a.png)")
      << QStringLiteral("![a|b](a.png)") << QStringLiteral("![a\\|b](a.png)");
  QTest::newRow("trimmed-whitespace")
      << QStringLiteral("  ![x](a.png) \t") << QStringLiteral("![x](a.png)")
      << QStringLiteral("![x](a.png)") << QStringLiteral("![x](a.png)");
  QTest::newRow("escaped-pipes-astral-two-elements")
      << QStringLiteral("\\| \U0001f600 ![a\\|b](a.png) $x^2$")
      << QStringLiteral("\\| \U0001f600 ![a\\|b](a.png) $x^2$") << QStringLiteral("![a\\|b](a.png)")
      << QStringLiteral("![a\\|b](a.png)");
  QTest::newRow("combined-canonicalization")
      << QStringLiteral("  | \U0001f600 ![a|b](a.png) $x^2$ \t")
      << QStringLiteral("\\| \U0001f600 ![a\\|b](a.png) $x^2$") << QStringLiteral("![a|b](a.png)")
      << QStringLiteral("![a\\|b](a.png)");
}

void TestTablePreview::testInlineBindingsCanonicalCellMapping() {
  QFETCH(QString, live);
  QFETCH(QString, published);
  QFETCH(QString, element);
  QFETCH(QString, publishedElement);
  SheetHarness harness(makeSnapshot({{QStringLiteral("h")}, {QStringLiteral("original")}},
                                    {PreviewTableAlignment::None}));
  auto sheet = harness.sheet();
  QVERIFY(sheet);
  showOffScreen(*harness.widget(), 900);
  auto document = sheet->tableDocument();
  selectSource(sheet, 1, 0, 0, QStringLiteral("original").size());
  QTextCursor insertion = sheet->textCursor();
  insertion.insertText(live);
  harness.widget()->flushNow();
  QCOMPARE(harness.requestCount(), 1);
  QVERIFY(harness.echo());
  QVERIFY(harness.deliver(harness.echo()));
  // Its accepted canonical parse echo must not replace the user's raw cell.
  QCOMPARE(document->cells()[1][0], live);
  const QString serialized = document->toMarkdown();
  const auto image = inlinePreview(1, 0, published, publishedElement, PreviewData::ImageLink);
  harness.widget()->setInlinePreviews(PreviewData::ImageLink, {image});
  const QString math = QStringLiteral("$x^2$");
  const bool hasMath = live.contains(math);
  if (hasMath) {
    harness.widget()->setInlinePreviews(
        PreviewData::MathBlock, {inlinePreview(1, 0, published, math, PreviewData::MathBlock)});
  }
  const auto objects = inlineObjects(*document, 1, 0);
  QCOMPARE(objects.size(), hasMath ? 2 : 1);
  QCOMPARE(objects[0].m_sourceOffset, int(live.indexOf(element) + element.size()));
  QVERIFY(!inlineResource(*document, objects[0].m_format).isNull());
  if (hasMath) {
    QCOMPARE(objects[1].m_sourceOffset, int(live.indexOf(math) + math.size()));
  }
  QCOMPARE(document->cells()[1][0], live);
  QCOMPARE(document->toMarkdown(), serialized);
  harness.widget()->flushNow();
  QCOMPARE(harness.requestCount(), 1);
}

void TestTablePreview::testInlineBindingsRejectInvalidRecords_data() {
  QTest::addColumn<int>("invalidCase");
  QTest::newRow("negative-start") << 0;
  QTest::newRow("past-cell-end") << 1;
  QTest::newRow("empty-range") << 2;
  QTest::newRow("partial-element-range") << 3;
  QTest::newRow("wrong-element-spelling") << 4;
  QTest::newRow("different-source-cell") << 5;
  QTest::newRow("image-tagged-as-math") << 6;
  QTest::newRow("code-block-source") << 7;
  QTest::newRow("missing-pixmap") << 8;
  QTest::newRow("zero-logical-width") << 9;
  QTest::newRow("negative-logical-height") << 10;
  QTest::newRow("outside-grid") << 11;
  QTest::newRow("code-wrapped-image") << 12;
}

void TestTablePreview::testInlineBindingsRejectInvalidRecords() {
  QFETCH(int, invalidCase);
  const QString image = QStringLiteral("![x](a.png)");
  const QString source =
      invalidCase == 12 ? QStringLiteral("`") + image + QStringLiteral("`") : image;
  TablePreviewDocument document;
  document.setTable(makeSnapshot({{QStringLiteral("h")}, {source}}, {PreviewTableAlignment::None}));
  const QString serialized = document.toMarkdown();
  auto record = inlinePreview(1, 0, source, image, PreviewData::ImageLink);
  switch (invalidCase) {
  case 0:
    record.m_start = -1;
    break;
  case 1:
    record.m_end = source.size() + 1;
    break;
  case 2:
    record.m_end = record.m_start;
    break;
  case 3:
    ++record.m_start;
    record.m_elementSource.remove(0, 1);
    break;
  case 4:
    record.m_elementSource = QStringLiteral("![y](a.png)");
    break;
  case 5:
    record.m_sourceCell = QStringLiteral("prefix ") + source;
    break;
  case 6:
    record.m_source = PreviewData::MathBlock;
    break;
  case 7:
    record.m_source = PreviewData::CodeBlock;
    break;
  case 8:
    record.m_image = QPixmap();
    break;
  case 9:
    record.m_logicalSize.setWidth(0);
    break;
  case 10:
    record.m_logicalSize.setHeight(-1);
    break;
  case 11:
    record.m_column = 1;
    break;
  case 12:
    break;
  }
  document.setInlinePreviews(record.m_source, {record});
  QCOMPARE(inlineObjects(document, 1, 0).size(), 0);
  QCOMPARE(document.cells()[1][0], source);
  QCOMPARE(document.toMarkdown(), serialized);
}

void TestTablePreview::testInlineBindingsDoNotDuplicateOverlappingRecords() {
  const QString source = QStringLiteral("![x](a.png)");
  TablePreviewDocument document;
  document.setTable(makeSnapshot({{QStringLiteral("h")}, {source}}, {PreviewTableAlignment::None}));
  const auto record = inlinePreview(1, 0, source, source, PreviewData::ImageLink);
  auto conflicting = record;
  conflicting.m_image = inlinePixmap(QSize(24, 18), Qt::blue);
  document.setInlinePreviews(PreviewData::ImageLink, {record, conflicting});
  const auto objects = inlineObjects(document, 1, 0);
  // Rejecting the ambiguous pair or retaining one is safe; two objects for the
  // same source interval would not be a complete non-overlapping publication.
  QVERIFY(objects.size() <= 1);
  for (const auto &object : objects) {
    QCOMPARE(object.m_sourceOffset, int(source.size()));
    QVERIFY(!inlineResource(document, object.m_format).isNull());
  }
  QCOMPARE(document.cells()[1][0], source);
}

void TestTablePreview::testInlineBindingsRetireAndReuseResources() {
  const QString image = QStringLiteral("![x](a.png)");
  const QString math = QStringLiteral("$x^2$");
  const QString source = image + QStringLiteral(" ") + math;
  TablePreviewDocument document;
  document.setTable(
      makeSnapshot({{QStringLiteral("h")}, {source}, {source}}, {PreviewTableAlignment::None}));
  document.document()->setTextWidth(700);
  const auto first = inlinePreview(1, 0, source, image, PreviewData::ImageLink);
  const auto second = inlinePreview(2, 0, source, image, PreviewData::ImageLink);
  document.setInlinePreviews(PreviewData::ImageLink, {first, second});
  document.setInlinePreviews(PreviewData::MathBlock,
                             {inlinePreview(1, 0, source, math, PreviewData::MathBlock)});
  auto firstObjects = inlineObjects(document, 1, 0);
  auto secondObjects = inlineObjects(document, 2, 0);
  QCOMPARE(firstObjects.size(), 2);
  QCOMPARE(secondObjects.size(), 1);
  const QString firstSlot = firstObjects[0].m_format.name();
  const QString secondSlot = secondObjects[0].m_format.name();
  const auto mathFormat = firstObjects[1].m_format;
  QVERIFY(firstSlot != secondSlot);
  QVERIFY(!inlineResource(document, mathFormat).isNull());

  // A complete nonempty publication removes an unmatched pristine cell.
  document.setInlinePreviews(PreviewData::ImageLink, {first});
  QCOMPARE(inlineObjects(document, 2, 0).size(), 0);
  QVERIFY(!document.document()->resource(QTextDocument::ImageResource, QUrl(secondSlot)).isValid());
  QCOMPARE(inlineObjects(document, 1, 0).size(), 2);
  document.setInlinePreviews(PreviewData::ImageLink, {first, second});
  secondObjects = inlineObjects(document, 2, 0);
  QCOMPARE(secondObjects.size(), 1);
  QCOMPARE(secondObjects[0].m_format.name(), secondSlot);

  // The same omission must not discard a still-valid binding in an ahead cell.
  QTextCursor insertion = document.table()->cellAt(2, 0).firstCursorPosition();
  insertion.insertText(QStringLiteral("pre "));
  document.revalidateInlinePreviews();
  document.setInlinePreviews(PreviewData::ImageLink, {first});
  secondObjects = inlineObjects(document, 2, 0);
  QCOMPARE(secondObjects.size(), 1);
  QCOMPARE(secondObjects[0].m_sourceOffset, int(image.size()) + 4);
  QCOMPARE(document.cells()[2][0], QStringLiteral("pre ") + source);

  document.setInlinePreviews(PreviewData::ImageLink, {});
  QCOMPARE(inlineObjects(document, 2, 0).size(), 0);
  firstObjects = inlineObjects(document, 1, 0);
  QCOMPARE(firstObjects.size(), 1);
  QCOMPARE(firstObjects[0].m_sourceOffset, int(source.size()));
  QVERIFY(!inlineResource(document, mathFormat).isNull());
  QVERIFY(!document.document()->resource(QTextDocument::ImageResource, QUrl(firstSlot)).isValid());
  QVERIFY(!document.document()->resource(QTextDocument::ImageResource, QUrl(secondSlot)).isValid());

  const QStringList retiredSlots{firstSlot, secondSlot};
  for (const QColor &color : {QColor(Qt::green), QColor(Qt::blue), QColor(Qt::yellow)}) {
    auto replacement = first;
    replacement.m_image = inlinePixmap(replacement.m_logicalSize, color);
    document.setInlinePreviews(PreviewData::ImageLink, {replacement});
    const auto objects = inlineObjects(document, 1, 0);
    QCOMPARE(objects.size(), 2);
    QVERIFY(retiredSlots.contains(objects[0].m_format.name()));
    QCOMPARE(inlineResource(document, objects[0].m_format).toImage().pixelColor(0, 0), color);
    const auto slot = QUrl(objects[0].m_format.name());
    document.setInlinePreviews(PreviewData::ImageLink, {});
    QVERIFY(!document.document()->resource(QTextDocument::ImageResource, slot).isValid());
  }
  document.setInlinePreviews(PreviewData::MathBlock, {});
  QCOMPARE(inlineObjects(document, 1, 0).size(), 0);
  QVERIFY(!document.document()
               ->resource(QTextDocument::ImageResource, QUrl(mathFormat.name()))
               .isValid());

  document.setInlinePreviews(PreviewData::ImageLink, {first});
  const auto restored = inlineObjects(document, 1, 0);
  QCOMPARE(restored.size(), 1);
  const QUrl removedSlot(restored[0].m_format.name());
  const auto cell = document.table()->cellAt(1, 0);
  QTextCursor removal = cell.firstCursorPosition();
  removal.setPosition(cell.lastPosition(), QTextCursor::KeepAnchor);
  removal.removeSelectedText();
  document.revalidateInlinePreviews();
  QCOMPARE(document.cells()[1][0], QString());
  QCOMPARE(inlineObjects(document, 1, 0).size(), 0);
  QVERIFY(!document.document()->resource(QTextDocument::ImageResource, removedSlot).isValid());
}

void TestTablePreview::testInlineBindingsLeaveHtmlAndMergedCellsSourceOnly() {
  const QString image = QStringLiteral("![x](a.png)");
  const QString math = QStringLiteral("$x^2$");
  const QVector<QVector<QString>> htmlCells{{image, QString()}, {math, QStringLiteral("b")}};
  const QVector<QVector<QPoint>> spans{{QPoint(2, 1), QPoint(0, 0)}, {QPoint(1, 1), QPoint(1, 1)}};
  for (bool markdownBacked : {false, true}) {
    TablePreviewDocument document;
    document.setTable(makeHtmlSnapshot(htmlCells, spans, false, markdownBacked));
    const QString serialized = document.toMarkdown();
    document.setInlinePreviews(PreviewData::ImageLink,
                               {inlinePreview(0, 0, image, image, PreviewData::ImageLink)});
    document.setInlinePreviews(PreviewData::MathBlock,
                               {inlinePreview(1, 0, math, math, PreviewData::MathBlock)});
    QCOMPARE(inlineObjects(document, 0, 0).size(), 0);
    QCOMPARE(inlineObjects(document, 1, 0).size(), 0);
    QCOMPARE(document.cells(), htmlCells);
    QCOMPARE(document.toMarkdown(), serialized);
    QCOMPARE(document.colSpanAt(0, 0), 2);
  }

  TablePreviewDocument document;
  document.setTable(makeSnapshot({{QStringLiteral("h"), QStringLiteral("j")}, {image, math}},
                                 {PreviewTableAlignment::None, PreviewTableAlignment::None}));
  document.document()->setTextWidth(700);
  document.setInlinePreviews(PreviewData::ImageLink,
                             {inlinePreview(1, 0, image, image, PreviewData::ImageLink)});
  document.setInlinePreviews(PreviewData::MathBlock,
                             {inlinePreview(1, 1, math, math, PreviewData::MathBlock)});
  const auto images = inlineObjects(document, 1, 0);
  const auto formulas = inlineObjects(document, 1, 1);
  QCOMPARE(images.size(), 1);
  QCOMPARE(formulas.size(), 1);
  const QStringList resourceNames{images[0].m_format.name(), formulas[0].m_format.name()};
  QVERIFY(document.mergeCells(selectCells(document, 1, 0, 1, 1)));
  QCOMPARE(document.syntax(), PreviewTableSyntax::Html);
  QCOMPARE(document.cells()[1][0], image + QStringLiteral(" ") + math);
  QCOMPARE(document.cells()[1][1], QString());
  QCOMPARE(inlineObjects(document, 1, 0).size(), 0);
  QVERIFY(!document.toMarkdown().contains(QChar::ObjectReplacementCharacter));
  QVERIFY(!document.toMarkdown().contains(QStringLiteral("vte-table-preview:")));
  for (const auto &slot : resourceNames) {
    QVERIFY(!document.document()->resource(QTextDocument::ImageResource, QUrl(slot)).isValid());
  }
}

void TestTablePreview::testInlineBindingsDoNotCreateSourceCommitsOrUndoSteps() {
  const QString image = QStringLiteral("![x](a.png)");
  const QString math = QStringLiteral("$x^2$");
  const QString source = image + QStringLiteral(" ") + math;
  const auto snapshot =
      makeSnapshot({{QStringLiteral("h")}, {source}}, {PreviewTableAlignment::None});
  SheetHarness harness(snapshot);
  auto sheet = harness.sheet();
  QVERIFY(sheet);
  showOffScreen(*harness.widget(), 700);
  putCaretIn(sheet, 1, 0);
  auto document = sheet->tableDocument();
  auto record = inlinePreview(1, 0, source, image, PreviewData::ImageLink);
  harness.widget()->setInlinePreviews(PreviewData::ImageLink, {record});
  harness.widget()->setInlinePreviews(PreviewData::MathBlock,
                                      {inlinePreview(1, 0, source, math, PreviewData::MathBlock)});
  QCOMPARE(inlineObjects(*document, 1, 0).size(), 2);
  QCOMPARE(sheet->undoRingDepth(), 0);
  QCOMPARE(sheet->redoRingDepth(), 0);

  record.m_image = inlinePixmap(record.m_logicalSize, Qt::blue, 2);
  harness.widget()->setInlinePreviews(PreviewData::ImageLink, {record});
  QCOMPARE(sheet->undoRingDepth(), 0);
  record.m_logicalSize = QSize(48, 36);
  harness.widget()->setInlinePreviews(PreviewData::ImageLink, {record});
  auto objects = inlineObjects(*document, 1, 0);
  QCOMPARE(objects.size(), 2);
  QCOMPARE(objects[0].m_format.width(), qreal(48));
  QCOMPARE(objects[0].m_format.height(), qreal(36));
  QCOMPARE(sheet->undoRingDepth(), 0);

  record.m_image = inlinePixmap(QSize(24, 18), Qt::transparent, 2);
  {
    QPainter painter(&record.m_image);
    painter.fillRect(QRect(8, 6, 8, 6), Qt::red);
  }
  record.m_backgroundColor = qRgb(255, 255, 0);
  harness.widget()->setInlinePreviews(PreviewData::ImageLink, {record});
  objects = inlineObjects(*document, 1, 0);
  QCOMPARE(objects.size(), 2);
  const auto composite = inlineResource(*document, objects[0].m_format);
  QVERIFY(!composite.isNull());
  QCOMPARE(composite.devicePixelRatio(), qreal(2));
  QCOMPARE(composite.toImage().pixelColor(0, 0), QColor(Qt::yellow));
  QCOMPARE(composite.toImage().pixelColor(20, 16), QColor(Qt::red));
  QCOMPARE(qAlpha(record.m_image.toImage().pixel(0, 0)), 0);
  QCOMPARE(sheet->undoRingDepth(), 0);
  showOffScreen(*harness.widget(), 400);
  harness.widget()->setInlinePreviews(PreviewData::ImageLink, {});
  QCOMPARE(inlineObjects(*document, 1, 0).size(), 1);
  harness.widget()->setInlinePreviews(PreviewData::MathBlock, {});
  QCOMPARE(inlineObjects(*document, 1, 0).size(), 0);
  waitForCommit();
  QCOMPARE(document->cells()[1][0], source);
  QCOMPARE(document->toMarkdown(), snapshot->sourceMarkdown());
  QCOMPARE(harness.requestCount(), 0);
  QCOMPARE(sheet->undoRingDepth(), 0);
  QCOMPARE(sheet->redoRingDepth(), 0);
  QVERIFY(!sheet->document()->isUndoAvailable());

  // Presentation refreshes between typing and Undo cannot add a second step.
  QTest::keyClicks(sheet, QStringLiteral(" tail"));
  const QString edited = source + QStringLiteral(" tail");
  harness.widget()->setInlinePreviews(PreviewData::ImageLink,
                                      {inlinePreview(1, 0, edited, image, PreviewData::ImageLink)});
  QCOMPARE(inlineObjects(*document, 1, 0).size(), 1);
  harness.widget()->setInlinePreviews(PreviewData::ImageLink, {});
  QCOMPARE(sheet->undoRingDepth(), 1);
  QTest::keyClick(sheet, Qt::Key_Z, Qt::ControlModifier);
  QCOMPARE(document->cells()[1][0], source);
  QCOMPARE(sheet->undoRingDepth(), 0);
  harness.widget()->flushNow();
  QCOMPARE(harness.requestCount(), 0);
  putCaretIn(sheet, 1, 0);
  QTest::keyClicks(sheet, QStringLiteral("!"));
  waitForCommit();
  QCOMPARE(harness.requestCount(), 1);
  QCOMPARE(harness.lastRequest(),
           QStringLiteral("| h |\n| --- |\n| ") + source + QStringLiteral("! |"));
}

void TestTablePreview::testInlineBindingsDeferRefreshDuringComposition() {
  const QString image = QStringLiteral("![x](a.png)");
  const QString source = image + QStringLiteral(" tail");
  SheetHarness harness(
      makeSnapshot({{QStringLiteral("h")}, {source}}, {PreviewTableAlignment::None}));
  auto sheet = harness.sheet();
  QVERIFY(sheet);
  showOffScreen(*harness.widget(), 700);
  sheet->setFocus();
  putCaretIn(sheet, 1, 0);
  auto document = sheet->tableDocument();
  auto record = inlinePreview(1, 0, source, image, PreviewData::ImageLink, QSize(20, 16));
  harness.widget()->setInlinePreviews(PreviewData::ImageLink, {record});
  QCOMPARE(inlineObjects(*document, 1, 0).size(), 1);
  const QString composing = QStringLiteral("\u3042\u3044");
  QList<QInputMethodEvent::Attribute> attributes;
  attributes.append(QInputMethodEvent::Attribute(QInputMethodEvent::Cursor, 2, 1, QVariant()));
  QInputMethodEvent preedit(composing, attributes);
  QApplication::sendEvent(sheet, &preedit);
  QVERIFY(sheet->textCursor().block().layout());
  QCOMPARE(sheet->textCursor().block().layout()->preeditAreaText(), composing);
  record.m_image = inlinePixmap(QSize(40, 32), Qt::green);
  record.m_logicalSize = QSize(40, 32);
  harness.widget()->setInlinePreviews(PreviewData::ImageLink, {record});
  settle();
  auto objects = inlineObjects(*document, 1, 0);
  QCOMPARE(objects.size(), 1);
  QCOMPARE(objects[0].m_format.width(), qreal(20));
  QCOMPARE(inlineResource(*document, objects[0].m_format).toImage().pixelColor(0, 0),
           QColor(Qt::red));
  QCOMPARE(sheet->textCursor().block().layout()->preeditAreaText(), composing);
  QCOMPARE(document->cells()[1][0], source);
  QCOMPARE(sheet->undoRingDepth(), 0);
  QCOMPARE(harness.requestCount(), 0);

  // Synthetic platform completion with no committed text ends the preedit.
  // The deferred raster/geometry becomes visible without a source mutation.
  QInputMethodEvent endComposition;
  QApplication::sendEvent(sheet, &endComposition);
  settle();
  QCOMPARE(sheet->textCursor().block().layout()->preeditAreaText(), QString());
  objects = inlineObjects(*document, 1, 0);
  QCOMPARE(objects.size(), 1);
  QCOMPARE(objects[0].m_format.width(), qreal(40));
  QCOMPARE(objects[0].m_format.height(), qreal(32));
  QCOMPARE(inlineResource(*document, objects[0].m_format).toImage().pixelColor(0, 0),
           QColor(Qt::green));
  QCOMPARE(document->cells()[1][0], source);
  QCOMPARE(sheet->undoRingDepth(), 0);
  QCOMPARE(harness.requestCount(), 0);
}

void TestTablePreview::testInlineBindingsClearSurvivesDeferredPublication() {
  const QString image = QStringLiteral("![x](a.png)");
  SheetHarness harness(
      makeSnapshot({{QStringLiteral("h"), QStringLiteral("other")}, {image, image}},
                   {PreviewTableAlignment::None, PreviewTableAlignment::None}));
  auto sheet = harness.sheet();
  QVERIFY(sheet);
  showOffScreen(*harness.widget(), 700);
  sheet->setFocus();
  auto document = sheet->tableDocument();
  const auto first = inlinePreview(1, 0, image, image, PreviewData::ImageLink);
  auto second = inlinePreview(1, 1, image, image, PreviewData::ImageLink);
  harness.widget()->setInlinePreviews(PreviewData::ImageLink, {first, second});
  selectSource(sheet, 1, 0, 0, 0);
  QTest::keyClicks(sheet, QStringLiteral("lead "));
  QCOMPARE(inlineObjects(*document, 1, 0).size(), 1);
  const QString dirty = QStringLiteral("lead ") + image;
  QCOMPARE(document->cells()[1][0], dirty);

  QInputMethodEvent preedit(QStringLiteral("\u3042"), {});
  QApplication::sendEvent(sheet, &preedit);
  QVERIFY(!sheet->textCursor().block().layout()->preeditAreaText().isEmpty());
  harness.widget()->setInlinePreviews(PreviewData::ImageLink, {});
  second.m_image = inlinePixmap(QSize(40, 32), Qt::green);
  harness.widget()->setInlinePreviews(PreviewData::ImageLink, {second});
  QInputMethodEvent endComposition;
  QApplication::sendEvent(sheet, &endComposition);
  QCOMPARE(inlineObjects(*document, 1, 0).size(), 0);
  const auto objects = inlineObjects(*document, 1, 1);
  QCOMPARE(objects.size(), 1);
  QCOMPARE(inlineResource(*document, objects.first().m_format).toImage().pixelColor(0, 0),
           QColor(Qt::green));
  QCOMPARE(document->cells()[1][0], dirty);
  QCOMPARE(document->cells()[1][1], image);
  QCOMPARE(harness.requestCount(), 0);
}

void TestTablePreview::testInlineBindingsOrderMultipleImagesInOneCell() {
  const QString image = QStringLiteral("![x](a.png)");
  const QString source = QStringLiteral("\U0001f600 ") + image + QStringLiteral(" ") + image;
  TablePreviewDocument document;
  document.setTable(makeSnapshot({{QStringLiteral("h"), QStringLiteral("j")}, {source, image}},
                                 {PreviewTableAlignment::None, PreviewTableAlignment::None}));
  document.document()->setTextWidth(900);
  const auto first =
      inlinePreview(1, 0, source, image, PreviewData::ImageLink, QSize(24, 18), Qt::red);
  auto second = first;
  second.m_start = source.lastIndexOf(image);
  second.m_end = second.m_start + image.size();
  second.m_image = inlinePixmap(QSize(24, 18), Qt::blue);
  const auto otherCell =
      inlinePreview(1, 1, image, image, PreviewData::ImageLink, QSize(24, 18), Qt::green);
  // Publication order is not document order, and equal spellings do not make
  // the two source intervals or the two cells interchangeable.
  document.setInlinePreviews(PreviewData::ImageLink, {second, otherCell, first});
  const auto objects = inlineObjects(document, 1, 0);
  const auto other = inlineObjects(document, 1, 1);
  QCOMPARE(objects.size(), 2);
  QCOMPARE(other.size(), 1);
  QCOMPARE(objects[0].m_sourceOffset, first.m_end);
  QCOMPARE(objects[1].m_sourceOffset, second.m_end);
  QCOMPARE(other[0].m_sourceOffset, int(image.size()));
  QCOMPARE(inlineResource(document, objects[0].m_format).toImage().pixelColor(0, 0),
           QColor(Qt::red));
  QCOMPARE(inlineResource(document, objects[1].m_format).toImage().pixelColor(0, 0),
           QColor(Qt::blue));
  QCOMPARE(inlineResource(document, other[0].m_format).toImage().pixelColor(0, 0),
           QColor(Qt::green));
  QCOMPARE(cellText(document.document(), 1, 0), source);
  QCOMPARE(document.cells()[1][0], source);
  QCOMPARE(document.cells()[1][1], image);
}

void TestTablePreview::testCellGrammarProfileInvalidatesCache() {
  const QString source = QStringLiteral("<b>tag</b> https://example.org");
  const auto snapshot =
      makeSnapshot({{QStringLiteral("header")}, {source}}, {PreviewTableAlignment::Left});
  auto styles = makeSyntaxStyles(Qt::red);
  styles[STYLE_HTML].setForeground(Qt::magenta);
  styles[STYLE_LINK].setForeground(Qt::blue);
  const int enabled = MarkdownDocument::viewerParseOptions(true, true);
  const int disabled = MarkdownDocument::viewerParseOptions(false, false);
  TablePreviewWidget widget(nullptr, nullptr);
  widget.setSyntaxStyles(styles, enabled);
  QVERIFY(widget.setPreview(snapshot));
  auto sheet = sheetOf(widget);
  QVERIFY(sheet);
  auto document = sheet->tableDocument();
  QVERIFY(document);
  putCaretIn(sheet, 1, 0);
  const auto cursor = sheet->textCursor();
  const QString markdown = document->toMarkdown();
  const int undoDepth = sheet->undoRingDepth();
  const int redoDepth = sheet->redoRingDepth();
  const int urlOffset = source.indexOf(QStringLiteral("https://"));
  QCOMPARE(formatAt(sheet->document(), 1, 0, 0).foreground().color(), QColor(Qt::magenta));
  QCOMPARE(formatAt(sheet->document(), 1, 0, urlOffset).foreground().color(), QColor(Qt::blue));
  QVERIFY(document->toHtml().contains(QStringLiteral("href=\"https://example.org\"")));
  const quint64 parsed = md::inlineSnippetParseCount();

  widget.setSyntaxStyles(styles, disabled);
  QCOMPARE(md::inlineSnippetParseCount(), parsed + 2);
  QVERIFY(formatAt(sheet->document(), 1, 0, 0).foreground().color() != QColor(Qt::magenta));
  QVERIFY(formatAt(sheet->document(), 1, 0, urlOffset).foreground().color() != QColor(Qt::blue));
  const QString html = document->toHtml();
  QVERIFY(html.contains(QStringLiteral("&lt;b&gt;tag&lt;/b&gt;")));
  QVERIFY(!html.contains(QStringLiteral("href=\"https://example.org\"")));
  widget.setSyntaxStyles(styles, disabled);
  QCOMPARE(md::inlineSnippetParseCount(), parsed + 2);

  widget.setSyntaxStyles(styles, enabled);
  QCOMPARE(md::inlineSnippetParseCount(), parsed + 4);
  QCOMPARE(formatAt(sheet->document(), 1, 0, 0).foreground().color(), QColor(Qt::magenta));
  QCOMPARE(formatAt(sheet->document(), 1, 0, urlOffset).foreground().color(), QColor(Qt::blue));
  QCOMPARE(document->toMarkdown(), markdown);
  QCOMPARE(document->cells().at(1).at(0), source);
  QCOMPARE(sheet->textCursor().position(), cursor.position());
  QCOMPARE(sheet->textCursor().anchor(), cursor.anchor());
  QCOMPARE(sheet->undoRingDepth(), undoDepth);
  QCOMPARE(sheet->redoRingDepth(), redoDepth);
}

void TestTablePreview::testDeleteTableActionEmitsSignal() {
  QScopedPointer<TablePreviewWidget> holder;
  auto widget = buildEditableSheet(holder);
  QVERIFY(widget);
  auto sheet = sheetOf(*widget);
  QVERIFY(sheet);

  QSignalSpy sheetSpy(sheet, &TablePreviewSheet::deleteTableRequested);
  QSignalSpy widgetSpy(widget, &TablePreviewWidget::deleteTableRequested);

  {
    QScopedPointer<QMenu> menu(menuForCell(sheet, 1, 1));
    QAction *action = actionNamed(menu.data(), "DeleteTable");
    QVERIFY(action);
    QVERIFY(action->isEnabled());
    action->trigger();
  }
  QCOMPARE(sheetSpy.count(), 1);
  QCOMPARE(widgetSpy.count(), 1);

  widget->revokeAuthority();
  QVERIFY(sheet->isReadOnly());
  {
    QScopedPointer<QMenu> menu(menuForCell(sheet, 1, 1));
    QAction *action = actionNamed(menu.data(), "DeleteTable");
    QVERIFY(action);
    QVERIFY(!action->isEnabled());
  }
}

void TestTablePreview::testTableLayoutGeometryAndSpans() {
  TablePreviewDocument doc;
  doc.setTable(makeSnapshot(
      {{QStringLiteral("H1"), QStringLiteral("H2"), QStringLiteral("H3")},
       {QStringLiteral("r1c0"), QStringLiteral("r1c1"), QStringLiteral("r1c2")},
       {QStringLiteral("r2c0"), QStringLiteral("r2c1"), QStringLiteral("r2c2")}},
      {PreviewTableAlignment::Left, PreviewTableAlignment::Center, PreviewTableAlignment::Right}));
  QVERIFY(doc.documentLayout() != nullptr);
  QVERIFY(doc.documentLayout()->isTableModeEnabled());

  TablePreviewSheet sheet;
  sheet.setTableDocument(&doc);
  sheet.resize(600, 300);
  sheet.show();
  QVERIFY(sheet.heightForWidth(600) > 0);

  const auto b00 = doc.table()->cellAt(0, 0).firstCursorPosition().block();
  const auto b01 = doc.table()->cellAt(0, 1).firstCursorPosition().block();
  const auto b10 = doc.table()->cellAt(1, 0).firstCursorPosition().block();
  const QRectF r00 = doc.documentLayout()->blockBoundingRect(b00);
  const QRectF r01 = doc.documentLayout()->blockBoundingRect(b01);
  const QRectF r10 = doc.documentLayout()->blockBoundingRect(b10);
  QVERIFY(r01.left() > r00.right());
  QCOMPARE(r00.top(), r01.top());
  QVERIFY(r10.top() > r00.bottom());

  // Hit-testing center of each cell resolves back to that cell's block.
  const int hit01 = doc.documentLayout()->hitTest(r01.center(), Qt::FuzzyHit);
  QCOMPARE(doc.document()->findBlock(hit01), b01);
  const int hit10 = doc.documentLayout()->hitTest(r10.center(), Qt::FuzzyHit);
  QCOMPARE(doc.document()->findBlock(hit10), b10);

  // Merge (1,0)..(2,1) and verify spanning geometry + paint.
  QTextCursor sel = doc.table()->cellAt(1, 0).firstCursorPosition();
  sel.setPosition(doc.table()->cellAt(2, 1).lastPosition(), QTextCursor::KeepAnchor);
  QVERIFY(doc.mergeCells(sel));
  QVERIFY(sheet.heightForWidth(600) > 0);
  QImage canvas(600, 300, QImage::Format_ARGB32_Premultiplied);
  canvas.fill(Qt::white);
  sheet.render(&canvas);
}

void TestTablePreview::testTableLayoutIncrementalEditMatchesFullRelayout() {
  TablePreviewDocument doc;
  doc.setTable(makeSnapshot({{QStringLiteral("Col1"), QStringLiteral("Col2")},
                             {QStringLiteral("short"), QStringLiteral("other")},
                             {QStringLiteral("row2"), QStringLiteral("tail")}},
                            {PreviewTableAlignment::None, PreviewTableAlignment::None}));
  TablePreviewSheet sheet;
  sheet.setTableDocument(&doc);
  const int hInitial = sheet.heightForWidth(400);
  QVERIFY(hInitial > 0);

  // Grow cell (1, 0) via incremental edit (multiple wrapped lines).
  QTextCursor c = doc.table()->cellAt(1, 0).lastCursorPosition();
  c.insertText(QStringLiteral(" word").repeated(30));
  const qreal incGrownH = doc.documentLayout()->documentSize().height();
  QVERIFY(incGrownH > hInitial);

  // Compare against a full relayout.
  doc.documentLayout()->relayout();
  const qreal fullGrownH = doc.documentLayout()->documentSize().height();
  QVERIFY(qFuzzyCompare(incGrownH + 1.0, fullGrownH + 1.0));

  // Shrink cell (1, 0) back to short text: immediately stays on frozen column widths
  // (no typing jitter), then after the 1s debounce timer rebalances columns back to initial width.
  QTextCursor clearCur = doc.table()->cellAt(1, 0).firstCursorPosition();
  clearCur.setPosition(doc.table()->cellAt(1, 0).lastPosition(), QTextCursor::KeepAnchor);
  clearCur.insertText(QStringLiteral("short"));
  const qreal incShrunkH = doc.documentLayout()->documentSize().height();
  QVERIFY(incShrunkH < incGrownH);
  doc.documentLayout()->relayout();
  const qreal fullShrunkH = doc.documentLayout()->documentSize().height();
  QVERIFY(qFuzzyCompare(fullShrunkH + 1.0, qreal(hInitial) + 1.0));

  // Typing a long word in col 1 keeps columns stable immediately, then auto-rebalances
  // 1s after typing stops so col 1 widens to fit it.
  const qreal col1WidthBefore =
      doc.documentLayout()
          ->blockBoundingRect(doc.table()->cellAt(0, 1).firstCursorPosition().block())
          .width();
  QTextCursor c1 = doc.table()->cellAt(0, 1).lastCursorPosition();
  c1.insertText(QStringLiteral("hahahahahahahahahahahahaha"));
  const qreal col1WidthImmediate =
      doc.documentLayout()
          ->blockBoundingRect(doc.table()->cellAt(0, 1).firstCursorPosition().block())
          .width();
  QVERIFY(qFuzzyCompare(col1WidthImmediate + 1.0, col1WidthBefore + 1.0));
  QTRY_VERIFY_WITH_TIMEOUT(
      doc.documentLayout()
              ->blockBoundingRect(doc.table()->cellAt(0, 1).firstCursorPosition().block())
              .width() > col1WidthBefore + 20.0,
      2000);
}

void TestTablePreview::testTableCellMarkdownConcealment() {
  TablePreviewDocument doc;
  doc.setTable(makeSnapshot({{QStringLiteral("H")}, {QStringLiteral("**bold** text")}},
                            {PreviewTableAlignment::None}));
  TablePreviewSheet sheet;
  sheet.setTableDocument(&doc);
  sheet.resize(500, 200);
  sheet.show();

  MarkdownConcealRules rules;
  rules.set(MarkdownConcealElement::StrongMarkers, MarkdownConcealHideSyntax{false});
  doc.setConcealRules(rules);

  const auto cell = doc.table()->cellAt(1, 0);
  const auto block = cell.firstCursorPosition().block();
  // Caret outside -> markers concealed (conceal markers present on block).
  doc.documentLayout()->setConcealCursorPosition(-1);
  const auto data = BlockLayoutData::get(block);
  QVERIFY(!data->m_concealMarkers.isEmpty());

  // Caret inside **bold** -> markers revealed.
  doc.documentLayout()->setConcealCursorPosition(cell.firstPosition() + 3);
  QVERIFY(data->m_concealMarkers.isEmpty());

  // Source text remains completely unmodified.
  QCOMPARE(doc.cells()[1][0], QStringLiteral("**bold** text"));
}

void TestTablePreview::testTableCellPersistentConcealmentEditing() {
  TablePreviewWidget widget(nullptr, nullptr);
  MarkdownConcealRules rules;
  rules.set(MarkdownConcealElement::StrongMarkers, MarkdownConcealHideSyntax{true});
  // Configure concealment BEFORE binding the table (Concern #4).
  widget.setConcealRules(rules);
  QVERIFY(widget.setPreview(makeSnapshot({{QStringLiteral("H")}, {QStringLiteral("a **bold** z")}},
                                         {PreviewTableAlignment::None})));
  auto sheet = sheetOf(widget);
  QVERIFY(sheet);
  showOffScreen(widget, 500);
  auto document = sheet->tableDocument();
  const auto cell = document->table()->cellAt(1, 0);
  const auto block = cell.firstCursorPosition().block();
  // Initial concealment must be active immediately after setPreview() before any edit.
  QVERIFY(!BlockLayoutData::get(block)->m_concealMarkers.isEmpty());

  // Caret navigation with persistent concealment: Left/Right skip hidden `**` markers.
  sheet->setFocus();
  QTextCursor c(sheet->document());
  c.setPosition(cell.firstPosition() + 2); // just before "**bold**"
  sheet->setTextCursor(c);
  QTest::keyClick(sheet, Qt::Key_Right);
  QCOMPARE(sheet->textCursor().position() - cell.firstPosition(), 5); // after 'b', skipping "**"
  QTest::keyClick(sheet, Qt::Key_Left);
  // Left must not get stuck on the hidden delimiter and snap back to 5.
  QVERIFY(sheet->textCursor().position() - cell.firstPosition() <= 4);

  // Backspace immediately after "bold" deletes 'd' rather than the hidden '*' delimiter.
  c.setPosition(cell.firstPosition() + 8); // right after 'd', before closing "**"
  sheet->setTextCursor(c);
  QTest::keyClick(sheet, Qt::Key_Backspace);
  QCOMPARE(document->cells()[1][0], QStringLiteral("a **bol** z"));

  // Outside-boundary affinity (Blocker #2): deleting 'a' after "**bold**a" and typing 'X'
  // keeps 'X' outside the closing "**" delimiter.
  QVERIFY(widget.setPreview(makeSnapshot({{QStringLiteral("H")}, {QStringLiteral("**bold**a")}},
                                         {PreviewTableAlignment::None})));
  settle();
  const auto cell2 = document->table()->cellAt(1, 0);
  c.setPosition(cell2.lastPosition()); // right after 'a'
  sheet->setTextCursor(c);
  QTest::keyClick(sheet, Qt::Key_Backspace);
  QCOMPARE(document->cells()[1][0], QStringLiteral("**bold**"));
  QTest::keyClicks(sheet, QStringLiteral("X"));
  QCOMPARE(document->cells()[1][0], QStringLiteral("**bold**X"));

  // Selecting and cutting the visible body of "**bold**X" removes the empty wrapper too.
  c.setPosition(cell2.firstPosition() + 2);
  c.setPosition(cell2.firstPosition() + 6, QTextCursor::KeepAnchor);
  sheet->setTextCursor(c);
  sheet->cut();
  settle();
  QCOMPARE(document->cells()[1][0], QStringLiteral("X"));

  // Clipboard selection expansion (R3 Blocker #2): selecting [2, 12) in "**bold** out"
  // expands to include the opening "**" on both copy and paste.
  QVERIFY(widget.setPreview(makeSnapshot({{QStringLiteral("H")}, {QStringLiteral("**bold** out")}},
                                         {PreviewTableAlignment::None})));
  settle();
  const auto cell3 = document->table()->cellAt(1, 0);
  c.setPosition(cell3.firstPosition() + 2);
  c.setPosition(cell3.firstPosition() + 12, QTextCursor::KeepAnchor);
  sheet->setTextCursor(c);
  QTest::keyClick(sheet, Qt::Key_C, Qt::ControlModifier);
  QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("**bold** out"));
  QApplication::clipboard()->setText(QStringLiteral("Y"));
  QTest::keyClick(sheet, Qt::Key_V, Qt::ControlModifier);
  settle();
  QCOMPARE(document->cells()[1][0], QStringLiteral("Y"));

  // IME commit replacing selected visible body preserves the formatting wrapper (R3 Blocker #3).
  QVERIFY(widget.setPreview(makeSnapshot({{QStringLiteral("H")}, {QStringLiteral("**bold**a")}},
                                         {PreviewTableAlignment::None})));
  settle();
  const auto cell4 = document->table()->cellAt(1, 0);
  c.setPosition(cell4.firstPosition() + 2);
  c.setPosition(cell4.firstPosition() + 6, QTextCursor::KeepAnchor);
  sheet->setTextCursor(c);
  QInputMethodEvent commitEvent;
  commitEvent.setCommitString(QStringLiteral("中"));
  QCoreApplication::sendEvent(sheet, &commitEvent);
  settle();
  QCOMPARE(document->cells()[1][0], QStringLiteral("**中**a"));

  // IME commit with non-zero replacementStart preserves relative offset (R4 Blocker #3).
  QVERIFY(widget.setPreview(makeSnapshot({{QStringLiteral("H")}, {QStringLiteral("abcde")}},
                                         {PreviewTableAlignment::None})));
  settle();
  const auto cell5 = document->table()->cellAt(1, 0);
  c.setPosition(cell5.firstPosition() + 2);
  c.setPosition(cell5.firstPosition() + 4, QTextCursor::KeepAnchor);
  sheet->setTextCursor(c);
  QInputMethodEvent offsetEvent;
  offsetEvent.setCommitString(QStringLiteral("X"), -1, 0);
  QCoreApplication::sendEvent(sheet, &offsetEvent);
  settle();
  QCOMPARE(document->cells()[1][0], QStringLiteral("aXbe"));

  // Vi moveCharacters at cell boundary does not fall back into hidden opening delimiters (R4 #1).
  QVERIFY(widget.setPreview(makeSnapshot({{QStringLiteral("H")}, {QStringLiteral("**bold**")}},
                                         {PreviewTableAlignment::None})));
  settle();
  const auto cell6 = document->table()->cellAt(1, 0);
  c.setPosition(cell6.firstPosition() + 2); // first visible char 'b'
  sheet->setTextCursor(c);
  TablePreviewInputMode adapter(sheet);
  const auto movedBack = adapter.moveCharacters({0, 2}, -1);
  QVERIFY(movedBack.column() == 0 || movedBack.column() == 2);
  const auto movedOversized = adapter.moveCharacters({0, 2}, 99);
  QCOMPARE(movedOversized.column(), 8);

  // Deferred empty-wrapper cleanup survives active preedit + syntax highlighting and
  // runs when composition ends via a rejected separator-only commit (R5 Blocker & Concern).
  widget.setSyntaxStyles(makeSyntaxStyles(Qt::darkBlue), 0);
  QVERIFY(widget.setPreview(makeSnapshot({{QStringLiteral("H")}, {QStringLiteral("**x**a")}},
                                         {PreviewTableAlignment::None})));
  settle();
  const auto cell7 = document->table()->cellAt(1, 0);
  c.setPosition(cell7.firstPosition() + 2);
  c.setPosition(cell7.firstPosition() + 3, QTextCursor::KeepAnchor);
  sheet->setTextCursor(c);
  // Start composition over 'x' (removes 'x' leaving empty "****a" while preedit is active).
  QInputMethodEvent preeditEvent(QStringLiteral("p"), {});
  QCoreApplication::sendEvent(sheet, &preeditEvent);
  settle();
  QCOMPARE(document->cells()[1][0], QStringLiteral("****a"));
  // End composition with a rejected separator-only commit: deferred cleanup must now run.
  QInputMethodEvent endSepEvent;
  endSepEvent.setCommitString(QStringLiteral("\n"));
  QCoreApplication::sendEvent(sheet, &endSepEvent);
  settle();
  QCOMPARE(document->cells()[1][0], QStringLiteral("a"));

  // Synchronous host flushNow() + revokeAuthority() immediately after the separator-only
  // commit (with no intervening settle()) must drain cleanup before serializing (R6 Blocker).
  SheetHarness syncHarness(makeSnapshot({{QStringLiteral("H")}, {QStringLiteral("**x**a")}},
                                        {PreviewTableAlignment::None}));
  syncHarness.widget()->setSyntaxStyles(makeSyntaxStyles(Qt::darkBlue), 0);
  syncHarness.widget()->setConcealRules(rules);
  showOffScreen(*syncHarness.widget(), 500);
  auto syncSheet = syncHarness.sheet();
  QVERIFY(syncSheet);
  syncSheet->setFocus();
  const auto syncCell = syncSheet->tableDocument()->table()->cellAt(1, 0);
  QTextCursor sc(syncSheet->document());
  sc.setPosition(syncCell.firstPosition() + 2);
  sc.setPosition(syncCell.firstPosition() + 3, QTextCursor::KeepAnchor);
  syncSheet->setTextCursor(sc);
  QInputMethodEvent syncPreedit(QStringLiteral("p"), {});
  QCoreApplication::sendEvent(syncSheet, &syncPreedit);
  settle();
  QCOMPARE(syncSheet->tableDocument()->cells()[1][0], QStringLiteral("****a"));
  QInputMethodEvent syncEndSep;
  syncEndSep.setCommitString(QStringLiteral("\n"));
  QCoreApplication::sendEvent(syncSheet, &syncEndSep);
  // No settle() between endSep and flushNow()/revokeAuthority().
  QCOMPARE(syncHarness.widget()->flushNow(), TablePreviewWidget::FlushOutcome::Settled);
  syncHarness.widget()->revokeAuthority();
  QVERIFY(!syncHarness.lastRequest().contains(QStringLiteral("****a")));
  QVERIFY(syncHarness.lastRequest().contains(QStringLiteral("| a |")));
}

void TestTablePreview::testTableInlinePreviewRecoveryAfterTableDestroyed() {
  const QString source = QStringLiteral("![a](a.png)");
  TablePreviewWidget widget(nullptr, nullptr);
  QVERIFY(widget.setPreview(
      makeSnapshot({{QStringLiteral("H")}, {source}}, {PreviewTableAlignment::None})));
  auto sheet = sheetOf(widget);
  QVERIFY(sheet);
  showOffScreen(widget, 500);
  widget.setInlinePreviews(
      PreviewData::ImageLink,
      {inlinePreview(1, 0, source, source, PreviewData::ImageLink, QSize(32, 24), Qt::red)});
  settle();
  QCOMPARE(sheet->tableDocument()->inlinePreviewCount(), 1);

  // Destroy the underlying QTextTable while a preview binding is live: the widget's
  // recovery handler must rebuild cleanly from source with zero UAF and zero stale previews.
  QTextCursor destroyAll(sheet->tableDocument()->document());
  destroyAll.select(QTextCursor::Document);
  destroyAll.removeSelectedText();
  QVERIFY(sheet->tableDocument()->isIntact());
  QCOMPARE(sheet->tableDocument()->inlinePreviewCount(), 0);
  QVERIFY(widget.setPreview(makeSnapshot({{QStringLiteral("H")}, {QStringLiteral("fresh")}},
                                         {PreviewTableAlignment::None})));
  QVERIFY(sheet->tableDocument()->isIntact());
  QCOMPARE(sheet->tableDocument()->inlinePreviewCount(), 0);
}

void TestTablePreview::testTableInlinePreviewStructuralShiftAndSlotReuse() {
  const QString source = QStringLiteral("![a](a.png)");
  TablePreviewWidget widget(nullptr, nullptr);
  QVERIFY(widget.setPreview(
      makeSnapshot({{QStringLiteral("H")}, {source}}, {PreviewTableAlignment::None})));
  auto sheet = sheetOf(widget);
  QVERIFY(sheet);
  showOffScreen(widget, 500);
  auto document = sheet->tableDocument();
  widget.setInlinePreviews(
      PreviewData::ImageLink,
      {inlinePreview(1, 0, source, source, PreviewData::ImageLink, QSize(32, 24), Qt::red)});
  settle();
  QCOMPARE(document->inlinePreviewCount(), 1);

  // Insert a row before row 1, shifting the preview-bearing cell's block number.
  QVERIFY(document->insertRow(1));
  QCOMPARE(document->inlinePreviewCount(), 0);
  // Every block in the document must now have zero stale BlockPreviewData.
  for (QTextBlock b = document->document()->begin(); b.isValid(); b = b.next()) {
    if (const auto data = BlockPreviewData::get(b)) {
      QVERIFY(data->getPreviewData().isEmpty());
    }
  }
  // Reusing slot 0 in row 2 must attach only to row 2, never to shifted row 1.
  widget.setInlinePreviews(
      PreviewData::ImageLink,
      {inlinePreview(2, 0, source, source, PreviewData::ImageLink, QSize(24, 18), Qt::blue)});
  settle();
  QCOMPARE(inlineObjects(*document, 1, 0).size(), 0);
  QCOMPARE(inlineObjects(*document, 2, 0).size(), 1);
}

void TestTablePreview::testTableInlinePreviewAdjacentNonOverlappingGeometry() {
  const QString imgA = QStringLiteral("![a](a.png)");
  const QString imgB = QStringLiteral("![b](b.png)");
  const QString source = imgA + QStringLiteral(" ") + imgB;
  TablePreviewWidget widget(nullptr, nullptr);
  QVERIFY(widget.setPreview(
      makeSnapshot({{QStringLiteral("H")}, {source}}, {PreviewTableAlignment::None})));
  auto sheet = sheetOf(widget);
  QVERIFY(sheet);
  showOffScreen(widget, 600);
  auto document = sheet->tableDocument();
  widget.setInlinePreviews(
      PreviewData::ImageLink,
      {inlinePreview(1, 0, source, imgA, PreviewData::ImageLink, QSize(200, 40), Qt::red),
       inlinePreview(1, 0, source, imgB, PreviewData::ImageLink, QSize(200, 40), Qt::blue)});
  settle();
  const auto block = document->table()->cellAt(1, 0).firstCursorPosition().block();
  const auto data = BlockLayoutData::get(block);
  QCOMPARE(data->m_images.size(), 2);
  QVERIFY2(data->m_images[0].m_rect.right() <= data->m_images[1].m_rect.left() + 0.5,
           qPrintable(QStringLiteral("overlapping preview rects: [%1..%2] vs [%3..%4]")
                          .arg(data->m_images[0].m_rect.left())
                          .arg(data->m_images[0].m_rect.right())
                          .arg(data->m_images[1].m_rect.left())
                          .arg(data->m_images[1].m_rect.right())));

  // Mixed RTL/LTR cell: visual rects must still be positive-width and non-overlapping.
  const QString rtlSource = QStringLiteral("\u05D0 ") + imgA + QStringLiteral(" \u05D1 ") + imgB;
  QVERIFY(widget.setPreview(
      makeSnapshot({{QStringLiteral("H")}, {rtlSource}}, {PreviewTableAlignment::None})));
  widget.setInlinePreviews(
      PreviewData::ImageLink,
      {inlinePreview(1, 0, rtlSource, imgA, PreviewData::ImageLink, QSize(180, 36), Qt::red),
       inlinePreview(1, 0, rtlSource, imgB, PreviewData::ImageLink, QSize(180, 36), Qt::blue)});
  settle();
  const auto rtlBlock = document->table()->cellAt(1, 0).firstCursorPosition().block();
  const auto rtlData = BlockLayoutData::get(rtlBlock);
  QCOMPARE(rtlData->m_images.size(), 2);
  QVERIFY(rtlData->m_images[0].m_rect.width() > 0);
  QVERIFY(rtlData->m_images[1].m_rect.width() > 0);
  const QRectF &leftRect = rtlData->m_images[0].m_rect.left() <= rtlData->m_images[1].m_rect.left()
                               ? rtlData->m_images[0].m_rect
                               : rtlData->m_images[1].m_rect;
  const QRectF &rightRect = rtlData->m_images[0].m_rect.left() <= rtlData->m_images[1].m_rect.left()
                                ? rtlData->m_images[1].m_rect
                                : rtlData->m_images[0].m_rect;
  QVERIFY(leftRect.right() <= rightRect.left() + 0.5);
}

void TestTablePreview::testTableCellConcealmentDifferentialAndCursorWidth() {
  TablePreviewDocument doc;
  MarkdownConcealRules rules;
  rules.set(MarkdownConcealElement::StrongMarkers, MarkdownConcealHideSyntax{false});
  doc.setConcealRules(rules);
  doc.setTable(makeSnapshot({{QStringLiteral("H1"), QStringLiteral("H2")},
                             {QStringLiteral("**one**"), QStringLiteral("**two**")}},
                            {PreviewTableAlignment::None, PreviewTableAlignment::None}));
  TablePreviewSheet sheet;
  sheet.setTableDocument(&doc);
  sheet.resize(500, 200);
  sheet.show();

  // Default cursor width must be positive immediately after binding (never 0).
  QVERIFY(sheet.cursorWidth() > 0);
  QCOMPARE(doc.documentLayout()->cursorWidth(), sheet.cursorWidth());

  // Cursor width changes on the sheet must synchronize to TextDocumentLayout (Concern #7).
  sheet.setCursorWidth(7);
  QCOMPARE(doc.documentLayout()->cursorWidth(), 7);

  // Both cells are concealed initially.
  doc.documentLayout()->setConcealCursorPosition(-1);
  const auto block0 = doc.table()->cellAt(1, 0).firstCursorPosition().block();
  const auto block1 = doc.table()->cellAt(1, 1).firstCursorPosition().block();
  QVERIFY(!BlockLayoutData::get(block0)->m_concealMarkers.isEmpty());
  QVERIFY(!BlockLayoutData::get(block1)->m_concealMarkers.isEmpty());

  // Editing cell (1, 1) keeps cell (1, 0) concealed cleanly.
  QTextCursor c = doc.table()->cellAt(1, 1).lastCursorPosition();
  c.insertText(QStringLiteral(" x"));
  doc.refreshCellSyntaxFormats();
  QVERIFY(!BlockLayoutData::get(block0)->m_concealMarkers.isEmpty());
  QVERIFY(!BlockLayoutData::get(block1)->m_concealMarkers.isEmpty());

  // Removing an earlier conceal group while retaining a later shortened URL must
  // keep concealedSourceAt() marker group ownership valid (Concern #3).
  MarkdownConcealRules urlRules;
  urlRules.set(MarkdownConcealElement::StrongMarkers, MarkdownConcealHideSyntax{false});
  MarkdownConcealShortenDestination shorten;
  shorten.m_threshold = 10;
  shorten.m_keepPrefix = 4;
  shorten.m_keepSuffix = 4;
  urlRules.set(MarkdownConcealElement::LinkUrl, shorten);
  doc.setConcealRules(urlRules);
  const QString longUrl = QStringLiteral("https://example.com/very/long/path/resource");
  doc.setTable(makeSnapshot(
      {{QStringLiteral("H1"), QStringLiteral("H2")},
       {QStringLiteral("**bold**"), QStringLiteral("[lnk](") + longUrl + QLatin1Char(')')}},
      {PreviewTableAlignment::None, PreviewTableAlignment::None}));
  doc.documentLayout()->setConcealCursorPosition(-1);
  // Remove the earlier strong group in cell (1, 0).
  QTextCursor clearBold = doc.table()->cellAt(1, 0).firstCursorPosition();
  clearBold.setPosition(doc.table()->cellAt(1, 0).lastPosition(), QTextCursor::KeepAnchor);
  clearBold.insertText(QStringLiteral("plain"));
  doc.refreshCellSyntaxFormats();
  const auto urlBlock = doc.table()->cellAt(1, 1).firstCursorPosition().block();
  const auto urlData = BlockLayoutData::get(urlBlock);
  QVERIFY(!urlData->m_concealMarkers.isEmpty());
  const QPointF hitPt = urlData->m_concealMarkers.first().m_rect.center() +
                        QPointF(urlData->m_xOffset, urlData->m_offset);
  int srcStart = -1;
  int srcEnd = -1;
  QRectF hitRect;
  QVERIFY(doc.documentLayout()->concealedSourceAt(hitPt, srcStart, srcEnd, hitRect));
  QCOMPARE(doc.sourceText(srcStart, srcEnd), longUrl);
}

void TestTablePreview::testTableCellHtmlBrLineBreaksAndConcealment() {
  TablePreviewDocument doc;
  doc.setTable(makeSnapshot({{QStringLiteral("H1"), QStringLiteral("H2")},
                             {QStringLiteral("first<br>second<br/>third<BR />fourth"),
                              QStringLiteral("`<br>` and \\<br> plain")},
                             {QStringLiteral("a<br><br>b"), QStringLiteral("trail<br>")},
                             {QStringLiteral("<br>"), QStringLiteral("😀<br>next")}},
                            {PreviewTableAlignment::None, PreviewTableAlignment::None}));
  TablePreviewSheet sheet;
  sheet.setTableDocument(&doc);
  sheet.resize(600, 300);
  sheet.show();
  settle();

  // Row 1 col 0: 4 visual lines separated at exact UTF-16 boundaries after each <br>.
  const auto cell10 = doc.table()->cellAt(1, 0);
  const auto block10 = cell10.firstCursorPosition().block();
  const auto *layout10 = block10.layout();
  QCOMPARE(layout10->lineCount(), 4);
  QCOMPARE(layout10->lineAt(0).textStart(), 0);
  QCOMPARE(layout10->lineAt(1).textStart(), 9);  // after "first<br>"
  QCOMPARE(layout10->lineAt(2).textStart(), 20); // after "second<br/>"
  QCOMPARE(layout10->lineAt(3).textStart(), 31); // after "third<BR />"
  QCOMPARE(doc.cells()[1][0], QStringLiteral("first<br>second<br/>third<BR />fourth"));

  // Row 1 col 1: inline code `<br>` and escaped \<br> stay on one line.
  const auto block11 = doc.table()->cellAt(1, 1).firstCursorPosition().block();
  QCOMPARE(block11.layout()->lineCount(), 1);

  // Row 2 col 0: consecutive <br><br> produces 3 visual lines with positive middle-line height.
  const auto block20 = doc.table()->cellAt(2, 0).firstCursorPosition().block();
  QCOMPARE(block20.layout()->lineCount(), 3);
  QCOMPARE(block20.layout()->lineAt(1).textStart(), 5);
  QCOMPARE(block20.layout()->lineAt(2).textStart(), 9);
  QVERIFY(block20.layout()->lineAt(1).height() > 0.0);

  // Row 2 col 1: trailing <br> does not create a spurious extra line.
  const auto block21 = doc.table()->cellAt(2, 1).firstCursorPosition().block();
  QCOMPARE(block21.layout()->lineCount(), 1);

  // Row 3 col 0: standalone <br> is recognized (even though cmark parses it as HTML_BLOCK).
  const auto block30 = doc.table()->cellAt(3, 0).firstCursorPosition().block();
  QCOMPARE(block30.layout()->lineCount(), 1);
  QVERIFY(!BlockLayoutData::get(block30)->m_lineBreaks.isEmpty());

  // Row 3 col 1: surrogate pair emoji before <br> still breaks at exact UTF-16 offset.
  const auto block31 = doc.table()->cellAt(3, 1).firstCursorPosition().block();
  QCOMPARE(block31.layout()->lineCount(), 2);
  QCOMPARE(block31.layout()->lineAt(1).textStart(), 6); // 2 UTF-16 units for emoji + 4 for "<br>"

  // Concealment active: <br> tags are concealed AND line breaks remain at exact boundaries.
  MarkdownConcealRules rules;
  rules.setPreset(MarkdownConcealPreset::Moderate);
  doc.setConcealRules(rules);
  doc.documentLayout()->setConcealCursorPosition(-1);

  QCOMPARE(block10.layout()->lineCount(), 4);
  QCOMPARE(block10.layout()->lineAt(1).textStart(), 9);
  QCOMPARE(block10.layout()->lineAt(2).textStart(), 20);
  QCOMPARE(block10.layout()->lineAt(3).textStart(), 31);
  QCOMPARE(BlockLayoutData::get(block10)->m_concealMarkers.size(), 3);
  // Inline code `<br>` is not concealed as a line break (only its backticks are concealed).
  QCOMPARE(block11.layout()->lineCount(), 1);
  // Consecutive <br><br> keeps a non-zero height blank line when concealed.
  QCOMPARE(block20.layout()->lineCount(), 3);
  QVERIFY(block20.layout()->lineAt(1).height() > 0.0);
  QCOMPARE(BlockLayoutData::get(block20)->m_concealMarkers.size(), 2);
  // Standalone <br> is concealed too and keeps positive line height.
  QCOMPARE(BlockLayoutData::get(block30)->m_concealMarkers.size(), 1);
  QVERIFY(block30.layout()->lineAt(0).height() > 0.0);
  // Emoji + concealed <br> still breaks cleanly.
  QCOMPARE(block31.layout()->lineCount(), 2);
  QCOMPARE(block31.layout()->lineAt(1).textStart(), 6);

  // Caret entering the first <br> in row 1 col 0 reveals only that <br>, keeping the other 2
  // hidden.
  doc.documentLayout()->setConcealCursorPosition(cell10.firstPosition() + 7);
  QCOMPARE(BlockLayoutData::get(block10)->m_concealMarkers.size(), 2);
  QCOMPARE(block10.layout()->lineCount(), 4);

  // Narrow width with a long unbroken word + trailing word before <br>:
  // native WrapAnywhere must still wrap the long word within the cell width,
  // and the forced break must still start "after" on its own line.
  TablePreviewDocument narrowDoc;
  const QString narrowCell = QStringLiteral("supercalifragilisticexpialidocious tail<br>after");
  narrowDoc.setTable(
      makeSnapshot({{QStringLiteral("H")}, {narrowCell}}, {PreviewTableAlignment::None}));
  TablePreviewSheet narrowSheet;
  narrowSheet.setTableDocument(&narrowDoc);
  narrowSheet.resize(120, 300);
  narrowSheet.show();
  settle();

  const auto narrowBlock = narrowDoc.table()->cellAt(1, 0).firstCursorPosition().block();
  const auto *narrowLayout = narrowBlock.layout();
  QVERIFY(narrowLayout->lineCount() >= 3);
  // Last line must start right after "<br>" (offset of "after").
  const int afterOffset = narrowCell.indexOf(QStringLiteral("after"));
  QCOMPARE(narrowLayout->lineAt(narrowLayout->lineCount() - 1).textStart(), afterOffset);
  // Every line must fit within its assigned layout width (WrapAnywhere intact).
  for (int i = 0; i < narrowLayout->lineCount(); ++i) {
    const qreal assignedW = narrowLayout->lineAt(i).width();
    QVERIFY2(narrowLayout->lineAt(i).naturalTextWidth() <= assignedW + 1.0,
             qPrintable(QStringLiteral("Line %1 natural width %2 exceeded assigned width %3")
                            .arg(i)
                            .arg(narrowLayout->lineAt(i).naturalTextWidth())
                            .arg(assignedW)));
  }

  narrowDoc.setConcealRules(rules);
  narrowDoc.documentLayout()->setConcealCursorPosition(-1);
  QCOMPARE(narrowBlock.layout()->lineAt(narrowBlock.layout()->lineCount() - 1).textStart(),
           afterOffset);

  // Width-controlled early-wrap regression: `aa bb<br>cc` concealed in a cell
  // wide enough for `aa bb` but narrower than `aa bbcc` must stay 2 lines, not 3.
  {
    TablePreviewDocument tightDoc;
    tightDoc.setTable(makeSnapshot({{QStringLiteral("H")}, {QStringLiteral("aa bb<br>cc")}},
                                   {PreviewTableAlignment::None}));
    tightDoc.setConcealRules(rules);
    tightDoc.documentLayout()->setConcealCursorPosition(-1);
    const auto tightBlock = tightDoc.table()->cellAt(1, 0).firstCursorPosition().block();
    const QFontMetricsF fm(tightBlock.charFormat().font());
    const qreal wAabb = fm.horizontalAdvance(QStringLiteral("aa bb"));
    const qreal wAabbcc = fm.horizontalAdvance(QStringLiteral("aa bbcc"));
    const qreal targetInner = (wAabb + wAabbcc) * 0.5;
    // Outer document width = inner + 2*padding + 2*border + 2*margin.
    const qreal outerW = targetInner + 2.0 * table::c_cellPadding + 2.0 * table::c_cellBorder +
                         2.0 * table::c_documentMargin + 2.0;
    tightDoc.document()->setTextWidth(outerW);
    QCOMPARE(tightBlock.layout()->lineCount(), 2);
    QCOMPARE(tightBlock.layout()->lineAt(0).textStart(), 0);
    QCOMPARE(tightBlock.layout()->lineAt(1).textStart(), 9); // "cc"
  }

  // Unconcealed narrow-cell suffix regression: short prefix before <br> followed
  // by a long multiword suffix must wrap the suffix identically to a standalone
  // cell containing only the suffix (verifies full-string character attributes).
  {
    const QString suffix = QStringLiteral("alpha beta gamma delta epsilon zeta eta theta");
    TablePreviewDocument withPrefixDoc;
    withPrefixDoc.setTable(
        makeSnapshot({{QStringLiteral("H")}, {QStringLiteral("hi<br>") + suffix}},
                     {PreviewTableAlignment::None}));
    TablePreviewDocument standaloneDoc;
    standaloneDoc.setTable(
        makeSnapshot({{QStringLiteral("H")}, {suffix}}, {PreviewTableAlignment::None}));
    withPrefixDoc.document()->setTextWidth(120.0);
    standaloneDoc.document()->setTextWidth(120.0);
    const auto withPrefixLayout =
        withPrefixDoc.table()->cellAt(1, 0).firstCursorPosition().block().layout();
    const auto standaloneLayout =
        standaloneDoc.table()->cellAt(1, 0).firstCursorPosition().block().layout();
    QVERIFY(standaloneLayout->lineCount() >= 3);
    QCOMPARE(withPrefixLayout->lineCount(), standaloneLayout->lineCount() + 1);
    for (int i = 0; i < standaloneLayout->lineCount(); ++i) {
      QCOMPARE(withPrefixLayout->lineAt(i + 1).textStart() - 6,
               standaloneLayout->lineAt(i).textStart());
      QCOMPARE(withPrefixLayout->lineAt(i + 1).textLength(),
               standaloneLayout->lineAt(i).textLength());
    }
  }

  // Tab immediately before <br> (`a\t<br>c`) with an enlarged tab stop breaks
  // at the exact UTF-16 offset both visible and concealed.
  TablePreviewDocument tabDoc;
  QTextOption tabOpt = tabDoc.document()->defaultTextOption();
  tabOpt.setTabStopDistance(160.0);
  tabDoc.document()->setDefaultTextOption(tabOpt);
  tabDoc.setTable(makeSnapshot(
      {{QStringLiteral("H")}, {QStringLiteral("a\tb<br>c")}, {QStringLiteral("a\t<br>c")}},
      {PreviewTableAlignment::None}));
  TablePreviewSheet tabSheet;
  tabSheet.setTableDocument(&tabDoc);
  tabSheet.resize(400, 200);
  tabSheet.show();
  settle();
  const auto tabBlock1 = tabDoc.table()->cellAt(1, 0).firstCursorPosition().block();
  const auto tabBlock2 = tabDoc.table()->cellAt(2, 0).firstCursorPosition().block();
  QCOMPARE(tabBlock1.layout()->lineCount(), 2);
  QCOMPARE(tabBlock1.layout()->lineAt(1).textStart(), 7); // after "a\tb<br>"
  QCOMPARE(tabBlock2.layout()->lineCount(), 2);
  QCOMPARE(tabBlock2.layout()->lineAt(1).textStart(), 6); // after "a\t<br>"
  tabDoc.setConcealRules(rules);
  tabDoc.documentLayout()->setConcealCursorPosition(-1);
  QCOMPARE(tabBlock1.layout()->lineCount(), 2);
  QCOMPARE(tabBlock1.layout()->lineAt(1).textStart(), 7);
  QCOMPARE(tabBlock2.layout()->lineCount(), 2);
  QCOMPARE(tabBlock2.layout()->lineAt(1).textStart(), 6);

  // Source text is never mutated.
  QCOMPARE(doc.cells()[1][0], QStringLiteral("first<br>second<br/>third<BR />fourth"));
}

void TestTablePreview::testTableCellHtmlBrColumnWidthsAndEdits() {
  // Multi-line cell with <br> should produce a narrower column than the same text on one line.
  const QString longSeg = QStringLiteral("alpha_segment_text");
  TablePreviewDocument multiDoc;
  multiDoc.setTable(
      makeSnapshot({{QStringLiteral("ColA"), QStringLiteral("ColB")},
                    {longSeg + QStringLiteral("<br>") + longSeg + QStringLiteral("<br>") + longSeg,
                     QStringLiteral("wide_companion_column_text")}},
                   {PreviewTableAlignment::None, PreviewTableAlignment::None}));
  TablePreviewSheet multiSheet;
  multiSheet.setTableDocument(&multiDoc);
  multiSheet.resize(500, 200);
  multiSheet.show();

  TablePreviewDocument singleDoc;
  singleDoc.setTable(
      makeSnapshot({{QStringLiteral("ColA"), QStringLiteral("ColB")},
                    {longSeg + QLatin1Char(' ') + longSeg + QLatin1Char(' ') + longSeg,
                     QStringLiteral("wide_companion_column_text")}},
                   {PreviewTableAlignment::None, PreviewTableAlignment::None}));
  TablePreviewSheet singleSheet;
  singleSheet.setTableDocument(&singleDoc);
  singleSheet.resize(500, 200);
  singleSheet.show();
  settle();

  const qreal multiCol0W =
      multiDoc.documentLayout()
          ->blockBoundingRect(multiDoc.table()->cellAt(1, 0).firstCursorPosition().block())
          .width();
  const qreal singleCol0W =
      singleDoc.documentLayout()
          ->blockBoundingRect(singleDoc.table()->cellAt(1, 0).firstCursorPosition().block())
          .width();
  QVERIFY2(multiCol0W < singleCol0W,
           qPrintable(
               QStringLiteral("Expected <br>-broken column (%1) to be narrower than unbroken (%2)")
                   .arg(multiCol0W)
                   .arg(singleCol0W)));

  // Editing: inserting before <br>, removing <br>, and clearing the whole cell must never use stale
  // offsets.
  auto cell = multiDoc.table()->cellAt(1, 0);
  QTextCursor cursor = cell.firstCursorPosition();
  cursor.insertText(QStringLiteral("PREFIX "));
  multiDoc.refreshCellSyntaxFormats();
  const auto block = cell.firstCursorPosition().block();
  // First segment grew and may wrap inside col 0's current width, while the
  // forced break after the first <br> still starts the next line at the shifted offset.
  const int expectedAfterFirstBr = 7 + longSeg.size() + 4;
  bool foundBreakLine = false;
  for (int i = 0; i < block.layout()->lineCount(); ++i) {
    if (block.layout()->lineAt(i).textStart() == expectedAfterFirstBr) {
      foundBreakLine = true;
      break;
    }
  }
  QVERIFY(foundBreakLine);
  // Clear the entire cell.
  cursor = cell.firstCursorPosition();
  cursor.setPosition(cell.lastPosition(), QTextCursor::KeepAnchor);
  cursor.removeSelectedText();
  multiDoc.refreshCellSyntaxFormats();
  QCOMPARE(block.layout()->lineCount(), 1);
  QVERIFY(BlockLayoutData::get(block)->m_lineBreaks.isEmpty());

  // Re-insert <br> incrementally.
  cursor = cell.firstCursorPosition();
  cursor.insertText(QStringLiteral("one<br>two"));
  multiDoc.refreshCellSyntaxFormats();
  QCOMPARE(block.layout()->lineCount(), 2);
  QCOMPARE(block.layout()->lineAt(1).textStart(), 7);
}

void TestTablePreview::testAltEnterInsertsLineBreakTag() {
  TablePreviewWidget widget(nullptr, nullptr);
  QVERIFY(
      widget.setPreview(makeSnapshot({{QStringLiteral("H1"), QStringLiteral("H2")},
                                      {QStringLiteral("firstsecond"), QStringLiteral("tail")}},
                                     {PreviewTableAlignment::None, PreviewTableAlignment::None})));
  auto sheet = sheetOf(widget);
  QVERIFY(sheet);
  showOffScreen(widget, 500);
  auto document = sheet->tableDocument();
  QVERIFY(document);

  // Alt+Return in the middle of a cell inserts `<br>`, keeps 1 block per cell,
  // and breaks the cell into 2 visual lines.
  const int blocksBefore = sheet->document()->blockCount();
  const auto cell10 = document->table()->cellAt(1, 0);
  QTextCursor cursor(sheet->document());
  cursor.setPosition(cell10.firstPosition() + 5); // between "first" and "second"
  sheet->setTextCursor(cursor);
  QTest::keyClick(sheet, Qt::Key_Return, Qt::AltModifier);
  settle();

  QCOMPARE(sheet->document()->blockCount(), blocksBefore);
  QCOMPARE(document->cells()[1][0], QStringLiteral("first<br>second"));
  const auto block10 = document->table()->cellAt(1, 0).firstCursorPosition().block();
  QCOMPARE(block10.layout()->lineCount(), 2);
  QCOMPARE(block10.layout()->lineAt(1).textStart(), 9);

  // Alt+Enter (keypad) in the last cell of the last row inserts `<br>` and does NOT append a row.
  const int rowsBefore = document->rowCount();
  const auto cell11 = document->table()->cellAt(1, 1);
  cursor.setPosition(cell11.firstPosition() + 2); // between "ta" and "il"
  sheet->setTextCursor(cursor);
  QTest::keyClick(sheet, Qt::Key_Enter, Qt::AltModifier | Qt::KeypadModifier);
  settle();
  QCOMPARE(document->rowCount(), rowsBefore);
  QCOMPARE(document->cells()[1][1], QStringLiteral("ta<br>il"));

  // Plain Return in the last cell still appends a row.
  QTest::keyClick(sheet, Qt::Key_Return);
  settle();
  QCOMPARE(document->rowCount(), rowsBefore + 1);

  // Alt+Return with a selection replaces the selection with `<br>`.
  const auto cell00 = document->table()->cellAt(0, 0);
  cursor.setPosition(cell00.firstPosition());
  cursor.setPosition(cell00.lastPosition(), QTextCursor::KeepAnchor);
  sheet->setTextCursor(cursor);
  QTest::keyClick(sheet, Qt::Key_Return, Qt::AltModifier);
  settle();
  QCOMPARE(document->cells()[0][0], QStringLiteral("<br>"));

  // Read-only sheet ignores Alt+Return without mutating.
  widget.setReadOnly(true);
  cursor.setPosition(document->table()->cellAt(1, 0).firstPosition());
  sheet->setTextCursor(cursor);
  QTest::keyClick(sheet, Qt::Key_Return, Qt::AltModifier);
  settle();
  QCOMPARE(document->cells()[1][0], QStringLiteral("first<br>second"));
  widget.setReadOnly(false);

  // Vi Normal mode ignores Alt+Return; Vi Insert mode inserts `<br>`.
  sheet->setDesiredInputMode(InputMode::ViMode);
  sheet->ensureInputMode();
  QVERIFY(!sheet->isTextInsertingMode());
  cursor.setPosition(document->table()->cellAt(1, 0).firstPosition());
  sheet->setTextCursor(cursor);
  QTest::keyClick(sheet, Qt::Key_Return, Qt::AltModifier);
  settle();
  QCOMPARE(document->cells()[1][0], QStringLiteral("first<br>second"));
  QTest::keyClick(sheet, Qt::Key_I);
  QVERIFY(sheet->isTextInsertingMode());
  QTest::keyClick(sheet, Qt::Key_Return, Qt::AltModifier);
  settle();
  QCOMPARE(document->cells()[1][0], QStringLiteral("<br>first<br>second"));
  sheet->setDesiredInputMode(InputMode::NormalMode);

  // Cross-boundary persistent-concealment selection: selecting [2, 12) in
  // "**bold** out" expands over the opening "**" and replaces cleanly with "<br>".
  MarkdownConcealRules rules;
  rules.set(MarkdownConcealElement::StrongMarkers, MarkdownConcealHideSyntax{true});
  widget.setConcealRules(rules);
  QVERIFY(widget.setPreview(makeSnapshot({{QStringLiteral("H")}, {QStringLiteral("**bold** out")}},
                                         {PreviewTableAlignment::None})));
  settle();
  const auto boldCell = document->table()->cellAt(1, 0);
  cursor.setPosition(boldCell.firstPosition() + 2);
  cursor.setPosition(boldCell.firstPosition() + 12, QTextCursor::KeepAnchor);
  sheet->setTextCursor(cursor);
  QTest::keyClick(sheet, Qt::Key_Return, Qt::AltModifier);
  settle();
  QCOMPARE(document->cells()[1][0], QStringLiteral("<br>"));
}

void TestTablePreview::testCopyCutPasteRowsAndColumns() {
  // 1. Single row copy/cut/paste + Markdown serialization + header protection + TSV clipboard.
  {
    QGuiApplication::clipboard()->clear();
    TablePreviewDocument doc;
    doc.setTable(makeTable(
        {
            {QStringLiteral("H1"), QStringLiteral("H2")},
            {QStringLiteral("R1A"), QStringLiteral("R1B")},
            {QStringLiteral("R2A"), QStringLiteral("R2B")},
        },
        {PreviewTableAlignment::Left, PreviewTableAlignment::Right}));

    // Header row (row 0) can be copied, cannot be cut, cannot paste above row 0.
    QVERIFY(doc.canCopyRows(0, 1));
    QVERIFY(!doc.canCutRows(0, 1));
    QVERIFY(doc.copyRows(0, 1));
    QCOMPARE(TablePreviewDocument::clipboardRowCount(), 1);
    QCOMPARE(QGuiApplication::clipboard()->text(), QStringLiteral("H1\tH2"));
    QVERIFY(!doc.canPasteRowsAt(0));
    QVERIFY(doc.canPasteRowsAt(1));
    QVERIFY(doc.pasteRows(3));
    QCOMPARE(doc.rowCount(), 4);
    QCOMPARE(doc.cells()[3], (QVector<QString>{QStringLiteral("H1"), QStringLiteral("H2")}));

    // Cut rows 1..2 and paste above surviving row 1.
    QVERIFY(doc.canCutRows(1, 2));
    QVERIFY(doc.cutRows(1, 2));
    QCOMPARE(doc.rowCount(), 2);
    QCOMPARE(doc.cells()[1], (QVector<QString>{QStringLiteral("H1"), QStringLiteral("H2")}));
    QVERIFY(doc.pasteRows(1));
    QCOMPARE(doc.rowCount(), 4);
    QCOMPARE(doc.cells()[1], (QVector<QString>{QStringLiteral("R1A"), QStringLiteral("R1B")}));
    QCOMPARE(doc.cells()[2], (QVector<QString>{QStringLiteral("R2A"), QStringLiteral("R2B")}));
    QVERIFY(doc.toMarkdown().contains(QStringLiteral("| R1A | R1B |")));
  }

  // 2. Column copy/cut/paste with alignment preservation + dimension mismatch auto-expansion.
  {
    QGuiApplication::clipboard()->clear();
    TablePreviewDocument doc;
    doc.setTable(makeTable(
        {
            {QStringLiteral("A"), QStringLiteral("B"), QStringLiteral("C")},
            {QStringLiteral("1"), QStringLiteral("2"), QStringLiteral("3")},
        },
        {PreviewTableAlignment::Left, PreviewTableAlignment::Center,
         PreviewTableAlignment::Right}));

    QVERIFY(doc.cutColumns(1, 2));
    QCOMPARE(doc.columnCount(), 1);
    QCOMPARE(doc.columnAlignment(0), PreviewTableAlignment::Left);
    QVERIFY(!doc.canCutColumns(0, 1));

    QVERIFY(doc.pasteColumns(0));
    QCOMPARE(doc.columnCount(), 3);
    QCOMPARE(doc.cells()[0],
             (QVector<QString>{QStringLiteral("B"), QStringLiteral("C"), QStringLiteral("A")}));
    QCOMPARE(doc.columnAlignment(0), PreviewTableAlignment::Center);
    QCOMPARE(doc.columnAlignment(1), PreviewTableAlignment::Right);
    QCOMPARE(doc.columnAlignment(2), PreviewTableAlignment::Left);

    // Paste 3-column row into a 1-column table auto-expands columns.
    QVERIFY(doc.copyRows(1, 1));
    TablePreviewDocument narrow;
    narrow.setTable(
        makeTable({{QStringLiteral("H")}, {QStringLiteral("X")}}, {PreviewTableAlignment::None}));
    QVERIFY(narrow.pasteRows(2));
    QCOMPARE(narrow.rowCount(), 3);
    QCOMPARE(narrow.columnCount(), 3);
    QCOMPARE(narrow.cells()[2],
             (QVector<QString>{QStringLiteral("2"), QStringLiteral("3"), QStringLiteral("1")}));
  }

  // 3. Merged cells: copy/cut/paste preserves merges, rejects boundary/seam cuts, flips pipe
  //    table to HTML, refuses container-prefixed Markdown table, and refuses header-straddling
  //    column paste from a headerless table.
  {
    QGuiApplication::clipboard()->clear();
    TablePreviewDocument htmlDoc;
    htmlDoc.setTable(makeTable(
        {
            {QStringLiteral("H0"), QStringLiteral("H1"), QStringLiteral("H2")},
            {QStringLiteral("V12"), QStringLiteral("B11"), QStringLiteral("B12")},
            {QStringLiteral("B20"), QStringLiteral("H21"), QStringLiteral("H22")},
            {QStringLiteral("S0"), QStringLiteral("S1"), QStringLiteral("S2")},
        },
        {PreviewTableAlignment::None, PreviewTableAlignment::None, PreviewTableAlignment::None}));
    QVERIFY(htmlDoc.mergeCells(selectCells(htmlDoc, 1, 0, 2, 0)));
    QVERIFY(htmlDoc.mergeCells(selectCells(htmlDoc, 2, 1, 2, 2)));

    // Row 1 alone crosses V12 rowspan=2 -> copy rejected.
    QVERIFY(!htmlDoc.canCopyRows(1, 1));
    // Rows 1..2 fully contain both merges -> cut succeeds, surviving row 3 intact.
    QVERIFY(htmlDoc.canCutRows(1, 2));
    QVERIFY(htmlDoc.cutRows(1, 2));
    QCOMPARE(htmlDoc.rowCount(), 2);
    QCOMPARE(htmlDoc.cells()[1][0], QStringLiteral("S0"));

    // Paste merged rows into a plain pipe table -> flips syntax to HTML and preserves spans.
    TablePreviewDocument pipeDoc;
    pipeDoc.setTable(makeTable(
        {{QStringLiteral("P0"), QStringLiteral("P1"), QStringLiteral("P2")},
         {QStringLiteral("Q0"), QStringLiteral("Q1"), QStringLiteral("Q2")}},
        {PreviewTableAlignment::None, PreviewTableAlignment::None, PreviewTableAlignment::None}));
    QCOMPARE(pipeDoc.syntax(), PreviewTableSyntax::Markdown);
    QVERIFY(pipeDoc.pasteRows(2));
    QCOMPARE(pipeDoc.rowCount(), 4);
    QCOMPARE(pipeDoc.syntax(), PreviewTableSyntax::Html);
    QCOMPARE(pipeDoc.rowSpanAt(2, 0), 2);
    QCOMPARE(pipeDoc.colSpanAt(3, 1), 2);

    // Container-prefixed Markdown table (!canChangeSpans()) refuses merged row paste.
    TablePreviewDocument quotedDoc;
    const QVector<QVector<QString>> quotedCells{
        {QStringLiteral("Q0"), QStringLiteral("Q1"), QStringLiteral("Q2")},
        {QStringLiteral("R0"), QStringLiteral("R1"), QStringLiteral("R2")}};
    const QVector<QString> quotedPrefixes{QStringLiteral("> "), QStringLiteral("> ")};
    auto quotedPreview = PreviewBuilder::createTable(
        1, 0, 10, QStringLiteral("source"), 3, quotedCells,
        {PreviewTableAlignment::None, PreviewTableAlignment::None, PreviewTableAlignment::None},
        quotedPrefixes, QStringLiteral("> "));
    quotedDoc.setTable(quotedPreview.staticCast<const TablePreview>());
    QVERIFY(!quotedDoc.canPasteRowsAt(2));

    // Headerless-to-headered column paste with rowspan=2 at row 0 is refused (straddles header).
    auto *straddleMime = new QMimeData();
    straddleMime->setData(QStringLiteral("application/x-vtextedit-tablepreview-columns"),
                          QByteArray("{\"version\":1,\"kind\":\"columns\",\"rows\":2,\"cols\":1,"
                                     "\"cells\":[[\"Span\"],[\"\"]],\"spans\":[[[1,2]],[[0,0]]]}"));
    QGuiApplication::clipboard()->setMimeData(straddleMime);
    QVERIFY(!pipeDoc.canPasteColumnsAt(0));
    QVERIFY(!pipeDoc.pasteColumns(0));
    QCOMPARE(pipeDoc.columnCount(), 3);
  }

  // 4. Context menu: multi-row narrow selection hit-testing (inside vs outside), plural labels,
  //    Copy/Cut/Paste actions, read-only enablement, and limit/malformed rejection.
  {
    QGuiApplication::clipboard()->clear();
    QScopedPointer<TablePreviewWidget> holder;
    auto widget = buildEditableSheet(holder);
    QVERIFY(widget);
    auto sheet = sheetOf(*widget);
    auto doc = widget->tableDocument();
    QVERIFY(sheet && doc);
    QVERIFY(doc->insertRow(2));
    doc->table()->cellAt(2, 0).firstCursorPosition().insertText(QStringLiteral("r2c0"));
    doc->table()->cellAt(2, 1).firstCursorPosition().insertText(QStringLiteral("r2c1"));
    doc->table()->cellAt(2, 2).firstCursorPosition().insertText(QStringLiteral("r2c2"));

    // Select narrow multi-row rectangle: rows 1..2, col 0 only.
    sheet->setTextCursor(selectCells(*doc, 1, 0, 2, 0));
    // Right-click in col 1 of row 1 (outside the rectangle despite linear doc pos between ends)
    // must collapse selection onto (1, 1)!
    {
      QScopedPointer<QMenu> outMenu(sheet->createContextMenu(cellRect(sheet, 1, 1).center()));
      QVERIFY(!sheet->textCursor().hasSelection());
      QCOMPARE(actionNamed(outMenu.data(), "CopyRows")->text(), QStringLiteral("Copy Row"));
    }

    // Re-select rows 1..2, col 0 and right-click strictly inside (1, 0): selection survives,
    // plural labels shown, and Copy Rows copies both rows!
    sheet->setTextCursor(selectCells(*doc, 1, 0, 2, 0));
    {
      QScopedPointer<QMenu> inMenu(sheet->createContextMenu(cellRect(sheet, 1, 0).center()));
      QVERIFY(sheet->textCursor().hasComplexSelection());
      QAction *copyRows = actionNamed(inMenu.data(), "CopyRows");
      QAction *cutRows = actionNamed(inMenu.data(), "CutRows");
      QAction *copyCols = actionNamed(inMenu.data(), "CopyColumns");
      QVERIFY(copyRows && copyRows->isEnabled());
      QVERIFY(cutRows && cutRows->isEnabled());
      QVERIFY(copyCols && copyCols->isEnabled());
      QCOMPARE(copyRows->text(), QStringLiteral("Copy Rows"));
      QCOMPARE(cutRows->text(), QStringLiteral("Cut Rows"));
      QCOMPARE(copyCols->text(), QStringLiteral("Copy Column"));
      copyRows->trigger();
    }
    QCOMPARE(TablePreviewDocument::clipboardRowCount(), 2);

    // Read-only: CopyRows stays enabled, CutRows & PasteRowsBelow disabled.
    widget->setReadOnly(true);
    {
      QScopedPointer<QMenu> roMenu(menuForCell(sheet, 2, 0));
      QVERIFY(actionNamed(roMenu.data(), "CopyRows")->isEnabled());
      QVERIFY(!actionNamed(roMenu.data(), "CutRows")->isEnabled());
      QVERIFY(!actionNamed(roMenu.data(), "PasteRowsBelow")->isEnabled());
    }
    widget->setReadOnly(false);

    // Paste 2 rows below row 2 via context menu.
    {
      QScopedPointer<QMenu> pasteMenu(menuForCell(sheet, 2, 0));
      QAction *pasteBelow = actionNamed(pasteMenu.data(), "PasteRowsBelow");
      QVERIFY(pasteBelow && pasteBelow->isEnabled());
      QCOMPARE(pasteBelow->text(), QStringLiteral("Paste Rows Below"));
      pasteBelow->trigger();
    }
    QCOMPARE(doc->rowCount(), 5);

    // Malformed / line-separator / >300-cell payloads rejected.
    auto *badJson = new QMimeData();
    badJson->setData(QStringLiteral("application/x-vtextedit-tablepreview-rows"),
                     QByteArray("{\"version\":1,\"kind\":\"rows\",\"rows\":1,\"cols\":1,"
                                "\"cells\":[[\"a\\nb\"]],\"spans\":[[[1,1]]]}"));
    QGuiApplication::clipboard()->setMimeData(badJson);
    QVERIFY(!doc->canPasteRowsAt(1));

    auto *tooBig = new QMimeData();
    tooBig->setData(QStringLiteral("application/x-vtextedit-tablepreview-rows"),
                    QByteArray("{\"version\":1,\"kind\":\"rows\",\"rows\":100,\"cols\":4,"
                               "\"cells\":[],\"spans\":[]}"));
    QGuiApplication::clipboard()->setMimeData(tooBig);
    QVERIFY(!doc->canPasteRowsAt(1));
  }

  // 5. Paste inside surviving multi-row selection targets clicked cell (not caret endpoint),
  //    and HTML-backed Markdown cell tags (class="hi") survive cut/paste.
  {
    QGuiApplication::clipboard()->clear();
    QScopedPointer<TablePreviewWidget> holder;
    auto widget = buildEditableSheet(holder);
    QVERIFY(widget);
    auto sheet = sheetOf(*widget);
    auto doc = widget->tableDocument();
    QVERIFY(sheet && doc);
    QVERIFY(doc->insertRow(2));
    doc->table()->cellAt(2, 0).firstCursorPosition().insertText(QStringLiteral("r2c0"));
    doc->table()->cellAt(2, 1).firstCursorPosition().insertText(QStringLiteral("r2c1"));
    doc->table()->cellAt(2, 2).firstCursorPosition().insertText(QStringLiteral("r2c2"));

    // Copy row 2 (single row "r2c0").
    const QString origRow1 = doc->cells()[1][0];
    QVERIFY(doc->copyRows(2, 1));
    // Select rows 1..2 with anchor in row 1 and caret in row 2; right-click row 1 and PasteRowAbove
    // -> must insert above clicked row 1 (not caret row 2!).
    sheet->setTextCursor(selectCells(*doc, 1, 0, 2, 0));
    {
      QScopedPointer<QMenu> menu(sheet->createContextMenu(cellRect(sheet, 1, 0).center()));
      QAction *pasteAbove = actionNamed(menu.data(), "PasteRowsAbove");
      QVERIFY(pasteAbove && pasteAbove->isEnabled());
      pasteAbove->trigger();
    }
    QCOMPARE(doc->rowCount(), 4);
    QCOMPARE(doc->cells()[1][0], QStringLiteral("r2c0"));
    QCOMPARE(doc->cells()[2][0], origRow1);

    // HTML-backed Markdown table preserves cell attributes (e.g. class="hi") across cut/paste.
    TablePreviewDocument htmlTagDoc;
    const QVector<QVector<QString>> htmlCells{{QStringLiteral("H1"), QStringLiteral("H2")},
                                              {QStringLiteral("A1"), QStringLiteral("B1")},
                                              {QStringLiteral("A2"), QStringLiteral("B2")}};
    const QVector<QVector<QPoint>> htmlSpans(3, QVector<QPoint>(2, QPoint(1, 1)));
    const QVector<QVector<QString>> htmlCellTags{
        {QStringLiteral("<th>"), QStringLiteral("<th>")},
        {QStringLiteral("<td class=\"hi\">"), QStringLiteral("<td>")},
        {QStringLiteral("<td>"), QStringLiteral("<td>")}};
    htmlTagDoc.setTable(makeHtmlSnapshot(htmlCells, htmlSpans, true, false, htmlCellTags));
    QVERIFY(htmlTagDoc.cutRows(1, 1));
    QVERIFY(htmlTagDoc.pasteRows(2));
    const QString serialized = htmlTagDoc.toMarkdown();
    QVERIFY2(serialized.contains(QStringLiteral("<td class=\"hi\">A1</td>")),
             qPrintable(serialized));

    // 6. HTML row tag (<tr class="r1">) survives cut/paste, malformed cellTag injection is
    //    discarded, and HTML-backed cut that would fail rescan leaves document & clipboard intact.
    {
      TableSnapshotData rowTagData;
      rowTagData.m_syntax = PreviewTableSyntax::Html;
      rowTagData.m_markdownBacked = false;
      rowTagData.m_hasHeaderRow = true;
      rowTagData.m_columnCount = 2;
      rowTagData.m_cells = htmlCells;
      rowTagData.m_alignments = {PreviewTableAlignment::None, PreviewTableAlignment::None};
      rowTagData.m_rowPrefixes = {QString(), QString(), QString()};
      rowTagData.m_gridRowCount = 3;
      rowTagData.m_gridColumnCount = 2;
      rowTagData.m_openTag = QStringLiteral("<table>");
      rowTagData.m_rowTags = {QStringLiteral("<tr>"), QStringLiteral("<tr class=\"r1\">"),
                              QStringLiteral("<tr>")};
      rowTagData.m_cellTags = htmlCellTags;
      for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 2; ++c) {
          rowTagData.m_slots.append({r, c, 1, 1});
        }
      }
      TablePreviewDocument rowTagDoc;
      rowTagDoc.setTable(PreviewBuilder::createTable(1, 0, 10, QStringLiteral("source"), rowTagData)
                             .staticCast<const TablePreview>());
      QVERIFY(rowTagDoc.cutRows(1, 1));
      QVERIFY(rowTagDoc.pasteRows(2));
      const QString rtOut = rowTagDoc.toMarkdown();
      QVERIFY2(rtOut.contains(QStringLiteral("<tr class=\"r1\">")), qPrintable(rtOut));

      // Span-triggered Markdown pipe -> HTML conversion also preserves authored row & cell tags.
      auto *mergedAttrMime = new QMimeData();
      mergedAttrMime->setData(
          QStringLiteral("application/x-vtextedit-tablepreview-rows"),
          QByteArray("{\"version\":1,\"kind\":\"rows\",\"sourceKind\":\"markdown-html\","
                     "\"rows\":1,\"cols\":2,\"headerRows\":0,"
                     "\"cells\":[[\"Merged\",\"\"]],\"spans\":[[[2,1],[0,0]]],"
                     "\"rowTags\":[\"<tr class=\\\"m\\\">\"],"
                     "\"cellTags\":[[\"<td class=\\\"m\\\">\",\"\"]]}"));
      QGuiApplication::clipboard()->setMimeData(mergedAttrMime);
      TablePreviewDocument plainPipe;
      plainPipe.setTable(makeTable({{QStringLiteral("P0"), QStringLiteral("P1")},
                                    {QStringLiteral("Q0"), QStringLiteral("Q1")}},
                                   {PreviewTableAlignment::None, PreviewTableAlignment::None}));
      QVERIFY(plainPipe.pasteRows(2));
      QCOMPARE(plainPipe.syntax(), PreviewTableSyntax::Html);
      const QString convOut = plainPipe.toMarkdown();
      QVERIFY2(convOut.contains(QStringLiteral("<tr class=\"m\">")), qPrintable(convOut));
      QVERIFY2(convOut.contains(QStringLiteral("colspan=\"2\"")), qPrintable(convOut));
      QVERIFY2(convOut.contains(QStringLiteral("<td class=\"m\"")), qPrintable(convOut));

      // Spoofed cellTag with trailing injected text is discarded (clean <td> emitted instead).
      auto *badTagMime = new QMimeData();
      badTagMime->setData(
          QStringLiteral("application/x-vtextedit-tablepreview-rows"),
          QByteArray("{\"version\":1,\"kind\":\"rows\",\"sourceKind\":\"markdown-html\","
                     "\"rows\":1,\"cols\":2,\"headerRows\":0,"
                     "\"cells\":[[\"X\",\"Y\"]],\"spans\":[[[1,1],[1,1]]],"
                     "\"cellTags\":[[\"<td>INJECTED\",\"<td>\"]]}"));
      QGuiApplication::clipboard()->setMimeData(badTagMime);
      QVERIFY(rowTagDoc.pasteRows(3));
      const QString cleanOut = rowTagDoc.toMarkdown();
      QVERIFY2(!cleanOut.contains(QStringLiteral("INJECTED")), qPrintable(cleanOut));
      QVERIFY2(cleanOut.contains(QStringLiteral("<td>X</td>")), qPrintable(cleanOut));

      // HTML-only table where cutting col 1 removes the malformed comment and would flip backing
      // classification -> cutColumns refuses atomically without touching document or clipboard.
      const QVector<QVector<QString>> backingCells{
          {QStringLiteral("<!--vte-md:ok-->"), QStringLiteral("<!--vte-md:bad\\-->")},
          {QStringLiteral("1"), QStringLiteral("2")}};
      const QVector<QVector<QPoint>> backingSpans(2, QVector<QPoint>(2, QPoint(1, 1)));
      TablePreviewDocument backingDoc;
      backingDoc.setTable(makeHtmlSnapshot(backingCells, backingSpans, true, false));
      QGuiApplication::clipboard()->setText(QStringLiteral("sentinel-clip"));
      QVERIFY(!backingDoc.cutColumns(1, 1));
      QCOMPARE(backingDoc.columnCount(), 2);
      QCOMPARE(QGuiApplication::clipboard()->text(), QStringLiteral("sentinel-clip"));
    }
  }
}

QTEST_MAIN(tests::TestTablePreview)

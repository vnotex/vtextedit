#include "test_interactivepreview.h"

#include <algorithm>
#include <limits>

#include <QAbstractTextDocumentLayout>
#include <QAction>
#include <QApplication>
#include <QBuffer>
#include <QClipboard>
#include <QContextMenuEvent>
#include <QDebug>
#include <QEventLoop>
#include <QFocusEvent>
#include <QImage>
#include <QKeySequence>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMimeData>
#include <QPointer>
#include <QScopeGuard>
#include <QScrollBar>
#include <QSignalSpy>
#include <QSizePolicy>
#include <QStyleHints>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextEdit>
#include <QTextFrame>
#include <QTextImageFormat>
#include <QTextTable>
#include <QTextTableCell>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

#include <inputmode/abstractinputmode.h>
// Only the inline busy-state observer is used; no private layout symbol is linked.
#include <markdowneditor/textdocumentlayout.h>
#include <texteditor/inputmodestatuswidget.h>
#include <vtextedit/htmltablescanner.h>
#include <vtextedit/markdowneditorconfig.h>
#include <vtextedit/markdownhighlighter.h>
#include <vtextedit/previewmgr.h>
#include <vtextedit/texteditorconfig.h>
#include <vtextedit/theme.h>
#include <vtextedit/vmarkdowneditor.h>
#include <vtextedit/vtextedit.h>

using namespace tests;
using namespace vte;

// ---------------------------------------------------------------------------
// Test doubles
// ---------------------------------------------------------------------------

RecordingPreviewWidget::RecordingPreviewWidget(PreviewWidgetContext *p_context, QWidget *p_parent,
                                               const QVector<PreviewElementType> &p_types,
                                               const QSize &p_hint)
    : PreviewWidget(p_context, p_parent), m_types(p_types), m_hint(p_hint) {
  if (p_context) {
    connect(p_context, &PreviewWidgetContext::replacementFinished, this,
            &RecordingPreviewWidget::handleReplacementFinished);
    connect(p_context, &PreviewWidgetContext::geometryContextChanged, this,
            &RecordingPreviewWidget::handleGeometryContextChanged);
  }
}

QVector<PreviewElementType> RecordingPreviewWidget::supportedTypes() const { return m_types; }

bool RecordingPreviewWidget::setPreview(const QSharedPointer<const vte::Preview> &p_preview) {
  if (m_refuseNextSetPreview) {
    m_refuseNextSetPreview = false;
    return false;
  }

  if (!p_preview || !m_types.contains(p_preview->type())) {
    return false;
  }

  m_preview = p_preview;
  ++m_setPreviewCount;

  if (m_selfDestructOnUpdate && m_setPreviewCount > 1) {
    // The host must survive a widget destroying itself from inside its own
    // callback and still return a coherent result.
    delete this;
    return true;
  }

  if (m_spinOnNextSetPreview) {
    // A renderer opening a modal dialog runs a real nested event loop here,
    // which keeps delivering the host's own queued timers while this callback
    // is still on the stack.
    m_spinOnNextSetPreview = false;
    ++m_spinCount;
    if (m_deliveryCounterSource) {
      m_deliveriesBeforeSpin =
          m_deliveryCounterSource->property("vte_preview_reconcile_deliveries").toInt();
    }

    if (m_foldCounterSource) {
      m_foldRefreshesBeforeSpin =
          m_foldCounterSource->property("vte_preview_fold_refreshes").toInt();
    }

    QEventLoop loop;
    QTimer::singleShot(30, this, [this]() {
      if (m_duringSpin) {
        m_duringSpin();
      }
    });
    // Bounded, so a failing assertion cannot hang the suite.
    QTimer::singleShot(60, &loop, [&loop]() { loop.quit(); });
    loop.exec();

    if (m_deliveryCounterSource) {
      m_deliveriesAfterSpin =
          m_deliveryCounterSource->property("vte_preview_reconcile_deliveries").toInt();
    }
  }

  return true;
}

void RecordingPreviewWidget::handleTypeAction(TypeAction p_action, const QVariant &p_data) {
  m_lastTypeAction = p_action;
  m_lastTypeActionData = p_data;
  ++m_typeActionCount;
}

QSize RecordingPreviewWidget::sizeHint() const {
  ++m_sizeHintCount;
  return m_hint;
}

qreal RecordingPreviewWidget::preferredWidthFraction() const { return m_widthFraction; }

bool RecordingPreviewWidget::hasHeightForWidth() const { return m_wrapping; }

int RecordingPreviewWidget::heightForWidth(int p_width) const {
  if (!m_wrapping || p_width <= 0) {
    return m_hint.height();
  }

  // A fixed area: the narrower the widget, the taller it has to be.
  const int area = m_hint.width() * m_hint.height();
  return qMax(1, area / p_width);
}

void RecordingPreviewWidget::handleReplacementFinished(const PreviewReplacementResult &p_result) {
  m_lastResult = p_result;
  m_results.append(p_result.status());
  ++m_resultCount;

  if (m_spinOnNextReplacementFinished) {
    m_spinOnNextReplacementFinished = false;
    if (m_duringReplacementSpin) {
      m_duringReplacementSpin();
    }
  }
}

void RecordingPreviewWidget::clearSelection() {
  ++m_clearSelectionCount;

  if (m_requestOnClearSelection.isEmpty()) {
    return;
  }

  // Application code reached from inside the host's focus handling. The
  // request must not touch the document from here.
  const QString markdown = m_requestOnClearSelection;
  m_requestOnClearSelection.clear();
  if (auto context = previewContext()) {
    context->requestSourceReplacement(markdown);
  }

  if (m_documentSource) {
    m_documentDuringClearSelection = m_documentSource();
  }
}

void RecordingPreviewWidget::handleGeometryContextChanged() {
  ++m_geometryContextCount;

  if (m_requestOnGeometryContext.isEmpty()) {
    return;
  }

  // Application code reached from inside the host's geometry application. The
  // request must not touch the document from here.
  const QString markdown = m_requestOnGeometryContext;
  m_requestOnGeometryContext.clear();
  if (auto context = previewContext()) {
    context->requestSourceReplacement(markdown);
  }
}

namespace {
class HandlerlessPreviewWidget : public PreviewWidget {
public:
  HandlerlessPreviewWidget(PreviewWidgetContext *p_context, QWidget *p_parent,
                           const QVector<PreviewElementType> &p_types, const QSize &p_hint)
      : PreviewWidget(p_context, p_parent), m_types(p_types), m_hint(p_hint) {}

  QVector<PreviewElementType> supportedTypes() const Q_DECL_OVERRIDE { return m_types; }

  bool setPreview(const QSharedPointer<const Preview> &p_preview) Q_DECL_OVERRIDE {
    return p_preview && m_types.contains(p_preview->type());
  }

  QSize sizeHint() const Q_DECL_OVERRIDE { return m_hint; }

private:
  QVector<PreviewElementType> m_types;
  QSize m_hint;
};
} // namespace

RecordingPreviewFactory::RecordingPreviewFactory(const QVector<PreviewElementType> &p_types,
                                                 QObject *p_parent)
    : PreviewWidgetFactory(p_parent), m_types(p_types) {}

QVector<PreviewElementType> RecordingPreviewFactory::supportedTypes() const {
  auto self = const_cast<RecordingPreviewFactory *>(this);
  ++self->m_supportedTypesCount;
  if (m_unregisterSelfIn) {
    auto editor = m_unregisterSelfIn;
    self->m_unregisterSelfIn = nullptr;
    editor->unregisterPreviewWidgetFactory(self);
  }

  if (m_registerReentrantlyInSupportedTypes) {
    auto editor = m_registerReentrantlyInSupportedTypes;
    self->m_registerReentrantlyInSupportedTypes = nullptr;
    auto nested = new RecordingPreviewFactory(m_types);
    self->m_reentrantRegistrationAccepted = editor->registerPreviewWidgetFactory(nested, 20);
    if (!self->m_reentrantRegistrationAccepted) {
      delete nested;
    }
  }

  return m_types;
}

PreviewWidget *RecordingPreviewFactory::createWidget(PreviewWidgetContext *p_context,
                                                     const QSharedPointer<const Preview> &p_preview,
                                                     QWidget *p_parent) {
  Q_UNUSED(p_preview);
  ++m_createCount;
  if (m_createCountSink) {
    ++(*m_createCountSink);
  }

  if (m_registerReentrantlyIn) {
    auto editor = m_registerReentrantlyIn;
    m_registerReentrantlyIn = nullptr;
    auto nested = new RecordingPreviewFactory(m_types);
    m_reentrantRegistrationAccepted = editor->registerPreviewWidgetFactory(nested, 20);
    if (!m_reentrantRegistrationAccepted) {
      delete nested;
    }
  }

  if (m_decline) {
    return nullptr;
  }

  if (m_handlerless) {
    return new HandlerlessPreviewWidget(p_context, p_parent, m_types, m_hint);
  }

  auto types = m_refuseSetPreview ? QVector<PreviewElementType>() : m_types;
  auto widget = new RecordingPreviewWidget(p_context, p_parent, types, m_hint);
  widget->m_wrapping = m_wrapping;
  widget->m_widthFraction = m_widthFraction;
  if (m_wrapping) {
    QSizePolicy policy = widget->sizePolicy();
    policy.setHeightForWidth(true);
    widget->setSizePolicy(policy);
  }
  m_widgets.append(widget);
  return widget;
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

namespace {
const char *c_table = "| h1 | h2 |\n| --- | --- |\n| a | b |\n";

QSharedPointer<MarkdownEditorConfig> makeConfig() {
  auto textConfig = QSharedPointer<TextEditorConfig>::create();
  auto config = QSharedPointer<MarkdownEditorConfig>::create(textConfig);
  // The table sheet can rewrite the document, so it is opt-in.
  config->m_inplacePreviewSources |= MarkdownEditorConfig::Table;
  return config;
}

// Drive one full parse generation and let the host settle.
void settle(VMarkdownEditor &p_editor) {
  auto highlighter = p_editor.getHighlighter();
  QSignalSpy completed(highlighter, &MarkdownHighlighter::highlightCompleted);
  highlighter->updateHighlight();
  QTRY_VERIFY(completed.count() > 0);
  QTest::qWait(30);
  QCoreApplication::processEvents();
}

void setTextAndSettle(VMarkdownEditor &p_editor, const QString &p_text) {
  // Shown, deliberately.
  //
  // Interactive previews are realized on VIEWPORT DEMAND: a hidden editor - a
  // background tab, or one never shown - keeps its elements bound (they own
  // their bands and still fold their source) but builds no widgets, because
  // building hundreds of sheets nobody can see is the whole cost this design
  // exists to avoid. Every test below that inspects a live preview widget
  // therefore needs an editor with a real viewport.
  //
  // Guarded rather than unconditional so a test which sized and exposed the
  // editor itself keeps the geometry it chose.
  if (!p_editor.isVisible()) {
    p_editor.resize(600, 400);
    p_editor.show();
    QTest::qWaitForWindowExposed(&p_editor);
  }

  p_editor.setText(p_text);
  settle(p_editor);
}

QList<PreviewWidget *> previewWidgets(VMarkdownEditor &p_editor) {
  return p_editor.getTextEdit()->viewport()->findChildren<PreviewWidget *>(
      QString(), Qt::FindDirectChildrenOnly);
}

PreviewWidget *singlePreviewWidget(VMarkdownEditor &p_editor) {
  const auto widgets = previewWidgets(p_editor);
  return widgets.size() == 1 ? widgets.first() : nullptr;
}

// The host is an internal QObject child, reachable only by its object name.
QObject *previewHost(VMarkdownEditor &p_editor) {
  return p_editor.findChild<QObject *>(QStringLiteral("vte_interactive_preview_host"));
}

int reconcileDeliveries(VMarkdownEditor &p_editor) {
  auto host = previewHost(p_editor);
  return host ? host->property("vte_preview_reconcile_deliveries").toInt() : -1;
}

// ---------------------------------------------------------------------------
// The built-in table sheet, reached through the public widget API only
// ---------------------------------------------------------------------------

// The sheet is a QTextEdit hosting one QTextTable. This target deliberately
// cannot reach the internal header, so everything below is expressed through
// Qt's own rich text API.

// TablePreviewWidget::c_commitDebounceMs: the idle window after the last
// keystroke before a sheet writes itself back.
const int c_commitDebounceMs = 3000;

QTextEdit *sheetView(PreviewWidget *p_widget) {
  return p_widget ? p_widget->findChild<QTextEdit *>() : nullptr;
}

QTextTable *sheetTable(QTextEdit *p_sheet) {
  if (!p_sheet || !p_sheet->document() || !p_sheet->document()->rootFrame()) {
    return nullptr;
  }

  for (auto frame : p_sheet->document()->rootFrame()->childFrames()) {
    if (auto table = qobject_cast<QTextTable *>(frame)) {
      return table;
    }
  }

  return nullptr;
}

// The raw Markdown one cell holds.
QString sheetCell(QTextEdit *p_sheet, int p_row, int p_column) {
  QTextTable *table = sheetTable(p_sheet);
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

// The laid out content width of every column, taken from the block each header
// cell holds. Qt's table layout owns the widths now, so this is the only place
// they exist.
QVector<qreal> columnWidths(QTextEdit *p_sheet) {
  QVector<qreal> widths;
  QTextTable *table = sheetTable(p_sheet);
  if (!table) {
    return widths;
  }

  auto layout = p_sheet->document()->documentLayout();
  for (int c = 0; c < table->columns(); ++c) {
    const QTextBlock block = table->cellAt(0, c).firstCursorPosition().block();
    widths.append(layout->blockBoundingRect(block).width());
  }

  return widths;
}

// The height of every row, i.e. of its tallest cell.
QVector<qreal> rowHeights(QTextEdit *p_sheet) {
  QVector<qreal> heights;
  QTextTable *table = sheetTable(p_sheet);
  if (!table) {
    return heights;
  }

  auto layout = p_sheet->document()->documentLayout();
  for (int r = 0; r < table->rows(); ++r) {
    qreal height = 0;
    for (int c = 0; c < table->columns(); ++c) {
      const QTextBlock block = table->cellAt(r, c).firstCursorPosition().block();
      height = qMax(height, layout->blockBoundingRect(block).height());
    }

    heights.append(height);
  }

  return heights;
}

qreal totalRowHeight(QTextEdit *p_sheet) {
  qreal total = 0;
  for (qreal height : rowHeights(p_sheet)) {
    total += height;
  }

  return total;
}

// The width the whole table was laid out at.
qreal tableWidth(QTextEdit *p_sheet) {
  QTextTable *table = sheetTable(p_sheet);
  return table ? p_sheet->document()->documentLayout()->frameBoundingRect(table).width() : 0;
}

// The rectangle a cell occupies in viewport coordinates.
QRect sheetCellRect(QTextEdit *p_sheet, int p_row, int p_column) {
  QTextTable *table = sheetTable(p_sheet);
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

// Right-click one cell and trigger a table action by object name.
//
// The sheet shows its menu with exec(), which spins its own event loop, so the
// action is triggered from a timer running inside it. Object names are the
// only handle this target has: it deliberately cannot include the sheet's
// header, and the labels are translated.
bool triggerTableAction(QTextEdit *p_sheet, int p_row, int p_column, const char *p_name,
                        int p_delayBeforeTriggerMs = 0) {
  const QRect rect = sheetCellRect(p_sheet, p_row, p_column);
  if (!rect.isValid()) {
    return false;
  }

  bool triggered = false;
  int attempts = 0;
  bool waitingDelay = false;
  QTimer timer;
  timer.setInterval(5);
  QObject::connect(&timer, &QTimer::timeout, [&]() {
    auto popup = qobject_cast<QMenu *>(QApplication::activePopupWidget());
    if (!popup) {
      if (++attempts > 400) {
        timer.stop();
      }

      return;
    }

    timer.stop();
    auto fire = [popup, p_name, &triggered]() {
      if (p_name) {
        if (QAction *action = popup->findChild<QAction *>(QString::fromLatin1(p_name))) {
          triggered = action->isEnabled();
          if (triggered) {
            action->trigger();
          }
        }
      }
      popup->close();
    };

    if (p_delayBeforeTriggerMs > 0 && !waitingDelay) {
      waitingDelay = true;
      QTimer::singleShot(p_delayBeforeTriggerMs, popup, fire);
    } else {
      fire();
    }
  });
  timer.start();

  const QPoint pos = rect.center();
  QContextMenuEvent event(QContextMenuEvent::Mouse, pos, p_sheet->viewport()->mapToGlobal(pos));
  // To the viewport, which is where a real right click lands.
  QCoreApplication::sendEvent(p_sheet->viewport(), &event);
  timer.stop();
  QCoreApplication::processEvents();
  return triggered;
}

void putCaretIn(QTextEdit *p_sheet, int p_row, int p_column) {
  QTextTable *table = sheetTable(p_sheet);
  if (!table) {
    return;
  }

  p_sheet->setTextCursor(table->cellAt(p_row, p_column).lastCursorPosition());
}

void selectCellContents(QTextEdit *p_sheet, int p_row, int p_column) {
  QTextTable *table = sheetTable(p_sheet);
  if (!table) {
    return;
  }

  const QTextTableCell cell = table->cellAt(p_row, p_column);
  if (!cell.isValid()) {
    return;
  }

  QTextCursor cursor = cell.firstCursorPosition();
  cursor.setPosition(cell.lastCursorPosition().position(), QTextCursor::KeepAnchor);
  p_sheet->setTextCursor(cursor);
}

// Replace a cell's whole contents the way selecting it and typing does.
void editCell(QTextEdit *p_sheet, int p_row, int p_column, const QString &p_text) {
  QTextTable *table = sheetTable(p_sheet);
  if (!table) {
    return;
  }

  const QTextTableCell cell = table->cellAt(p_row, p_column);
  QTextCursor cursor = cell.firstCursorPosition();
  cursor.setPosition(cell.lastCursorPosition().position(), QTextCursor::KeepAnchor);
  p_sheet->setTextCursor(cursor);
  cursor.insertText(p_text);
}

// Write the pending edit back now. The sheet debounces on a 3000 ms idle timer,
// and losing the focus is one of the triggers which flushes it immediately.
void flushSheet(QTextEdit *p_sheet) {
  QFocusEvent out(QEvent::FocusOut);
  QCoreApplication::sendEvent(p_sheet, &out);
  QCoreApplication::processEvents();
}

// Collects the warnings Qt emits while it is installed, so a test can assert
// that a particular diagnostic was *not* produced.
class WarningRecorder {
public:
  WarningRecorder() {
    Q_ASSERT(!s_active);
    s_active = this;
    m_previous = qInstallMessageHandler(&WarningRecorder::handle);
  }

  ~WarningRecorder() {
    qInstallMessageHandler(m_previous);
    s_active = nullptr;
  }

  bool contains(const QString &p_needle) const {
    for (const auto &message : m_messages) {
      if (message.contains(p_needle)) {
        return true;
      }
    }

    return false;
  }

  QStringList m_messages;

private:
  static void handle(QtMsgType p_type, const QMessageLogContext &p_context,
                     const QString &p_message) {
    if (s_active) {
      s_active->m_messages.append(p_message);
      if (s_active->m_previous) {
        s_active->m_previous(p_type, p_context, p_message);
      }
    }
  }

  QtMessageHandler m_previous = nullptr;

  static WarningRecorder *s_active;
};

WarningRecorder *WarningRecorder::s_active = nullptr;

// Copy records and resources in the signal stack, before a later generation can
// replace either. The document scan is the test oracle for a COMPLETE block set.
struct PublishedPreviewRecord {
  int m_blockNumber = -1;
  QString m_sourceText;
  PreviewImageData m_data;
  TimeStamp m_timeStamp = 0;
  QPixmap m_image;
};

struct PreviewPublication {
  PreviewData::Source m_source = PreviewData::ImageLink;
  QVector<int> m_blocks;
  QVector<PublishedPreviewRecord> m_records;
};

void capturePreviewPublication(VMarkdownEditor &p_editor, PreviewData::Source p_source,
                               const QVector<QTextBlock> &p_blocks,
                               QVector<PreviewPublication> &p_publications) {
  PreviewPublication publication;
  publication.m_source = p_source;
  for (const auto &block : p_blocks) {
    QVERIFY(block.isValid());
    QVERIFY(!publication.m_blocks.contains(block.blockNumber()));
    publication.m_blocks.append(block.blockNumber());
    bool found = false;
    for (const auto data : BlockPreviewData::get(block)->getPreviewData()) {
      if (data->source() != p_source) {
        continue;
      }
      found = true;
      const auto imageData = data->getImageData();
      QVERIFY(imageData);
      QVERIFY(imageData->m_startPos >= 0);
      QVERIFY(imageData->m_endPos > imageData->m_startPos);
      QVERIFY(imageData->m_endPos <= block.text().size());
      const auto image = p_editor.findImageFromDocumentResourceMgr(imageData->m_imageName);
      QVERIFY(image);
      QVERIFY(!image->isNull());
      PublishedPreviewRecord record;
      record.m_blockNumber = block.blockNumber();
      record.m_sourceText =
          block.text().mid(imageData->m_startPos, imageData->m_endPos - imageData->m_startPos);
      record.m_data = *imageData;
      record.m_timeStamp = data->timeStamp();
      record.m_image = *image;
      publication.m_records.append(record);
    }
    QVERIFY(found);
  }
  std::sort(publication.m_blocks.begin(), publication.m_blocks.end());
  std::sort(publication.m_records.begin(), publication.m_records.end(),
            [](const PublishedPreviewRecord &p_left, const PublishedPreviewRecord &p_right) {
              return p_left.m_blockNumber == p_right.m_blockNumber
                         ? p_left.m_data.m_startPos < p_right.m_data.m_startPos
                         : p_left.m_blockNumber < p_right.m_blockNumber;
            });
  QVector<int> expectedBlocks;
  for (auto block = p_editor.document()->begin(); block.isValid(); block = block.next()) {
    for (const auto data : BlockPreviewData::get(block)->getPreviewData()) {
      if (data->source() == p_source) {
        expectedBlocks.append(block.blockNumber());
        break;
      }
    }
  }
  QCOMPARE(publication.m_blocks, expectedBlocks);
  p_publications.append(publication);
}

QByteArray previewImageBytes(const QSize &p_size, QRgb p_color) {
  QImage image(p_size, QImage::Format_ARGB32);
  image.fill(p_color);
  QByteArray bytes;
  QBuffer buffer(&bytes);
  if (!buffer.open(QIODevice::WriteOnly) || !image.save(&buffer, "PNG")) {
    return QByteArray();
  }
  return bytes;
}

QSharedPointer<PreviewItem> mathPreviewItem(const QTextBlock &p_block, const QString &p_formula,
                                            const QString &p_name) {
  auto item = QSharedPointer<PreviewItem>::create();
  item->m_blockNumber = p_block.blockNumber();
  item->m_blockPos = p_block.position();
  item->m_startPos = p_block.position() + p_block.text().indexOf(p_formula);
  item->m_endPos = item->m_startPos + p_formula.size();
  item->m_name = p_name;
  item->m_image = QPixmap(64, 32);
  item->m_image.fill(Qt::blue);
  item->m_image.setDevicePixelRatio(2.0);
  item->m_logicalSize = QSize(32, 16);
  item->m_backgroundColor = qRgb(250, 240, 230);
  return item;
}

struct SheetInlineObject {
  int m_sourceOffset = -1;
  QTextCharFormat m_format;
  QPixmap m_image;
};

struct SheetInlineCell {
  QString m_source;
  QVector<SheetInlineObject> m_objects;
};

// Keep the old source-only helper strict. Only these inline-object tests project
// tagged decorations out; an ordinary, untagged U+FFFC remains real source.
SheetInlineCell sheetInlineCell(QTextEdit *p_sheet, int p_row, int p_column) {
  SheetInlineCell result;
  const auto table = sheetTable(p_sheet);
  if (!table) {
    return result;
  }
  const auto cell = table->cellAt(p_row, p_column);
  if (!cell.isValid()) {
    return result;
  }
  const int first = cell.firstCursorPosition().position();
  const int end = cell.lastCursorPosition().position();
  QTextCursor cursor(p_sheet->document());
  cursor.setPosition(first);
  cursor.setPosition(end, QTextCursor::KeepAnchor);
  result.m_source = cursor.selectedText();
  const auto block = cell.firstCursorPosition().block();
  if (const auto previewData = BlockPreviewData::get(block)) {
    for (const auto *item : previewData->getPreviewData()) {
      const auto *img = item ? item->getImageData() : nullptr;
      if (!img || !img->m_inline) {
        continue;
      }
      SheetInlineObject object;
      object.m_sourceOffset = img->m_endPos;
      QTextImageFormat fmt;
      fmt.setName(img->m_imageName);
      fmt.setWidth(img->m_imageSize.width());
      fmt.setHeight(img->m_imageSize.height());
      object.m_format = fmt;
      object.m_image = p_sheet->document()
                           ->resource(QTextDocument::ImageResource, QUrl(img->m_imageName))
                           .value<QPixmap>();
      result.m_objects.append(object);
    }
  }
  return result;
}

int sheetInlineObjectCount(QTextEdit *p_sheet) {
  const auto table = sheetTable(p_sheet);
  if (!table) {
    return 0;
  }
  int count = 0;
  for (int row = 0; row < table->rows(); ++row) {
    for (int column = 0; column < table->columns(); ++column) {
      const auto cell = table->cellAt(row, column);
      if (cell.row() == row && cell.column() == column) {
        count += sheetInlineCell(p_sheet, row, column).m_objects.size();
      }
    }
  }
  return count;
}
} // namespace

// ---------------------------------------------------------------------------
// Built-in renderer
// ---------------------------------------------------------------------------

void TestInteractivePreview::testBuiltinTableWidgetCreated() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_table));

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  QCOMPARE(widget->supportedTypes(), QVector<PreviewElementType>{PreviewElementType::Table});

  auto context = widget->previewContext();
  QVERIFY(context);
  QVERIFY(context->preview());
  QCOMPARE(context->preview()->type(), PreviewElementType::Table);
  QCOMPARE(context->preview()->startPos(), 0);
}

void TestInteractivePreview::testSourceTypeActionRouting() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  QSignalSpy imageRequested(&editor, &VMarkdownEditor::imageInsertionRequested);

  const auto selectSourceA = [&editor]() {
    editor.setText(QStringLiteral("a"));
    QTextCursor cursor(editor.document());
    cursor.setPosition(0);
    cursor.setPosition(1, QTextCursor::KeepAnchor);
    editor.getTextEdit()->setTextCursor(cursor);
  };

  selectSourceA();
  QVERIFY(editor.handleTypeAction(TypeAction::TypeBold));
  QCOMPARE(editor.document()->toPlainText(), QStringLiteral("**a**"));

  selectSourceA();
  QVERIFY(editor.handleTypeAction(TypeAction::TypeHeading, 2));
  QCOMPARE(editor.document()->toPlainText(), QStringLiteral("## a"));

  selectSourceA();
  QVERIFY(editor.handleTypeAction(TypeAction::TypeTodoList, false));
  QCOMPARE(editor.document()->toPlainText(), QStringLiteral("* [ ] a"));

  editor.setText(QString());
  const QStringList link{QStringLiteral("label"), QStringLiteral("https://example.com")};
  QVERIFY(editor.handleTypeAction(TypeAction::TypeLink, QVariant::fromValue(link)));
  QCOMPARE(editor.document()->toPlainText(), QStringLiteral("[label](https://example.com)"));

  editor.setText(QStringLiteral("unchanged"));
  const QString before = editor.document()->toPlainText();
  QVERIFY(!editor.handleTypeAction(TypeAction::TypeLink));
  QVERIFY(!editor.handleTypeAction(TypeAction::TypeImage));
  QCOMPARE(imageRequested.count(), 0);
  QVERIFY(!editor.handleTypeAction(TypeAction::TypeTable));
  QVERIFY(!editor.handleTypeAction(TypeAction::TypeHeading, QStringLiteral("2")));
  QVERIFY(!editor.handleTypeAction(TypeAction::TypeTodoList, 1));
  QVERIFY(!editor.handleTypeAction(TypeAction::TypeLink,
                                   QVariant::fromValue(QStringList{QStringLiteral("only")})));
  QVERIFY(!editor.handleTypeAction(TypeAction::TypeBold, true));
  QCOMPARE(editor.document()->toPlainText(), before);

  selectSourceA();
  editor.setReadOnly(true);
  QVERIFY(editor.handleTypeAction(TypeAction::TypeBold));
  QCOMPARE(editor.document()->toPlainText(), QStringLiteral("a"));
}

void TestInteractivePreview::testPreviewTypeActionRouting() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QLatin1String(c_table));
  QSignalSpy imageRequested(&editor, &VMarkdownEditor::imageInsertionRequested);

  QCOMPARE(factory->m_widgets.size(), 1);
  auto widget = factory->m_widgets.first();
  const QString before = editor.document()->toPlainText();

  auto child = new QWidget(widget);
  child->setFocusPolicy(Qt::StrongFocus);
  child->show();
  child->setFocus();
  QTRY_VERIFY(child->hasFocus());

  QVERIFY(editor.handleTypeAction(TypeAction::TypeHeading, 3));
  QCOMPARE(widget->m_typeActionCount, 1);
  QCOMPARE(widget->m_lastTypeAction, TypeAction::TypeHeading);
  QCOMPARE(widget->m_lastTypeActionData, QVariant(3));
  QCOMPARE(editor.document()->toPlainText(), before);

  QVERIFY(editor.handleTypeAction(TypeAction::TypeImage));
  QCOMPARE(widget->m_typeActionCount, 2);
  QCOMPARE(widget->m_lastTypeAction, TypeAction::TypeImage);
  QVERIFY(!widget->m_lastTypeActionData.isValid());
  const QVariant imageData(QStringLiteral("application-owned"));
  QVERIFY(editor.handleTypeAction(TypeAction::TypeImage, imageData));
  QCOMPARE(widget->m_typeActionCount, 3);
  QCOMPARE(widget->m_lastTypeActionData, imageData);
  QCOMPARE(imageRequested.count(), 0);

  editor.getTextEdit()->setFocus();
  QTRY_VERIFY(editor.getTextEdit()->hasFocus());
  QVERIFY(!editor.handleTypeAction(TypeAction::TypeImage));
  QCOMPARE(widget->m_typeActionCount, 3);
  QCOMPARE(imageRequested.count(), 0);

  QWidget other;
  auto elsewhere = new QTextEdit(&other);
  auto layout = new QVBoxLayout(&other);
  layout->addWidget(elsewhere);
  other.resize(200, 100);
  other.show();
  QVERIFY(QTest::qWaitForWindowExposed(&other));
  elsewhere->setFocus();
  QCoreApplication::processEvents();

  QVERIFY(!editor.handleTypeAction(TypeAction::TypeTable));
  QCOMPARE(widget->m_typeActionCount, 3);
}

void TestInteractivePreview::testHandlerlessPreviewConsumesTypeAction() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  factory->m_handlerless = true;
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QLatin1String(c_table));

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  QVERIFY(!qobject_cast<PreviewTypeActionHandler *>(widget));

  auto child = new QWidget(widget);
  child->setFocusPolicy(Qt::StrongFocus);
  child->show();
  child->setFocus();
  QTRY_VERIFY(child->hasFocus());

  const QString before = editor.document()->toPlainText();
  QSignalSpy imageRequested(&editor, &VMarkdownEditor::imageInsertionRequested);
  QVERIFY(editor.handleTypeAction(TypeAction::TypeBold));
  QVERIFY(editor.handleTypeAction(TypeAction::TypeImage));
  QCOMPARE(imageRequested.count(), 0);
  QCOMPARE(editor.document()->toPlainText(), before);
}

void TestInteractivePreview::testTableTypeActions_data() {
  QTest::addColumn<int>("action");
  QTest::addColumn<QString>("expected");

  QTest::newRow("bold") << static_cast<int>(TypeAction::TypeBold) << QStringLiteral("**a**");
  QTest::newRow("italic") << static_cast<int>(TypeAction::TypeItalic) << QStringLiteral("*a*");
  QTest::newRow("strikethrough") << static_cast<int>(TypeAction::TypeStrikethrough)
                                 << QStringLiteral("~~a~~");
  QTest::newRow("mark") << static_cast<int>(TypeAction::TypeMark) << QStringLiteral("==a==");
  QTest::newRow("code") << static_cast<int>(TypeAction::TypeCode) << QStringLiteral("`a`");
  QTest::newRow("math") << static_cast<int>(TypeAction::TypeMath) << QStringLiteral("$a$");
}

void TestInteractivePreview::testTableTypeActions() {
  QFETCH(int, action);
  QFETCH(QString, expected);

  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_table));

  auto sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);
  sheet->setFocus();
  QTRY_VERIFY(sheet->hasFocus());
  selectCellContents(sheet, 1, 0);

  QVERIFY(editor.handleTypeAction(static_cast<TypeAction>(action)));
  QCOMPARE(sheetCell(sheet, 1, 0), expected);
  QVERIFY(!sheet->textCursor().hasSelection());

  flushSheet(sheet);
  const QString row = QStringLiteral("| %1 | b |").arg(expected);
  QVERIFY2(editor.document()->toPlainText().contains(row),
           qPrintable(editor.document()->toPlainText()));
  settle(editor);
  QCOMPARE(sheetCell(sheetView(singlePreviewWidget(editor)), 1, 0), expected);
  QVERIFY2(editor.document()->toPlainText().contains(row),
           qPrintable(editor.document()->toPlainText()));
}

void TestInteractivePreview::testTableTypeActionToggleAndUndo() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_table));

  auto sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);
  sheet->setFocus();
  QTRY_VERIFY(sheet->hasFocus());
  selectCellContents(sheet, 1, 0);

  QVERIFY(editor.handleTypeAction(TypeAction::TypeBold));
  QCOMPARE(sheetCell(sheet, 1, 0), QStringLiteral("**a**"));
  QVERIFY(!sheet->textCursor().hasSelection());
  selectCellContents(sheet, 1, 0);
  QVERIFY(editor.handleTypeAction(TypeAction::TypeBold));
  QCOMPARE(sheetCell(sheet, 1, 0), QStringLiteral("a"));
  QVERIFY(!sheet->textCursor().hasSelection());
  selectCellContents(sheet, 1, 0);

  QVERIFY(editor.handleTypeAction(TypeAction::TypeBold));
  QCOMPARE(sheetCell(sheet, 1, 0), QStringLiteral("**a**"));
  QTest::keyClick(sheet, Qt::Key_Z, Qt::ControlModifier);
  QCoreApplication::processEvents();
  QCOMPARE(sheetCell(sheet, 1, 0), QStringLiteral("a"));

  // Unwrapping when only the inner text (excluding **) is selected in a table cell.
  selectCellContents(sheet, 1, 0);
  QVERIFY(editor.handleTypeAction(TypeAction::TypeBold));
  QCOMPARE(sheetCell(sheet, 1, 0), QStringLiteral("**a**"));
  QVERIFY(!sheet->textCursor().hasSelection());
  selectCellContents(sheet, 1, 0);
  {
    QTextCursor cursor = sheet->textCursor();
    const int innerStart = cursor.selectionStart() + 2;
    const int innerEnd = cursor.selectionEnd() - 2;
    cursor.setPosition(innerStart);
    cursor.setPosition(innerEnd, QTextCursor::KeepAnchor);
    sheet->setTextCursor(cursor);
    QCOMPARE(sheet->textCursor().selectedText(), QStringLiteral("a"));
  }
  QVERIFY(editor.handleTypeAction(TypeAction::TypeBold));
  QCOMPARE(sheetCell(sheet, 1, 0), QStringLiteral("a"));
  QVERIFY(!sheet->textCursor().hasSelection());
  QCOMPARE(sheetCell(sheet, 1, 1), QStringLiteral("b"));
  selectCellContents(sheet, 1, 0);
  QVERIFY(editor.handleTypeAction(TypeAction::TypeBold));
  QCOMPARE(sheetCell(sheet, 1, 0), QStringLiteral("**a**"));
  QTest::keyClick(sheet, Qt::Key_Z, Qt::ControlModifier);
  QCoreApplication::processEvents();
  QCOMPARE(sheetCell(sheet, 1, 0), QStringLiteral("a"));
}

void TestInteractivePreview::testTableConsumesUnsupportedAndReadOnlyActions() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_table));

  auto sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);
  sheet->setFocus();
  QTRY_VERIFY(sheet->hasFocus());
  selectCellContents(sheet, 1, 0);

  const QString sourceBefore = editor.document()->toPlainText();
  QSignalSpy imageRequested(&editor, &VMarkdownEditor::imageInsertionRequested);
  QVERIFY(editor.handleTypeAction(TypeAction::TypeHeading, 2));
  QVERIFY(editor.handleTypeAction(TypeAction::TypeImage, QStringLiteral("![alt](asset.png)")));
  QCOMPARE(imageRequested.count(), 0);
  QCOMPARE(sheetCell(sheet, 1, 0), QStringLiteral("a"));
  QCOMPARE(editor.document()->toPlainText(), sourceBefore);

  editor.setReadOnly(true);
  QCoreApplication::processEvents();
  QVERIFY(editor.handleTypeAction(TypeAction::TypeBold));
  QVERIFY(editor.handleTypeAction(TypeAction::TypeImage));
  QCOMPARE(imageRequested.count(), 0);
  QCOMPARE(sheetCell(sheet, 1, 0), QStringLiteral("a"));
  QCOMPARE(editor.document()->toPlainText(), sourceBefore);
}

void TestInteractivePreview::testTableImageInsertion_data() {
  QTest::addColumn<QString>("imageSource");

  QTest::newRow("markdown") << QStringLiteral("![alt](asset.png)");
  QTest::newRow("html") << QStringLiteral("<img alt=\"alt\" src=\"asset.png\" width=\"32\" />");
}

void TestInteractivePreview::testTableImageInsertion() {
  QFETCH(QString, imageSource);

  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_table) + QStringLiteral("\ntrailing\n"));
  QSignalSpy requested(&editor, &VMarkdownEditor::imageInsertionRequested);
  QVERIFY(requested.isValid());

  QPointer<QTextEdit> sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);
  sheet->setFocus();
  QTRY_VERIFY(sheet->hasFocus());
  selectCellContents(sheet, 1, 0);
  const QString before = editor.document()->toPlainText();

  QVERIFY(editor.handleTypeAction(TypeAction::TypeImage));
  QCOMPARE(requested.count(), 1);
  const quint64 requestId = requested.first().at(0).toULongLong();
  QVERIFY(requestId != 0);
  QCOMPARE(requested.first().at(1).toString(), QStringLiteral("a"));

  // Neither the sheet's current cell nor the source editor's unrelated cursor
  // is the insertion target once an application starts its image workflow.
  putCaretIn(sheet, 1, 1);
  editor.getTextEdit()->setFocus();
  QTRY_VERIFY(editor.getTextEdit()->hasFocus());
  QTextCursor sourceCursor(editor.document());
  sourceCursor.movePosition(QTextCursor::End);
  editor.getTextEdit()->setTextCursor(sourceCursor);

  QVERIFY(editor.completeImageInsertion(requestId, imageSource));
  QCOMPARE(sheetCell(sheet, 1, 0), imageSource);
  QCOMPARE(sheetCell(sheet, 1, 1), QStringLiteral("b"));
  QCOMPARE(sheet->textCursor().position(),
           sheetTable(sheet)->cellAt(1, 0).lastCursorPosition().position());
  QVERIFY(!sheet->textCursor().hasSelection());
  // Completing is an ordinary pending cell edit, not an immediate source write.
  QCOMPARE(editor.document()->toPlainText(), before);

  flushSheet(sheet);
  settle(editor);
  QString expected = before;
  expected.replace(QStringLiteral("| a | b |"), QStringLiteral("| %1 | b |").arg(imageSource));
  QCOMPARE(editor.document()->toPlainText(), expected);

  QVERIFY(sheet);
  sheet->setFocus();
  QTRY_VERIFY(sheet->hasFocus());
  QTest::keyClick(sheet, Qt::Key_Z, Qt::ControlModifier);
  QCOMPARE(editor.document()->toPlainText(), before);
  settle(editor);
  sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);
  QCOMPARE(sheetCell(sheet, 1, 0), QStringLiteral("a"));
}

void TestInteractivePreview::testTableImageRequestOneShot() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_table));
  QSignalSpy requested(&editor, &VMarkdownEditor::imageInsertionRequested);
  auto sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);
  sheet->setFocus();
  QTRY_VERIFY(sheet->hasFocus());
  selectCellContents(sheet, 1, 0);
  const QString before = editor.document()->toPlainText();
  const QString image = QStringLiteral("![alt](asset.png)");

  QVERIFY(editor.handleTypeAction(TypeAction::TypeImage));
  QCOMPARE(requested.count(), 1);
  const quint64 cancelled = requested.last().at(0).toULongLong();
  QVERIFY(cancelled != 0);
  editor.cancelImageInsertion(cancelled);
  editor.cancelImageInsertion(cancelled);
  QVERIFY(!editor.completeImageInsertion(cancelled, image));
  QCOMPARE(sheetCell(sheet, 1, 0), QStringLiteral("a"));

  QVERIFY(editor.handleTypeAction(TypeAction::TypeImage));
  QCOMPARE(requested.count(), 2);
  const quint64 superseded = requested.last().at(0).toULongLong();
  QVERIFY(superseded > cancelled);
  selectCellContents(sheet, 1, 1);
  QVERIFY(editor.handleTypeAction(TypeAction::TypeImage));
  QCOMPARE(requested.count(), 3);
  const quint64 current = requested.last().at(0).toULongLong();
  QVERIFY(current > superseded);
  QCOMPARE(requested.last().at(1).toString(), QStringLiteral("b"));

  QVERIFY(!editor.completeImageInsertion(superseded, image));
  editor.cancelImageInsertion(superseded);
  editor.cancelImageInsertion(0);
  QVERIFY(!editor.completeImageInsertion(0, image));
  QVERIFY(editor.completeImageInsertion(current, image));
  QVERIFY(!editor.completeImageInsertion(current, QStringLiteral("![again](other.png)")));
  editor.cancelImageInsertion(current);
  QCOMPARE(sheetCell(sheet, 1, 0), QStringLiteral("a"));
  QCOMPARE(sheetCell(sheet, 1, 1), image);
  flushSheet(sheet);
  QString expected = before;
  expected.replace(QStringLiteral("| a | b |"), QStringLiteral("| a | %1 |").arg(image));
  QCOMPARE(editor.document()->toPlainText(), expected);
}

void TestInteractivePreview::testTableImageInsertionRejectsPayload_data() {
  QTest::addColumn<QString>("imageSource");

  QTest::newRow("empty") << QString();
  QTest::newRow("path-only") << QStringLiteral("asset.png");
  QTest::newRow("incomplete-markdown") << QStringLiteral("![alt](asset.png");
  QTest::newRow("incomplete-html") << QStringLiteral("<img src=\"asset.png\"");
  QTest::newRow("leading-prose") << QStringLiteral("before ![alt](asset.png)");
  QTest::newRow("trailing-prose") << QStringLiteral("<img src=\"asset.png\"> after");
  QTest::newRow("surrounding-markup") << QStringLiteral("**![alt](asset.png)**");
  QTest::newRow("leading-space") << QStringLiteral(" ![alt](asset.png)");
  QTest::newRow("trailing-space") << QStringLiteral("![alt](asset.png) ");
  QTest::newRow("multiple-images") << QStringLiteral("![a](a.png) ![b](b.png)");
  QTest::newRow("cell-separator") << QStringLiteral("![alt](asset.png) | other");
  QTest::newRow("empty-markdown-destination") << QStringLiteral("![alt]()");
  QTest::newRow("empty-html-destination") << QStringLiteral("<img alt=\"alt\" src=\"\">");
  QTest::newRow("missing-html-destination") << QStringLiteral("<img alt=\"alt\">");
  QTest::newRow("newline") << QStringLiteral("![alt](asset.png)\n");
  QTest::newRow("carriage-return") << QStringLiteral("![alt](asset.png)\r");
  QTest::newRow("line-separator") << QStringLiteral("![alt](asset.png)\u2028");
  QTest::newRow("paragraph-separator") << QStringLiteral("![alt](asset.png)\u2029");
}

void TestInteractivePreview::testTableImageInsertionRejectsPayload() {
  QFETCH(QString, imageSource);

  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_table));
  QSignalSpy requested(&editor, &VMarkdownEditor::imageInsertionRequested);
  auto sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);
  sheet->setFocus();
  QTRY_VERIFY(sheet->hasFocus());
  selectCellContents(sheet, 1, 0);
  const QString before = editor.document()->toPlainText();

  QVERIFY(editor.handleTypeAction(TypeAction::TypeImage));
  QCOMPARE(requested.count(), 1);
  const quint64 requestId = requested.first().at(0).toULongLong();
  QVERIFY(!editor.completeImageInsertion(requestId, imageSource));
  // Invalid completion consumes the token too; fixing the payload cannot retry it.
  QVERIFY(!editor.completeImageInsertion(requestId, QStringLiteral("![alt](asset.png)")));
  QCOMPARE(sheetCell(sheet, 1, 0), QStringLiteral("a"));
  QCOMPARE(sheetCell(sheet, 1, 1), QStringLiteral("b"));
  flushSheet(sheet);
  QCOMPARE(editor.document()->toPlainText(), before);
}

void TestInteractivePreview::testTableImageInsertionRejectsInvalidatedRequest_data() {
  QTest::addColumn<int>("change");

  QTest::newRow("captured-cell-edit") << 0;
  QTest::newRow("captured-cell-edit-restored") << 1;
  QTest::newRow("structure-change") << 2;
  QTest::newRow("widget-rebuild") << 3;
  QTest::newRow("table-removal") << 4;
  QTest::newRow("editor-read-only") << 5;
  QTest::newRow("text-edit-read-only") << 6;
}

void TestInteractivePreview::testTableImageInsertionRejectsInvalidatedRequest() {
  QFETCH(int, change);

  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_table));
  QSignalSpy requested(&editor, &VMarkdownEditor::imageInsertionRequested);
  QPointer<QTextEdit> sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);
  sheet->setFocus();
  QTRY_VERIFY(sheet->hasFocus());
  selectCellContents(sheet, 1, 0);
  QVERIFY(editor.handleTypeAction(TypeAction::TypeImage));
  QCOMPARE(requested.count(), 1);
  const quint64 requestId = requested.first().at(0).toULongLong();

  switch (change) {
  case 0:
    editCell(sheet, 1, 0, QStringLiteral("edited"));
    break;
  case 1:
    editCell(sheet, 1, 0, QStringLiteral("edited"));
    editCell(sheet, 1, 0, QStringLiteral("a"));
    break;
  case 2:
    QVERIFY(triggerTableAction(sheet, 1, 1, "InsertColumnRight"));
    QCOMPARE(sheetTable(sheet)->columns(), 3);
    break;
  case 3: {
    auto factory = new RecordingPreviewFactory({PreviewElementType::Image});
    QVERIFY(editor.registerPreviewWidgetFactory(factory, 1));
    settle(editor);
    QTRY_VERIFY(sheet.isNull());
    QVERIFY(singlePreviewWidget(editor));
    break;
  }
  case 4: {
    QTextCursor cursor(editor.document());
    cursor.select(QTextCursor::Document);
    cursor.insertText(QStringLiteral("plain paragraph\n"));
    settle(editor);
    QTRY_VERIFY(sheet.isNull());
    QVERIFY(previewWidgets(editor).isEmpty());
    break;
  }
  case 5:
    editor.setReadOnly(true);
    QVERIFY(sheet->isReadOnly());
    break;
  case 6:
    editor.getTextEdit()->setReadOnly(true);
    QVERIFY(sheet->isReadOnly());
    break;
  }

  // Snapshot the current state, not the old captured cell: rejection must not
  // roll back a user's edit, resurrect a removed sheet, or touch a new sheet.
  auto currentSheet = sheetView(singlePreviewWidget(editor));
  const QString currentCells = currentSheet ? currentSheet->toPlainText() : QString();
  const QString currentSource = editor.document()->toPlainText();
  QVERIFY(!editor.completeImageInsertion(requestId, QStringLiteral("![alt](asset.png)")));
  editor.setReadOnly(false);
  editor.getTextEdit()->setReadOnly(false);
  QVERIFY(!editor.completeImageInsertion(requestId, QStringLiteral("![retry](asset.png)")));
  QCOMPARE(editor.document()->toPlainText(), currentSource);
  if (currentSheet) {
    QCOMPARE(currentSheet->toPlainText(), currentCells);
  } else {
    QVERIFY(previewWidgets(editor).isEmpty());
  }
}

void TestInteractivePreview::testTableImageRequestSurvivesCommitEcho() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_table));
  QSignalSpy requested(&editor, &VMarkdownEditor::imageInsertionRequested);
  QPointer<QTextEdit> sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);
  sheet->setFocus();
  QTRY_VERIFY(sheet->hasFocus());
  editCell(sheet, 1, 0, QStringLiteral("aa"));
  selectCellContents(sheet, 1, 0);
  QVERIFY(editor.handleTypeAction(TypeAction::TypeImage));
  QCOMPARE(requested.count(), 1);
  QCOMPARE(requested.first().at(1).toString(), QStringLiteral("aa"));
  const quint64 requestId = requested.first().at(0).toULongLong();

  // A different cell can change while the request is outstanding. The ensuing
  // flush/parse echo of the captured cell is not another edit to that cell.
  editCell(sheet, 1, 1, QStringLiteral("changed"));
  flushSheet(sheet);
  settle(editor);
  QVERIFY(sheet);
  QCOMPARE(sheetCell(sheet, 1, 0), QStringLiteral("aa"));
  const QString before = editor.document()->toPlainText();
  QVERIFY(editor.completeImageInsertion(requestId, QStringLiteral("![alt](asset.png)")));
  QCOMPARE(sheetCell(sheet, 1, 0), QStringLiteral("![alt](asset.png)"));
  QCOMPARE(sheetCell(sheet, 1, 1), QStringLiteral("changed"));
  flushSheet(sheet);
  QString expected = before;
  expected.replace(QStringLiteral("| aa | changed |"),
                   QStringLiteral("| ![alt](asset.png) | changed |"));
  QCOMPARE(editor.document()->toPlainText(), expected);
}

void TestInteractivePreview::testTableImageRequestCanCompleteSynchronously() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_table));
  auto sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);
  sheet->setFocus();
  QTRY_VERIFY(sheet->hasFocus());
  selectCellContents(sheet, 1, 0);

  bool completed = false;
  QString selectedText;
  connect(&editor, &VMarkdownEditor::imageInsertionRequested, &editor,
          [&editor, &completed, &selectedText](quint64 p_requestId, const QString &p_selectedText) {
            selectedText = p_selectedText;
            completed =
                editor.completeImageInsertion(p_requestId, QStringLiteral("![alt](asset.png)"));
          });
  QVERIFY(editor.handleTypeAction(TypeAction::TypeImage));
  QVERIFY(completed);
  QCOMPARE(selectedText, QStringLiteral("a"));
  QCOMPARE(sheetCell(sheet, 1, 0), QStringLiteral("![alt](asset.png)"));
}

namespace {
// A table whose two columns have visibly different widths, so the compact and
// the aligned write-back cannot be confused for one another.
const char *c_raggedTable = "| h1 | header2 |\n| --- | --- |\n| a | b |\n";

const char *c_compactCommit = "| h1 | header2 |\n| --- | --- |\n| z | b |";

const char *c_alignedCommit = "| h1  | header2 |\n| --- | ------- |\n| z   | b       |";

// Type @p_text into the first body cell of the single sheet and write it back
// now, then return what the editor's document holds.
QString commitFirstCell(VMarkdownEditor &p_editor, const QString &p_text) {
  auto sheet = sheetView(singlePreviewWidget(p_editor));
  if (!sheet) {
    return QString();
  }

  editCell(sheet, 1, 0, p_text);
  flushSheet(sheet);
  settle(p_editor);
  return p_editor.document()->toPlainText();
}
} // namespace

// Preview policy: MarkdownEditorConfig::m_autoFormatTableSourceEnabled reaches
// the sheet through the host and built-in factory. A toggle leaves clean source
// untouched; subsequent preview commits serialize their final compact/aligned form.
void TestInteractivePreview::testTableSourceFormattingPolicy() {
  // 1. The default config commits the compact form.
  {
    VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
    setTextAndSettle(editor, QLatin1String(c_raggedTable));
    QVERIFY2(commitFirstCell(editor, QStringLiteral("z")).contains(QLatin1String(c_compactCommit)),
             qPrintable(editor.document()->toPlainText()));
  }

  // 2. A config with the option on up front commits the padded form.
  {
    auto config = makeConfig();
    config->m_autoFormatTableSourceEnabled = true;
    VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());
    setTextAndSettle(editor, QLatin1String(c_raggedTable));
    QVERIFY2(commitFirstCell(editor, QStringLiteral("z")).contains(QLatin1String(c_alignedCommit)),
             qPrintable(editor.document()->toPlainText()));
  }

  // 3-6. Flipping it on a live sheet.
  auto config = makeConfig();
  VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_raggedTable));

  const QString before = editor.document()->toPlainText();
  config->m_autoFormatTableSourceEnabled = true;
  editor.setConfig(config);
  settle(editor);

  // 3. Enabling the option does not reformat existing source.
  QCOMPARE(editor.document()->toPlainText(), before);

  // Nor is it by an edit which cancels out: the commit path asks whether
  // anything really changed in the shape its baseline was recorded in, so a
  // cell re-typed with the value it had still settles without a commit rather
  // than reformatting the table behind the user's back.
  {
    auto sheet = sheetView(singlePreviewWidget(editor));
    QVERIFY(sheet);
    editCell(sheet, 1, 0, QStringLiteral("aa"));
    editCell(sheet, 1, 0, QStringLiteral("a"));
    flushSheet(sheet);
    settle(editor);
    QCOMPARE(editor.document()->toPlainText(), before);
  }

  // And the same holds for the other ordering, which the flip-time state
  // cannot see: the edit is already pending, and only cancels out, when the
  // option changes underneath it.
  {
    config->m_autoFormatTableSourceEnabled = false;
    editor.setConfig(config);
    settle(editor);
    QCOMPARE(editor.document()->toPlainText(), before);

    auto sheet = sheetView(singlePreviewWidget(editor));
    QVERIFY(sheet);
    editCell(sheet, 1, 0, QStringLiteral("aa"));
    editCell(sheet, 1, 0, QStringLiteral("a"));

    // Still inside the debounce: the sheet is dirty by generation, settled by
    // content.
    config->m_autoFormatTableSourceEnabled = true;
    editor.setConfig(config);
    settle(editor);

    auto rebound = sheetView(singlePreviewWidget(editor));
    QVERIFY(rebound);
    flushSheet(rebound);
    settle(editor);
    QCOMPARE(editor.document()->toPlainText(), before);
  }

  // 4. The next edit on that very sheet commits the padded form.
  QVERIFY2(commitFirstCell(editor, QStringLiteral("z")).contains(QLatin1String(c_alignedCommit)),
           qPrintable(editor.document()->toPlainText()));

  // 5. A sheet created after the change inherits the setting.
  setTextAndSettle(editor, QLatin1String(c_raggedTable));
  QVERIFY2(commitFirstCell(editor, QStringLiteral("z")).contains(QLatin1String(c_alignedCommit)),
           qPrintable(editor.document()->toPlainText()));

  // 6. And flipping it back affects subsequent commits only - on the very same
  // live sheet, without replacing the editor's contents first.
  config->m_autoFormatTableSourceEnabled = false;
  editor.setConfig(config);
  settle(editor);
  QVERIFY2(editor.document()->toPlainText().contains(QLatin1String(c_alignedCommit)),
           "turning the option off rewrote source by itself");

  const QString compactAfterFlipBack = QStringLiteral("| h1 | header2 |\n| --- | --- |\n| y | b |");
  QVERIFY2(commitFirstCell(editor, QStringLiteral("y")).contains(compactAfterFlipBack),
           qPrintable(editor.document()->toPlainText()));
}

// The host validates a write-back by RE-PARSING it, so the padded source has to
// be understood by the production cmark/AST path exactly as the compact one is:
// same cells, same alignments, same block prefixes. A sheet which still binds
// and still shows the same cells after the commit is that round trip.
void TestInteractivePreview::testAlignedCommitSurvivesTheRealParser() {
  auto config = makeConfig();
  config->m_autoFormatTableSourceEnabled = true;
  VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());

  // Every alignment, an escaped pipe, a CJK cell measured two columns per
  // character, and a blockquote prefix on every row.
  const QString source = QStringLiteral("> | left | center | right | \u4E2D\u6587 |\n"
                                        "> | :--- | :---: | ---: | --- |\n"
                                        "> | a | b | c\\|d | e |\n");
  setTextAndSettle(editor, source);

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);
  sheet->setFocus();
  QTRY_VERIFY_WITH_TIMEOUT(sheet->hasFocus(), 5000);
  // A cell holds RAW Markdown, so the escape is part of it and the serializer's
  // escaping is idempotent over it.
  QCOMPARE(sheetCell(sheet, 1, 2), QStringLiteral("c\\|d"));

  editCell(sheet, 1, 0, QStringLiteral("a much wider value"));
  selectCellContents(sheet, 1, 2);
  const int selectedAnchor = sheet->textCursor().anchor();
  const int selectedPosition = sheet->textCursor().position();
  QCOMPARE(sheet->textCursor().selectedText(), QStringLiteral("c\\|d"));

  // Unlike flushSheet(), this does not pump events: both commits below must
  // use the synchronous rebased snapshot, before any new parse is delivered.
  {
    QFocusEvent out(QEvent::FocusOut);
    QCoreApplication::sendEvent(sheet, &out);
  }
  QCOMPARE(singlePreviewWidget(editor), widget);
  QCOMPARE(sheetView(widget), sheet);
  QCOMPARE(sheet->textCursor().anchor(), selectedAnchor);
  QCOMPARE(sheet->textCursor().position(), selectedPosition);
  QCOMPARE(sheet->textCursor().selectedText(), QStringLiteral("c\\|d"));

  const QString written = editor.document()->toPlainText();
  QVERIFY2(written.contains(QStringLiteral("> | a much wider value |   b    |  c\\|d | e    |")),
           qPrintable(written));
  // The delimiter row grew with the columns and kept its markers at the edges.
  QVERIFY2(written.contains(QStringLiteral("> | :----------------- | :----: | ----: | ---- |")),
           qPrintable(written));

  // A second real edit is accepted without waiting for the full parse to catch
  // up to the first aligned commit. Its unchanged-width value leaves the
  // selected escaped cell at exactly the same sheet-document positions.
  editCell(sheet, 1, 1, QStringLiteral("y"));
  selectCellContents(sheet, 1, 2);
  {
    QFocusEvent out(QEvent::FocusOut);
    QCoreApplication::sendEvent(sheet, &out);
  }
  const QString secondWritten =
      QStringLiteral("> | left               | center | right | \u4E2D\u6587 |\n"
                     "> | :----------------- | :----: | ----: | ---- |\n"
                     "> | a much wider value |   y    |  c\\|d | e    |\n");
  QCOMPARE(editor.document()->toPlainText(), secondWritten);
  QCOMPARE(singlePreviewWidget(editor), widget);
  QCOMPARE(sheetView(widget), sheet);
  QCOMPARE(sheet->textCursor().anchor(), selectedAnchor);
  QCOMPARE(sheet->textCursor().position(), selectedPosition);
  QCOMPARE(sheet->textCursor().selectedText(), QStringLiteral("c\\|d"));

  const int committedUndoSteps = editor.document()->availableUndoSteps();
  const int committedRedoSteps = editor.document()->availableRedoSteps();
  settle(editor);
  // Rehighlighting itself advances revision without changing source.
  QTest::qWait(250);
  const int committedRevision = editor.document()->revision();

  // The re-parse accepted it: the same sheet remains bound over the same cells,
  // with the blockquote prefix, active caret and selected raw Markdown intact.
  auto rebound = sheetView(singlePreviewWidget(editor));
  QCOMPARE(singlePreviewWidget(editor), widget);
  QCOMPARE(rebound, sheet);
  QCOMPARE(sheetCell(rebound, 0, 0), QStringLiteral("left"));
  QCOMPARE(sheetCell(rebound, 1, 0), QStringLiteral("a much wider value"));
  QCOMPARE(sheetCell(rebound, 1, 1), QStringLiteral("y"));
  QCOMPARE(sheetCell(rebound, 1, 2), QStringLiteral("c\\|d"));
  QCOMPARE(sheetCell(rebound, 0, 3), QStringLiteral("\u4E2D\u6587"));
  QCOMPARE(rebound->textCursor().anchor(), selectedAnchor);
  QCOMPARE(rebound->textCursor().position(), selectedPosition);
  QCOMPARE(rebound->textCursor().selectedText(), QStringLiteral("c\\|d"));

  // Preview commits already contain their final aligned bytes. The source
  // formatter must not append another rewrite or undo command after its pause.
  QTest::qWait(800);
  QCOMPARE(editor.document()->toPlainText(), secondWritten);
  QCOMPARE(editor.document()->revision(), committedRevision);
  QCOMPARE(editor.document()->availableUndoSteps(), committedUndoSteps);
  QCOMPARE(editor.document()->availableRedoSteps(), committedRedoSteps);
  QCOMPARE(singlePreviewWidget(editor), widget);
  QCOMPARE(sheetView(widget), sheet);
  QCOMPARE(sheet->textCursor().anchor(), selectedAnchor);
  QCOMPARE(sheet->textCursor().position(), selectedPosition);
  QCOMPARE(sheet->textCursor().selectedText(), QStringLiteral("c\\|d"));
  QVERIFY(sheet->hasFocus());

  // Recommitting the same value is stable rather than growing padding again.
  const QString beforeSecond = editor.document()->toPlainText();
  editCell(rebound, 1, 1, QStringLiteral("y"));
  flushSheet(rebound);
  settle(editor);
  QCOMPARE(editor.document()->toPlainText(), beforeSecond);

  // Releasing preview focus must not merely release a deferred second rewrite.
  auto textEdit = editor.getTextEdit();
  textEdit->setFocus();
  QTRY_VERIFY_WITH_TIMEOUT(textEdit->hasFocus(), 5000);
  QTest::qWait(800);
  QCOMPARE(editor.document()->toPlainText(), secondWritten);
  QCOMPARE(editor.document()->revision(), committedRevision);
  QCOMPARE(editor.document()->availableUndoSteps(), committedUndoSteps);
  QCOMPARE(editor.document()->availableRedoSteps(), committedRedoSteps);

  // Now edit the source itself. Shrinking the widest cell makes alignment
  // observable again, using the same quote, alignment, escape and CJK rules.
  QTextCursor cursor(editor.document());
  cursor.setPosition(editor.document()->findBlockByNumber(2).position() + 4);
  cursor.setPosition(cursor.position() + 18, QTextCursor::KeepAnchor);
  QCOMPARE(cursor.selectedText(), QStringLiteral("a much wider value"));
  cursor.insertText(QStringLiteral("a"));
  textEdit->setTextCursor(cursor);
  const QString sourceWritten = QStringLiteral("> | left | center | right | \u4E2D\u6587 |\n"
                                               "> | :--- | :----: | ----: | ---- |\n"
                                               "> | a    |   y    |  c\\|d | e    |\n");
  QTRY_COMPARE_WITH_TIMEOUT(editor.document()->toPlainText(), sourceWritten, 5000);
  settle(editor);
  auto sourceRebound = sheetView(singlePreviewWidget(editor));
  QVERIFY(sourceRebound);
  QCOMPARE(sheetCell(sourceRebound, 1, 0), QStringLiteral("a"));
  QCOMPARE(sheetCell(sourceRebound, 1, 1), QStringLiteral("y"));
  QCOMPARE(sheetCell(sourceRebound, 1, 2), QStringLiteral("c\\|d"));
  QCOMPARE(sheetCell(sourceRebound, 0, 3), QStringLiteral("\u4E2D\u6587"));
}

namespace {
// The char format of the character at cell-local offset @p_offset.
QTextCharFormat sheetFormatAt(QTextEdit *p_sheet, int p_row, int p_column, int p_offset) {
  QTextTable *table = sheetTable(p_sheet);
  if (!table) {
    return QTextCharFormat();
  }

  QTextCursor cursor(p_sheet->document());
  cursor.setPosition(table->cellAt(p_row, p_column).firstCursorPosition().position() + p_offset);
  cursor.setPosition(cursor.position() + 1, QTextCursor::KeepAnchor);
  return cursor.charFormat();
}

const char *c_styledTable = "| h1 | h2 | h3 |\n| --- | --- | --- |\n| **a** | b | c |\n";
} // namespace

void TestInteractivePreview::testCellsCarrySyntaxHighlighting() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_styledTable));

  auto sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);

  // The cell keeps its literal raw Markdown...
  QCOMPARE(sheetCell(sheet, 1, 0), QStringLiteral("**a**"));

  // ... and is painted with the editor's own style for it, which a plain cell
  // of the very same row does not carry.
  const QTextCharFormat styled = sheetFormatAt(sheet, 1, 0, 0);
  const QTextCharFormat plain = sheetFormatAt(sheet, 1, 1, 0);
  QVERIFY2(styled != plain, "the emphasized cell is painted like a plain one");
}

void TestInteractivePreview::testHighlightingSurvivesACommit() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 400);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  setTextAndSettle(editor, QLatin1String(c_styledTable));

  auto sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);

  // The reference: a cell which stays plain for the whole test.
  const QTextCharFormat plainBefore = sheetFormatAt(sheet, 1, 2, 0);

  editCell(sheet, 1, 1, QStringLiteral("`x`"));
  // Still inside the debounce: nothing has been written back yet.
  QVERIFY(!editor.document()->toPlainText().contains(QStringLiteral("`x`")));
  QVERIFY2(sheetFormatAt(sheet, 1, 1, 0) != plainBefore,
           "the edited cell must be highlighted before committing or parsing the note");
  QCOMPARE(sheetCell(sheet, 1, 0), QStringLiteral("**a**"));
  QVERIFY(sheetFormatAt(sheet, 1, 0, 0) != plainBefore);

  flushSheet(sheet);
  QTest::qWait(c_commitDebounceMs + 200);
  settle(editor);

  // The round trip is unaffected.
  QVERIFY2(editor.document()->toPlainText().contains(QStringLiteral("`x`")),
           qPrintable(editor.document()->toPlainText()));

  auto rebound = sheetView(singlePreviewWidget(editor));
  QVERIFY(rebound);
  QCOMPARE(sheetCell(rebound, 1, 1), QStringLiteral("`x`"));

  // A source round trip keeps the live formats and the untouched cell's style.
  const QTextCharFormat code = sheetFormatAt(rebound, 1, 1, 0);
  const QTextCharFormat plainAfter = sheetFormatAt(rebound, 1, 2, 0);
  const QTextCharFormat emphasized = sheetFormatAt(rebound, 1, 0, 0);
  QCOMPARE(plainAfter, plainBefore);
  QVERIFY2(code != plainAfter, "the committed code cell was not highlighted");
  QVERIFY2(emphasized != plainAfter, "the untouched cell lost its highlighting");

  editCell(rebound, 1, 1, QStringLiteral("x"));
  QVERIFY(editor.document()->toPlainText().contains(QStringLiteral("`x`")));
  QCOMPARE(sheetFormatAt(rebound, 1, 1, 0), plainBefore);
  QCOMPARE(sheetFormatAt(rebound, 1, 0, 0), emphasized);
}

void TestInteractivePreview::testHtmlCellHighlightingUsesCommentPayload() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  auto host = previewHost(editor);
  QVERIFY(host);
  host->setProperty("vte_preview_counters_reset", true);

  const QString source =
      QStringLiteral("<table>\n"
                     "<tr><td colspan=\"2\"><!--vte-md:**payload**--><em>different</em></td>"
                     "<td>**neighbor**</td><td>plain</td></tr>\n"
                     "</table>\n");
  setTextAndSettle(editor, source);

  auto sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);
  auto table = sheetTable(sheet);
  QVERIFY(table);
  QCOMPARE(table->rows(), 1);
  QCOMPARE(table->columns(), 4);
  QCOMPARE(table->cellAt(0, 0).columnSpan(), 2);
  QCOMPARE(table->cellAt(0, 1).firstCursorPosition().position(),
           table->cellAt(0, 0).firstCursorPosition().position());
  QCOMPARE(sheetCell(sheet, 0, 0), QStringLiteral("**payload**"));
  QCOMPARE(sheetCell(sheet, 0, 2), QStringLiteral("**neighbor**"));
  QCOMPARE(sheetCell(sheet, 0, 3), QStringLiteral("plain"));

  const auto &styles = editor.getHighlighter()->getSyntaxStyles();
  const QTextCharFormat strong = styles.at(Theme::STRONG);
  const QTextCharFormat code = styles.at(Theme::CODE);
  const QTextCharFormat plain = sheetFormatAt(sheet, 0, 3, 0);
  QVERIFY(strong.fontWeight() != plain.fontWeight());
  for (int column : {0, 2}) {
    const QString text = sheetCell(sheet, 0, column);
    for (int offset = 0; offset < text.size(); ++offset) {
      const auto format = sheetFormatAt(sheet, 0, column, offset);
      QCOMPARE(format.fontWeight(), strong.fontWeight());
      QCOMPARE(format.fontItalic(), plain.fontItalic());
    }
  }
  // Three distinct origins, not four grid slots; the rendered half is never
  // another snippet, and the comment-less neighbor is Markdown too.
  QCOMPARE(host->property("vte_preview_snippet_parses").toULongLong(), qulonglong(3));

  const QString before = editor.document()->toPlainText();
  editCell(sheet, 0, 0, QStringLiteral("`edited`"));
  QCOMPARE(editor.document()->toPlainText(), before);
  QCOMPARE(sheetCell(sheet, 0, 0), QStringLiteral("`edited`"));
  QVERIFY(code.foreground() != plain.foreground());
  for (int offset = 0; offset < sheetCell(sheet, 0, 0).size(); ++offset) {
    const auto format = sheetFormatAt(sheet, 0, 0, offset);
    QCOMPARE(format.foreground(), code.foreground());
    QCOMPARE(format.fontWeight(), plain.fontWeight());
  }
  QCOMPARE(sheetFormatAt(sheet, 0, 2, 0).fontWeight(), strong.fontWeight());

  flushSheet(sheet);
  settle(editor);
  const QString committed = editor.document()->toPlainText();
  const auto scanned = scanHtmlTables(committed, 0, nullptr);
  QCOMPARE(scanned.size(), 1);
  QVERIFY(scanned.first().m_anyPayloadPresent);
  QVERIFY(!scanned.first().m_anyPayloadMalformed);
  const auto committedCell = scanned.first().cellAt(0, 0);
  QVERIFY(committedCell);
  QVERIFY(committedCell->m_hasPayload);
  QCOMPARE(committedCell->m_payload, QStringLiteral("`edited`"));
  QCOMPARE(committedCell->m_colSpan, 2);
  QCOMPARE(scanned.first().cellAt(0, 1), committedCell);

  auto rebound = sheetView(singlePreviewWidget(editor));
  QVERIFY(rebound);
  QCOMPARE(sheetCell(rebound, 0, 0), QStringLiteral("`edited`"));
  QCOMPARE(sheetFormatAt(rebound, 0, 0, 0).foreground(), code.foreground());
  QCOMPARE(sheetCell(rebound, 0, 2), QStringLiteral("**neighbor**"));
  QCOMPARE(sheetFormatAt(rebound, 0, 2, 0).fontWeight(), strong.fontWeight());

  // A dangling escape makes the entire table HTML-only, including both the
  // otherwise-valid payload and the comment-less Markdown-looking neighbor.
  host->setProperty("vte_preview_counters_reset", true);
  const QString validInner = QStringLiteral("<!--vte-md:**payload**--><em>different</em>");
  const QString malformedInner = QStringLiteral("<!--vte-md:bad\\--><em>broken</em>");
  setTextAndSettle(editor, QStringLiteral("<table>\n<tr><td>%1</td><td>%2</td>"
                                          "<td>**neighbor**</td><td>plain</td></tr>\n</table>\n")
                               .arg(validInner, malformedInner));
  sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);
  QCOMPARE(sheetCell(sheet, 0, 0), validInner);
  QCOMPARE(sheetCell(sheet, 0, 1), malformedInner);
  QCOMPARE(sheetCell(sheet, 0, 2), QStringLiteral("**neighbor**"));
  const QTextCharFormat literal = sheetFormatAt(sheet, 0, 3, 0);
  for (int column = 0; column < 4; ++column) {
    const QString text = sheetCell(sheet, 0, column);
    for (int offset = 0; offset < text.size(); ++offset) {
      QCOMPARE(sheetFormatAt(sheet, 0, column, offset), literal);
    }
  }
  QVERIFY(host->property("vte_preview_publishes").toInt() > 0);
  QCOMPARE(host->property("vte_preview_snippet_parses").toULongLong(), qulonglong(0));

  const QString literalSource = editor.document()->toPlainText();
  editCell(sheet, 0, 2, QStringLiteral("`edited`"));
  QCOMPARE(editor.document()->toPlainText(), literalSource);
  QCOMPARE(sheetCell(sheet, 0, 2), QStringLiteral("`edited`"));
  QCOMPARE(sheetFormatAt(sheet, 0, 2, 0), literal);
}

void TestInteractivePreview::testCellHighlightingFollowsHighlighterStyles() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_styledTable));

  // Keep a real source undo entry: restyling must neither add to nor discard it.
  QTextCursor sourceCursor(editor.document());
  sourceCursor.movePosition(QTextCursor::End);
  sourceCursor.insertText(QStringLiteral("\ntail"));
  settle(editor);
  QVERIFY(editor.document()->availableUndoSteps() > 0);

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);
  auto table = sheetTable(sheet);
  QVERIFY(table);
  auto host = previewHost(editor);
  QVERIFY(host);
  auto highlighter = editor.getHighlighter();
  QVERIFY(highlighter);
  QVERIFY(host->property("vte_preview_snippet_parses").toULongLong() > 0);

  sheet->setFocus(Qt::OtherFocusReason);
  const QString editedText = QStringLiteral("**uncommitted**");
  editCell(sheet, 1, 0, editedText);
  const auto cell = table->cellAt(1, 0);
  QTextCursor selection = cell.lastCursorPosition();
  selection.setPosition(selection.position() - 2);
  selection.setPosition(cell.firstCursorPosition().position() + 2, QTextCursor::KeepAnchor);
  sheet->setTextCursor(selection);
  QCOMPARE(sheet->textCursor().selectedText(), QStringLiteral("uncommitted"));
  const int position = sheet->textCursor().position();
  const int anchor = sheet->textCursor().anchor();
  const QTextCharFormat plain = sheetFormatAt(sheet, 1, 2, 0);
  const QString source = editor.document()->toPlainText();
  QVERIFY(!source.contains(editedText));
  const int undoSteps = editor.document()->availableUndoSteps();
  const int redoSteps = editor.document()->availableRedoSteps();
  QSignalSpy completed(highlighter, &MarkdownHighlighter::highlightCompleted);
  host->setProperty("vte_preview_counters_reset", true);

  const QString themeJson = QStringLiteral(R"({
    "metadata": {"type": "vtextedit", "name": "LiveCellStyles"},
    "editor-styles": {"Text": {"font-family": "Arial", "font-size": 11}},
    "markdown-syntax-styles": {
      "STRONG": {"text-color": "#b31d65", "font-size": 30, "bold": true}
    }
  })");
  auto theme = Theme::createThemeFromContent(themeJson);
  QVERIFY(theme);

  auto verifyRestyle = [&](const QTextCharFormat &p_expected, int p_publishesBefore) {
    // Wait only for the normal publish drain, never settle()/updateHighlight():
    // the live text is intentionally newer than the note's parse snapshot.
    QTRY_VERIFY_WITH_TIMEOUT(host->property("vte_preview_publishes").toInt() > p_publishesBefore,
                             500);
    QCOMPARE(singlePreviewWidget(editor), widget);
    QCOMPARE(sheetView(widget), sheet);
    QCOMPARE(sheetCell(sheet, 1, 0), editedText);
    for (int offset = 0; offset < editedText.size(); ++offset) {
      const auto format = sheetFormatAt(sheet, 1, 0, offset);
      QCOMPARE(format.foreground(), p_expected.foreground());
      QCOMPARE(format.fontPointSize(), p_expected.fontPointSize());
      QCOMPARE(format.fontWeight(), p_expected.fontWeight());
    }
    QCOMPARE(sheetFormatAt(sheet, 1, 2, 0), plain);
    QCOMPARE(sheet->textCursor().position(), position);
    QCOMPARE(sheet->textCursor().anchor(), anchor);
    QCOMPARE(sheet->textCursor().selectedText(), QStringLiteral("uncommitted"));
    QCOMPARE(editor.document()->toPlainText(), source);
    QCOMPARE(editor.document()->availableUndoSteps(), undoSteps);
    QCOMPARE(editor.document()->availableRedoSteps(), redoSteps);
    QCOMPARE(completed.count(), 0);
    QCOMPARE(host->property("vte_preview_snippet_parses").toULongLong(), qulonglong(0));

    QTRY_VERIFY_WITH_TIMEOUT(sheet->document()->documentLayout()->documentSize().height() <=
                                 sheet->viewport()->height(),
                             500);
    const QRectF assigned = widget->previewContext()->assignedPreviewRect();
    QVERIFY(!assigned.isEmpty());
    QCOMPARE(widget->height(), qRound(assigned.height()));
    QCOMPARE(widget->height(), sheet->height());
    QCOMPARE(sheet->verticalScrollBar()->maximum(), 0);
  };

  highlighter->setTheme(theme);
  const QTextCharFormat themed = highlighter->getSyntaxStyles().at(Theme::STRONG);
  QCOMPARE(themed.foreground().color(), QColor(QStringLiteral("#b31d65")));
  QCOMPARE(themed.fontPointSize(), qreal(30));
  verifyRestyle(themed, 0);
  if (QTest::currentTestFailed()) {
    return;
  }

  const int publishesBefore = host->property("vte_preview_publishes").toInt();
  highlighter->updateStylesFontSize(6);
  const QTextCharFormat zoomed = highlighter->getSyntaxStyles().at(Theme::STRONG);
  QCOMPARE(zoomed.foreground(), themed.foreground());
  QCOMPARE(zoomed.fontPointSize(), themed.fontPointSize() + 6);
  verifyRestyle(zoomed, publishesBefore);
}

void TestInteractivePreview::testHighlightingStopsAtTheRunEnd() {
  // A styled span in the middle of a cell must not bleed into the text which
  // follows it.
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QStringLiteral("| h1 | h2 |\n| --- | --- |\n"
                                          "| `c` | lead **bold** tail |\n"));

  auto sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);

  const QString text = QStringLiteral("lead **bold** tail");
  QCOMPARE(sheetCell(sheet, 1, 1), text);

  const QTextCharFormat lead = sheetFormatAt(sheet, 1, 1, 0);
  const QTextCharFormat strong = sheetFormatAt(sheet, 1, 1, 5);
  const QTextCharFormat tail = sheetFormatAt(sheet, 1, 1, text.size() - 1);

  QVERIFY2(strong != lead, "the emphasized span is not highlighted");
  QVERIFY2(tail == lead, "the text after the emphasized span inherited its format");
}

void TestInteractivePreview::testNoWidgetForImageCodeMathByDefault() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QStringLiteral("![a](b.png)\n\n```cpp\nint a;\n```\n\n$$\nx\n$$\n"));

  // Without a custom factory those elements keep the painted static path.
  QVERIFY(previewWidgets(editor).isEmpty());
}

void TestInteractivePreview::testImagePreviewPublications() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  auto manager = editor.getPreviewMgr();
  const auto firstBytes = previewImageBytes(QSize(40, 20), qRgb(220, 10, 20));
  const auto secondBytes = previewImageBytes(QSize(24, 12), qRgb(10, 180, 30));
  QVERIFY(!firstBytes.isEmpty());
  QVERIFY(!secondBytes.isEmpty());
  manager->seedImageData(QStringLiteral("publication-first.png"), firstBytes);
  manager->seedImageData(QStringLiteral("publication-second.png"), secondBytes);
  QVector<PreviewPublication> publications;
  QObject observer;
  connect(
      manager, &PreviewMgr::previewDataUpdated, &observer,
      [&](PreviewData::Source p_source, const QVector<QTextBlock> &p_blocks) {
        if (p_source == PreviewData::ImageLink) {
          capturePreviewPublication(editor, p_source, p_blocks, publications);
        }
      },
      Qt::DirectConnection);
  const QString source = QStringLiteral("Before ![first](publication-first.png) and "
                                        "![same](publication-first.png) after.\n"
                                        "Second ![second](publication-second.png) end.\n");
  setTextAndSettle(editor, source);
  QVERIFY(!publications.isEmpty());
  const auto initial = publications.last();
  QCOMPARE(initial.m_blocks, (QVector<int>{0, 1}));
  QCOMPARE(initial.m_records.size(), 3);
  QCOMPARE(initial.m_records.at(0).m_sourceText, QStringLiteral("![first](publication-first.png)"));
  QCOMPARE(initial.m_records.at(1).m_sourceText, QStringLiteral("![same](publication-first.png)"));
  QCOMPARE(initial.m_records.at(2).m_sourceText,
           QStringLiteral("![second](publication-second.png)"));
  QCOMPARE(initial.m_records.at(0).m_data.m_imageSize, QSize(40, 20));
  QCOMPARE(initial.m_records.at(2).m_data.m_imageSize, QSize(24, 12));
  QCOMPARE(initial.m_records.at(0).m_image.toImage().pixel(0, 0), qRgb(220, 10, 20));
  QCOMPARE(initial.m_records.at(2).m_image.toImage().pixel(0, 0), qRgb(10, 180, 30));
  QCOMPARE(editor.document()->toPlainText(), source);

  // Keep an actual source undo entry while identical generations produce no
  // layout changes. Observers must still receive all records synchronously.
  QTextCursor cursor(editor.document());
  cursor.movePosition(QTextCursor::End);
  cursor.insertText(QStringLiteral("tail"));
  settle(editor);
  const auto links = editor.getHighlighter()->getImageLinks();
  QCOMPARE(links.size(), 3);
  const int undoSteps = editor.document()->availableUndoSteps();
  QVERIFY(undoSteps > 0);
  for (int pass = 0; pass < 2; ++pass) {
    const auto previous = publications.last();
    const int count = publications.size();
    manager->updateImageLinks(links);
    QCOMPARE(publications.size(), count + 1);
    const auto &current = publications.last();
    QCOMPARE(current.m_blocks, initial.m_blocks);
    QCOMPARE(current.m_records.size(), initial.m_records.size());
    for (int i = 0; i < current.m_records.size(); ++i) {
      const auto &record = current.m_records.at(i);
      QCOMPARE(record.m_sourceText, initial.m_records.at(i).m_sourceText);
      QVERIFY(record.m_data == previous.m_records.at(i).m_data);
      QVERIFY(record.m_timeStamp > previous.m_records.at(i).m_timeStamp);
      QCOMPARE(record.m_image.cacheKey(), previous.m_records.at(i).m_image.cacheKey());
    }
    QCOMPARE(editor.document()->toPlainText(), source + QStringLiteral("tail"));
    QCOMPARE(editor.document()->availableUndoSteps(), undoSteps);
  }
  editor.document()->undo();
  QCOMPARE(editor.document()->toPlainText(), source);
}

void TestInteractivePreview::testInlineDisplayMathPlacement() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  auto factory = new RecordingPreviewFactory({PreviewElementType::Math});
  factory->m_hint = QSize(32, 24);
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  const QString source = QStringLiteral("$$x$$ and $y$ after\nnext\n\n$$\nz\n$$\nlast\n");
  setTextAndSettle(editor, source);
  auto widgets = factory->m_widgets;
  QCOMPARE(widgets.size(), 3);
  std::sort(widgets.begin(), widgets.end(),
            [](const RecordingPreviewWidget *p_left, const RecordingPreviewWidget *p_right) {
              return p_left->m_preview->startPos() < p_right->m_preview->startPos();
            });
  const QVector<QString> formulas{QStringLiteral("$$x$$"), QStringLiteral("$y$"),
                                  QStringLiteral("$$\nz\n$$")};
  const QVector<QString> expressions{QStringLiteral("x"), QStringLiteral("y"), QStringLiteral("z")};
  for (int i = 0; i < widgets.size(); ++i) {
    const auto widget = widgets.at(i);
    const auto math = widget->m_preview.staticCast<const MathPreview>();
    QCOMPARE(math->sourceMarkdown(), formulas.at(i));
    QCOMPARE(math->startPos(), source.indexOf(formulas.at(i)));
    QCOMPARE(math->endPos(), math->startPos() + formulas.at(i).size());
    QCOMPARE(math->expression().trimmed(), expressions.at(i));
    QCOMPARE(math->isDisplayMath(), i != 1);
    QCOMPARE(math->placement(),
             i == 2 ? PreviewPlacement::BlockAfterSource : PreviewPlacement::InlineAboveLine);
    QVERIFY(widget->isVisible());
    QTextCursor cursor(editor.document());
    cursor.setPosition(math->startPos());
    // Exercise the host's actual placement, not just the snapshot enum: an
    // inline display belongs above its text, not in a band below the paragraph.
    if (i == 2) {
      // A folded block display sits below its visible opening delimiter, not
      // the hidden closing delimiter that still owns the full source extent.
      QTRY_VERIFY(!editor.document()->findBlock(math->endPos() - 1).isVisible());
      QVERIFY(cursor.block().isVisible());
      QTRY_VERIFY(widget->geometry().top() >= editor.getTextEdit()->cursorRect(cursor).bottom());
    } else {
      QTRY_VERIFY(widget->geometry().bottom() <= editor.getTextEdit()->cursorRect(cursor).top());
    }
  }
  QCOMPARE(editor.document()->toPlainText(), source);
}

void TestInteractivePreview::testMathPreviewPublications() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  const QString source = QStringLiteral("Before $a$ after.\nSecond $b$ end.\n");
  setTextAndSettle(editor, source);
  const int undoSteps = editor.document()->availableUndoSteps();
  auto manager = editor.getPreviewMgr();
  auto first = mathPreviewItem(editor.document()->firstBlock(), QStringLiteral("$a$"),
                               QStringLiteral("publication-a"));
  auto second = mathPreviewItem(editor.document()->findBlockByNumber(1), QStringLiteral("$b$"),
                                QStringLiteral("publication-b"));
  QVector<PreviewPublication> publications;
  QString retiredResource;
  QObject observer;
  connect(
      manager, &PreviewMgr::previewDataUpdated, &observer,
      [&](PreviewData::Source p_source, const QVector<QTextBlock> &p_blocks) {
        if (p_source != PreviewData::MathBlock) {
          return;
        }
        capturePreviewPublication(editor, p_source, p_blocks, publications);
        if (!retiredResource.isEmpty()) {
          QVERIFY(!editor.findImageFromDocumentResourceMgr(retiredResource));
        }
      },
      Qt::DirectConnection);
  manager->updateMathBlocks({first, second});
  QCOMPARE(publications.size(), 1);
  const auto initial = publications.first();
  QCOMPARE(initial.m_blocks, (QVector<int>{0, 1}));
  QCOMPARE(initial.m_records.size(), 2);
  QCOMPARE(initial.m_records.at(0).m_sourceText, QStringLiteral("$a$"));
  QCOMPARE(initial.m_records.at(1).m_sourceText, QStringLiteral("$b$"));
  for (const auto &record : initial.m_records) {
    QCOMPARE(record.m_data.m_imageSize, QSize(32, 16));
    QCOMPARE(record.m_data.m_backgroundColor, qRgb(250, 240, 230));
    QCOMPARE(record.m_image.size(), QSize(64, 32));
    QCOMPARE(record.m_image.devicePixelRatio(), qreal(2.0));
    QCOMPARE(record.m_image.toImage().pixel(0, 0), qRgb(0, 0, 255));
  }

  // A retained, timestamp-only record must survive the removal of its peer,
  // and the peer's resource must already be gone when the signal is delivered.
  retiredResource = initial.m_records.first().m_data.m_imageName;
  manager->updateMathBlocks({second});
  QCOMPARE(publications.size(), 2);
  const auto current = publications.last();
  QCOMPARE(current.m_blocks, (QVector<int>{1}));
  QCOMPARE(current.m_records.size(), 1);
  QCOMPARE(current.m_records.first().m_sourceText, QStringLiteral("$b$"));
  QCOMPARE(current.m_records.first().m_image.cacheKey(),
           initial.m_records.at(1).m_image.cacheKey());
  manager->updateMathBlocks({second});
  QCOMPARE(publications.size(), 3);
  QCOMPARE(publications.last().m_blocks, current.m_blocks);
  QCOMPARE(publications.last().m_records.size(), 1);
  QVERIFY(publications.last().m_records.first().m_timeStamp >
          current.m_records.first().m_timeStamp);
  // A copied pixmap remains usable even after its resource is retired.
  QCOMPARE(initial.m_records.first().m_image.toImage().pixel(0, 0), qRgb(0, 0, 255));
  QCOMPARE(editor.document()->toPlainText(), source);
  QCOMPARE(editor.document()->availableUndoSteps(), undoSteps);
}

void TestInteractivePreview::testPreviewPublicationClearing_data() {
  QTest::addColumn<int>("operation");
  QTest::newRow("clear") << 0;
  QTest::newRow("disable-all") << 1;
  QTest::newRow("disable-math") << 2;
}

void TestInteractivePreview::testPreviewPublicationClearing() {
  QFETCH(int, operation);
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  auto manager = editor.getPreviewMgr();
  const auto bytes = previewImageBytes(QSize(20, 10), qRgb(190, 30, 40));
  QVERIFY(!bytes.isEmpty());
  manager->seedImageData(QStringLiteral("publication-clear.png"), bytes);
  const QString source = QStringLiteral("Before ![image](publication-clear.png) and $x$ after.\n");
  setTextAndSettle(editor, source);
  QTextCursor cursor(editor.document());
  cursor.movePosition(QTextCursor::End);
  cursor.insertText(QStringLiteral("tail"));
  settle(editor);
  const int undoSteps = editor.document()->availableUndoSteps();
  QVERIFY(undoSteps > 0);
  auto item = mathPreviewItem(editor.document()->firstBlock(), QStringLiteral("$x$"),
                              QStringLiteral("publication-clear-math"));
  manager->updateMathBlocks({item});
  QHash<int, QString> resources;
  for (const auto data : BlockPreviewData::get(editor.document()->firstBlock())->getPreviewData()) {
    resources.insert(data->source(), data->getImageData()->m_imageName);
  }
  QCOMPARE(resources.size(), 2);
  QVERIFY(resources.contains(PreviewData::ImageLink));
  QVERIFY(resources.contains(PreviewData::MathBlock));
  QVector<PreviewPublication> publications;
  QObject observer;
  connect(
      manager, &PreviewMgr::previewDataUpdated, &observer,
      [&](PreviewData::Source p_source, const QVector<QTextBlock> &p_blocks) {
        capturePreviewPublication(editor, p_source, p_blocks, publications);
        if (operation != 2) {
          for (const auto &resource : resources) {
            QVERIFY(!editor.findImageFromDocumentResourceMgr(resource));
          }
        }
        if (p_blocks.isEmpty() && resources.contains(p_source)) {
          QVERIFY(!editor.findImageFromDocumentResourceMgr(resources.value(p_source)));
        }
      },
      Qt::DirectConnection);
  if (operation == 0) {
    manager->clearPreview();
  } else if (operation == 1) {
    manager->setPreviewEnabled(false);
  } else {
    manager->setPreviewEnabled(PreviewData::MathBlock, false);
  }
  for (auto sourceToClear : {PreviewData::ImageLink, PreviewData::MathBlock}) {
    if (operation == 2 && sourceToClear == PreviewData::ImageLink) {
      continue;
    }
    bool cleared = false;
    for (const auto &publication : publications) {
      if (publication.m_source == sourceToClear && publication.m_blocks.isEmpty() &&
          publication.m_records.isEmpty()) {
        cleared = true;
      }
    }
    QVERIFY(cleared);
  }
  if (operation != 0) {
    manager->updateMathBlocks({item});
    for (const auto data :
         BlockPreviewData::get(editor.document()->firstBlock())->getPreviewData()) {
      QVERIFY(data->source() != PreviewData::MathBlock);
    }
  }
  QCOMPARE(editor.document()->toPlainText(), source + QStringLiteral("tail"));
  QCOMPARE(editor.document()->availableUndoSteps(), undoSteps);
  editor.document()->undo();
  QCOMPARE(editor.document()->toPlainText(), source);
}

void TestInteractivePreview::testObsoletePreviewPublication() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  const QString source = QStringLiteral("Before $old$ after.\nSecond $current$ end.\n");
  setTextAndSettle(editor, source);
  auto manager = editor.getPreviewMgr();
  const auto firstBlock = editor.document()->firstBlock();
  auto first =
      mathPreviewItem(firstBlock, QStringLiteral("$old$"), QStringLiteral("obsolete-math"));
  auto second = mathPreviewItem(editor.document()->findBlockByNumber(1),
                                QStringLiteral("$current$"), QStringLiteral("current-math"));
  manager->updateMathBlocks({first, second});
  const auto oldData = BlockPreviewData::get(firstBlock)->getPreviewData().first();
  const auto oldImage = *oldData->getImageData();
  const auto oldTimeStamp = oldData->timeStamp();
  manager->updateMathBlocks({second});

  // Restore an older record through the exported block-data API, as can remain
  // on a block not visited by a generation's possible-block sweep.
  BlockPreviewData::get(firstBlock)
      ->insert(new PreviewData(PreviewData::MathBlock, oldTimeStamp, oldImage.m_startPos,
                               oldImage.m_endPos, oldImage.m_padding, oldImage.m_inline,
                               oldImage.m_imageName, oldImage.m_imageSize,
                               oldImage.m_backgroundColor));
  QVector<PreviewPublication> publications;
  QObject observer;
  connect(
      manager, &PreviewMgr::previewDataUpdated, &observer,
      [&](PreviewData::Source p_source, const QVector<QTextBlock> &p_blocks) {
        capturePreviewPublication(editor, p_source, p_blocks, publications);
        QVERIFY(BlockPreviewData::get(firstBlock)->getPreviewData().isEmpty());
      },
      Qt::DirectConnection);
  const int undoSteps = editor.document()->availableUndoSteps();
  manager->checkBlocksForObsoletePreview({firstBlock.blockNumber()});
  QCOMPARE(publications.size(), 1);
  QCOMPARE(publications.first().m_source, PreviewData::MathBlock);
  QCOMPARE(publications.first().m_blocks, (QVector<int>{1}));
  QCOMPARE(publications.first().m_records.size(), 1);
  QCOMPARE(publications.first().m_records.first().m_sourceText, QStringLiteral("$current$"));
  QCOMPARE(publications.first().m_records.first().m_image.toImage().pixel(0, 0), qRgb(0, 0, 255));
  QCOMPARE(editor.document()->toPlainText(), source);
  QCOMPARE(editor.document()->availableUndoSteps(), undoSteps);
}

void TestInteractivePreview::testCustomFactoryOverridesBuiltin() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_table));
  QVERIFY(singlePreviewWidget(editor));

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 1));
  QTest::qWait(50);
  QCoreApplication::processEvents();

  auto widget = qobject_cast<RecordingPreviewWidget *>(singlePreviewWidget(editor));
  QVERIFY(widget);
  QCOMPARE(widget->m_preview->type(), PreviewElementType::Table);
}

void TestInteractivePreview::testMultiTypeFactory() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Image, PreviewElementType::Code,
                                              PreviewElementType::Math, PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 1));

  setTextAndSettle(editor, QStringLiteral("![a](b.png)\n\n```cpp\nint a;\n```\n\n$$\nx\n$$\n\n") +
                               QLatin1String(c_table));

  QSet<int> types;
  const auto widgets = previewWidgets(editor);
  for (auto widget : widgets) {
    auto recording = qobject_cast<RecordingPreviewWidget *>(widget);
    QVERIFY(recording);
    types.insert(static_cast<int>(recording->m_preview->type()));
  }

  QCOMPARE(widgets.size(), 4);
  QCOMPARE(types.size(), 4);
}

void TestInteractivePreview::testFactoryPriorityAndOrder() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto low = new RecordingPreviewFactory({PreviewElementType::Table});
  auto high = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(low, 1));
  QVERIFY(editor.registerPreviewWidgetFactory(high, 5));

  setTextAndSettle(editor, QLatin1String(c_table));

  QCOMPARE(high->m_widgets.size(), 1);
  QCOMPARE(low->m_createCount, 0);

  // Same priority: registration order decides.
  auto firstOfTwo = new RecordingPreviewFactory({PreviewElementType::Table});
  auto secondOfTwo = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(firstOfTwo, 9));
  QVERIFY(editor.registerPreviewWidgetFactory(secondOfTwo, 9));
  QTest::qWait(50);
  QCoreApplication::processEvents();

  QCOMPARE(firstOfTwo->m_widgets.size(), 1);
  QCOMPARE(secondOfTwo->m_createCount, 0);
}

void TestInteractivePreview::testDecliningFactoryFallsThrough() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto declining = new RecordingPreviewFactory({PreviewElementType::Table});
  declining->m_decline = true;
  QVERIFY(editor.registerPreviewWidgetFactory(declining, 5));

  setTextAndSettle(editor, QLatin1String(c_table));

  QVERIFY(declining->m_createCount > 0);
  QVERIFY(declining->m_widgets.isEmpty());
  // The host asks what a factory claims before it ever builds a widget, so a
  // declining factory is still consulted.
  QVERIFY(declining->m_supportedTypesCount > 0);
  // The built-in renderer took over.
  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  QVERIFY(!qobject_cast<RecordingPreviewWidget *>(widget));
}

void TestInteractivePreview::testRefusingWidgetFallsThrough() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto refusing = new RecordingPreviewFactory({PreviewElementType::Table});
  refusing->m_refuseSetPreview = true;
  QVERIFY(editor.registerPreviewWidgetFactory(refusing, 5));

  setTextAndSettle(editor, QLatin1String(c_table));

  QVERIFY(refusing->m_createCount > 0);
  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  QVERIFY(!qobject_cast<RecordingPreviewWidget *>(widget));
}

void TestInteractivePreview::testRegistrationValidation() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  QVERIFY(!editor.registerPreviewWidgetFactory(nullptr, 0));

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 1));
  // Duplicate registration is rejected and does not take ownership again.
  QVERIFY(!editor.registerPreviewWidgetFactory(factory, 2));

  QVERIFY(!editor.unregisterPreviewWidgetFactory(nullptr));
}

void TestInteractivePreview::testUnregisterRestoresFallback() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QLatin1String(c_table));
  QVERIFY(qobject_cast<RecordingPreviewWidget *>(singlePreviewWidget(editor)));

  QVERIFY(editor.unregisterPreviewWidgetFactory(factory));
  QTest::qWait(50);
  QCoreApplication::processEvents();

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  QVERIFY(!qobject_cast<RecordingPreviewWidget *>(widget));
}

void TestInteractivePreview::testUnregisterDestroysFactory() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QPointer<RecordingPreviewFactory> guard(factory);
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  QCOMPARE(factory->parent(),
           editor.findChild<QObject *>(QStringLiteral("vte_interactive_preview_host")));

  QVERIFY(editor.unregisterPreviewWidgetFactory(factory));
  // Unregistering twice is refused.
  QTest::qWait(50);
  QCoreApplication::processEvents();
  QVERIFY(guard.isNull());
}

void TestInteractivePreview::testEditorDestructionDestroysFactory() {
  QPointer<RecordingPreviewFactory> guard;
  {
    VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
    auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
    guard = factory;
    QVERIFY(editor.registerPreviewWidgetFactory(factory, 1));
    setTextAndSettle(editor, QLatin1String(c_table));
    QVERIFY(!guard.isNull());
  }

  QCoreApplication::processEvents();
  QVERIFY(guard.isNull());
}

void TestInteractivePreview::testIdentityReuseOnUnrelatedEdit() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));

  setTextAndSettle(editor, QLatin1String(c_table) + QStringLiteral("\ntail\n"));
  QCOMPARE(factory->m_widgets.size(), 1);
  auto widget = factory->m_widgets.first();
  const int firstSetCount = widget->m_setPreviewCount;

  // Append unrelated text: the same widget must be updated in place.
  QTextCursor cursor(editor.document());
  cursor.movePosition(QTextCursor::End);
  cursor.insertText(QStringLiteral("more text\n"));
  settle(editor);

  QCOMPARE(factory->m_widgets.size(), 1);
  QVERIFY(widget->m_setPreviewCount > firstSetCount);
  QCOMPARE(singlePreviewWidget(editor), static_cast<PreviewWidget *>(widget));
}

// ---------------------------------------------------------------------------
// Replacement
// ---------------------------------------------------------------------------

void TestInteractivePreview::testReplacementAccepted() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QLatin1String(c_table));

  QCOMPARE(factory->m_widgets.size(), 1);
  auto widget = factory->m_widgets.first();
  widget->previewContext()->requestSourceReplacement(
      QStringLiteral("| h1 | h2 |\n| --- | --- |\n| z | b |"));

  QCOMPARE(widget->m_resultCount, 1);
  QCOMPARE(widget->m_lastResult.status(), PreviewReplacementResult::Accepted);
  QVERIFY(widget->m_lastResult.isAccepted());
  QVERIFY(editor.document()->toPlainText().contains(QStringLiteral("| z | b |")));
}

void TestInteractivePreview::testReplacementIsOneUndoStep() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QLatin1String(c_table));

  const QString before = editor.document()->toPlainText();
  auto widget = factory->m_widgets.first();
  widget->previewContext()->requestSourceReplacement(
      QStringLiteral("| h1 | h2 |\n| --- | --- |\n| z | b |"));
  QVERIFY(widget->m_lastResult.isAccepted());
  QVERIFY(editor.document()->toPlainText() != before);

  editor.document()->undo();
  QCOMPARE(editor.document()->toPlainText(), before);

  editor.document()->redo();
  QVERIFY(editor.document()->toPlainText().contains(QStringLiteral("| z | b |")));
}

void TestInteractivePreview::testReplacementRejectedWhenReadOnly() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QLatin1String(c_table));

  const QString before = editor.document()->toPlainText();
  editor.getTextEdit()->setReadOnly(true);

  auto widget = factory->m_widgets.first();
  widget->previewContext()->requestSourceReplacement(
      QStringLiteral("| h1 | h2 |\n| --- | --- |\n| z | b |"));

  QCOMPARE(widget->m_lastResult.status(), PreviewReplacementResult::ReadOnly);
  QCOMPARE(editor.document()->toPlainText(), before);
}

void TestInteractivePreview::testReplacementRejectedOnStaleSnapshot() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QLatin1String(c_table));

  auto widget = factory->m_widgets.first();
  auto context = widget->previewContext();
  auto stale = context->preview();

  // Produce a newer accepted generation.
  QTextCursor cursor(editor.document());
  cursor.movePosition(QTextCursor::End);
  cursor.insertText(QStringLiteral("\ntail\n"));
  settle(editor);

  QVERIFY(context->preview()->revision() != stale->revision());

  // Ask the host directly with the superseded revision.
  QSignalSpy spy(context, &PreviewWidgetContext::replacementFinished);
  emit context->sourceReplacementRequested(context->identity(), stale->revision(),
                                           stale->sourceMarkdown(),
                                           QStringLiteral("| h1 | h2 |\n| --- | --- |\n| z | b |"));
  QCOMPARE(spy.count(), 1);
  QCOMPARE(widget->m_lastResult.status(), PreviewReplacementResult::StaleSnapshot);
}

void TestInteractivePreview::testReplacementRejectedOnTypeMismatch() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QLatin1String(c_table));

  const QString before = editor.document()->toPlainText();
  auto widget = factory->m_widgets.first();
  widget->previewContext()->requestSourceReplacement(QStringLiteral("```cpp\nint a;\n```"));

  QCOMPARE(widget->m_lastResult.status(), PreviewReplacementResult::TypeMismatch);
  QCOMPARE(editor.document()->toPlainText(), before);
}

void TestInteractivePreview::testReplacementRejectedOnElementCountMismatch() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QLatin1String(c_table));

  const QString before = editor.document()->toPlainText();
  auto widget = factory->m_widgets.first();

  // Two tables.
  widget->previewContext()->requestSourceReplacement(QLatin1String(c_table) + QStringLiteral("\n") +
                                                     QLatin1String(c_table));
  QCOMPARE(widget->m_lastResult.status(), PreviewReplacementResult::ElementCountMismatch);

  // Unrelated content outside the table.
  widget->previewContext()->requestSourceReplacement(
      QStringLiteral("| h1 | h2 |\n| --- | --- |\n| a | b |\n\nunrelated"));
  QCOMPARE(widget->m_lastResult.status(), PreviewReplacementResult::ElementCountMismatch);

  // Not parseable as any element.
  widget->previewContext()->requestSourceReplacement(QStringLiteral("just text"));
  QCOMPARE(widget->m_lastResult.status(), PreviewReplacementResult::ElementCountMismatch);

  QCOMPARE(editor.document()->toPlainText(), before);
}

void TestInteractivePreview::testReplacementAcceptedAfterUnrelatedEdit() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QLatin1String(c_table) + QStringLiteral("\ntail\n"));

  auto widget = factory->m_widgets.first();

  // An edit elsewhere bumps the document revision but the anchored source is
  // still identical, so the request must be accepted.
  QTextCursor cursor(editor.document());
  cursor.movePosition(QTextCursor::End);
  cursor.insertText(QStringLiteral("appended\n"));
  settle(editor);

  widget->previewContext()->requestSourceReplacement(
      QStringLiteral("| h1 | h2 |\n| --- | --- |\n| z | b |"));
  QCOMPARE(widget->m_lastResult.status(), PreviewReplacementResult::Accepted);
  QVERIFY(editor.document()->toPlainText().contains(QStringLiteral("| z | b |")));
  QVERIFY(editor.document()->toPlainText().contains(QStringLiteral("appended")));
}

void TestInteractivePreview::testReplacementPreservesBlockquotePrefix() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QStringLiteral("> | a | b |\n> | --- | --- |\n> | c | d |\n"));

  QCOMPARE(factory->m_widgets.size(), 1);
  auto widget = factory->m_widgets.first();
  QCOMPARE(widget->m_preview->startPos(), 0);
  QVERIFY(widget->m_preview->sourceMarkdown().startsWith(QStringLiteral("> |")));

  // A replacement dropping the prefix no longer covers the whole text as a
  // single table descendant of the original wrapper chain, but a prefixed one
  // is accepted.
  widget->previewContext()->requestSourceReplacement(
      QStringLiteral("> | a | b |\n> | --- | --- |\n> | z | d |"));
  QCOMPARE(widget->m_lastResult.status(), PreviewReplacementResult::Accepted);
  QVERIFY(editor.document()->toPlainText().contains(QStringLiteral("> | z | d |")));
}

void TestInteractivePreview::testTableEditCommitsCanonicalMarkdown() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_table));

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);
  auto table = sheetTable(sheet);
  QVERIFY(table);
  QCOMPARE(table->rows(), 2);
  QCOMPARE(table->columns(), 2);
  QCOMPARE(sheetCell(sheet, 0, 0), QStringLiteral("h1"));
  QCOMPARE(sheetCell(sheet, 1, 1), QStringLiteral("b"));

  // A no-op edit changes nothing: the flush compares what the document would
  // serialize to, so retyping the same value never reaches the document.
  const QString before = editor.document()->toPlainText();
  editCell(sheet, 1, 1, QStringLiteral("b"));
  flushSheet(sheet);
  QCOMPARE(editor.document()->toPlainText(), before);

  // A real edit is written back in canonical form.
  editCell(sheet, 1, 1, QStringLiteral("changed"));
  flushSheet(sheet);
  const QString after = editor.document()->toPlainText();
  QVERIFY2(after.contains(QStringLiteral("| a | changed |")), qPrintable(after));
  QVERIFY2(after.contains(QStringLiteral("| --- | --- |")), qPrintable(after));
  QVERIFY2(after.contains(QStringLiteral("| h1 | h2 |")), qPrintable(after));
}

void TestInteractivePreview::testEnterInTheLastCellGrowsTheSource() {
  // The unit test's harness answers the replacement itself, so only this
  // target can prove that the *real* host accepts a table which grew: the
  // candidate carries a row the bound snapshot never had, which is exactly
  // what its prefix matching and its anchor retargeting have to tolerate.
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_table));

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);
  QTextTable *table = sheetTable(sheet);
  QVERIFY(table);
  QCOMPARE(table->rows(), 2);

  putCaretIn(sheet, table->rows() - 1, table->columns() - 1);
  QTest::keyClick(sheet, Qt::Key_Return);
  QCoreApplication::processEvents();

  // Leaving the finished cell flushes without waiting for the idle window, so
  // the source has already grown by exactly one body row.
  const QString after = editor.document()->toPlainText();
  QVERIFY2(after.contains(QStringLiteral("| h1 | h2 |\n"
                                         "| --- | --- |\n"
                                         "| a | b |\n"
                                         "|  |  |")),
           qPrintable(after));

  // The replacement was accepted, not rejected into a reset: the sheet keeps
  // its enlarged table and its caret in the new row.
  QCOMPARE(sheetTable(sheet)->rows(), 3);
  QTextTableCell caretCell = sheetTable(sheet)->cellAt(sheet->textCursor().position());
  QVERIFY(caretCell.isValid());
  QCOMPARE(caretCell.row(), 2);
  QCOMPARE(caretCell.column(), 0);

  // And the parse generation which follows re-binds the same widget onto the
  // enlarged snapshot rather than rebuilding the sheet away underneath the
  // caret.
  settle(editor);
  QCOMPARE(singlePreviewWidget(editor), widget);
  QCOMPARE(sheetView(widget), sheet);
  QCOMPARE(sheetTable(sheet)->rows(), 3);
  caretCell = sheetTable(sheet)->cellAt(sheet->textCursor().position());
  QVERIFY(caretCell.isValid());
  QCOMPARE(caretCell.row(), 2);
  QCOMPARE(caretCell.column(), 0);

  // Typing into the new row still commits, which is the proof the anchor was
  // retargeted onto the enlarged table.
  editCell(sheet, 2, 0, QStringLiteral("c"));
  flushSheet(sheet);
  QVERIFY2(editor.document()->toPlainText().contains(QStringLiteral("| c |  |")),
           qPrintable(editor.document()->toPlainText()));
}

void TestInteractivePreview::testAColumnInsertGrowsTheSource() {
  // The unit target's harness accepts a replacement itself; only the real host
  // re-validates the parse, the prefixes, the expected source and the live
  // anchor. A column insert is the widest of those changes - the header and
  // the delimiter row both grow - so it is what proves the retargeting copes
  // with more than an appended row.
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_table));

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);
  QCOMPARE(sheetTable(sheet)->columns(), 2);

  const QString sourceBefore = editor.document()->toPlainText();

  QVERIFY(triggerTableAction(sheet, 1, 1, "InsertColumnRight"));
  flushSheet(sheet);

  const QString after = editor.document()->toPlainText();
  QVERIFY2(after.contains(QStringLiteral("| h1 | h2 |  |\n"
                                         "| --- | --- | --- |\n"
                                         "| a | b |  |")),
           qPrintable(after));

  // Accepted rather than rejected into a reset: the sheet keeps the column and
  // the caret waits in it.
  QCOMPARE(sheetTable(sheet)->columns(), 3);
  const QTextTableCell caretCell = sheetTable(sheet)->cellAt(sheet->textCursor().position());
  QVERIFY(caretCell.isValid());
  QCOMPARE(caretCell.column(), 2);

  settle(editor);
  QCOMPARE(singlePreviewWidget(editor), widget);
  QCOMPARE(sheetView(widget), sheet);

  const QString sourceAfterInsert = editor.document()->toPlainText();

  // Typing into the new column still commits, which is the proof the anchor
  // was retargeted onto the widened table.
  editCell(sheet, 1, 2, QStringLiteral("c"));
  flushSheet(sheet);
  QVERIFY2(editor.document()->toPlainText().contains(QStringLiteral("| a | b | c |")),
           qPrintable(editor.document()->toPlainText()));

  // The inner document has no undo stack of its own, so every commit is one
  // whole-table replacement on the editor's: one undo per operation, and the
  // second one takes the column out again.
  editor.document()->undo();
  settle(editor);
  QCOMPARE(editor.document()->toPlainText(), sourceAfterInsert);

  editor.document()->undo();
  settle(editor);
  QCOMPARE(editor.document()->toPlainText(), sourceBefore);

  // And a structural change which really does move the sheet's geometry is
  // reported to the host, which is what makes it re-reserve the band. A row is
  // what proves the path: a column can leave the height exactly as it was, and
  // the sheet deliberately terminates on an unchanged measurement.
  widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  sheet = sheetView(widget);
  QVERIFY(sheet);
  const int heightBefore = widget->height();
  QSignalSpy geometrySpy(sheet, SIGNAL(preferredGeometryChanged()));
  QVERIFY(geometrySpy.isValid());

  QVERIFY(triggerTableAction(sheet, 1, 1, "InsertRowBelow"));
  flushSheet(sheet);
  settle(editor);

  QVERIFY2(geometrySpy.count() > 0, "the structural change was not re-measured");
  QVERIFY2(singlePreviewWidget(editor)->height() > heightBefore,
           "the band did not grow with the row");
}

void TestInteractivePreview::testAnAlignmentChangeReachesTheDelimiterRow() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_table));

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);

  const QString sourceBefore = editor.document()->toPlainText();

  // Nothing about the cells changes, so the delimiter row is the only thing
  // which can carry this commit at all.
  QVERIFY(triggerTableAction(sheet, 0, 1, "AlignmentRight"));
  flushSheet(sheet);

  const QString after = editor.document()->toPlainText();
  QVERIFY2(after.contains(QStringLiteral("| h1 | h2 |\n"
                                         "| --- | ---: |\n"
                                         "| a | b |")),
           qPrintable(after));

  settle(editor);
  QCOMPARE(singlePreviewWidget(editor), widget);
  QCOMPARE(sheetView(widget), sheet);

  // One undo, and the source is exactly what it was.
  editor.document()->undo();
  settle(editor);
  QCOMPARE(editor.document()->toPlainText(), sourceBefore);
}

void TestInteractivePreview::testPaddedSourceIsOnlyRewrittenOnARealEdit() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  // A padded source is not the canonical form any more, so it is the case
  // where a no-op flush could most easily rewrite the document for nothing.
  setTextAndSettle(editor, QStringLiteral("| h1  | h2      |\n"
                                          "| --- | ------- |\n"
                                          "| a   | b       |\n"));

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);
  QVERIFY(sheetTable(sheet));

  // Retyping the same value leaves the padded source exactly as it was: the
  // baseline is the source's own canonical form, not its literal text.
  const QString before = editor.document()->toPlainText();
  editCell(sheet, 1, 1, QStringLiteral("b"));
  flushSheet(sheet);
  QCOMPARE(editor.document()->toPlainText(), before);

  // A real edit rewrites the whole table compactly, padding and all.
  editCell(sheet, 1, 1, QStringLiteral("changed"));
  flushSheet(sheet);
  const QString after = editor.document()->toPlainText();
  QVERIFY2(after.contains(QStringLiteral("| h1 | h2 |\n"
                                         "| --- | --- |\n"
                                         "| a | changed |")),
           qPrintable(after));

  // And the parse echo of that rewrite is itself a no-op: the sheet does not
  // rewrite the document a second time.
  settle(editor);
  const QString settled = editor.document()->toPlainText();
  flushSheet(sheet);
  QCOMPARE(editor.document()->toPlainText(), settled);
}

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

void TestInteractivePreview::testSourceBitDisablesTablePreview() {
  auto config = makeConfig();
  config->m_inplacePreviewSources = MarkdownEditorConfig::ImageLink |
                                    MarkdownEditorConfig::CodeBlock | MarkdownEditorConfig::Math;

  VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_table));
  QVERIFY(previewWidgets(editor).isEmpty());

  // Turning the bit on at runtime brings the sheet back.
  auto enabled = makeConfig();
  enabled->m_inplacePreviewSources = MarkdownEditorConfig::Table;
  editor.setConfig(enabled);
  settle(editor);
  QVERIFY(singlePreviewWidget(editor));
}

void TestInteractivePreview::testGlobalDisableRemovesWidgets() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_table));
  QVERIFY(singlePreviewWidget(editor));

  editor.setInplacePreviewEnabled(false);
  QTest::qWait(50);
  QCoreApplication::processEvents();
  QVERIFY(previewWidgets(editor).isEmpty());

  editor.setInplacePreviewEnabled(true);
  QTest::qWait(50);
  QCoreApplication::processEvents();
  QVERIFY(singlePreviewWidget(editor));
}

void TestInteractivePreview::testDuplicateTablesGetDistinctIdentities() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QLatin1String(c_table) + QStringLiteral("\n") + QLatin1String(c_table));

  QCOMPARE(factory->m_widgets.size(), 2);
  const auto first = factory->m_widgets[0]->previewContext();
  const auto second = factory->m_widgets[1]->previewContext();
  QVERIFY(first->identity() != second->identity());
  QVERIFY(first->preview()->startPos() != second->preview()->startPos());
}

// A rebind that does not change what an element renders must not invalidate
// its cached preferred size.
//
// Every live element is rebound on every parse generation, i.e. on every
// keystroke anywhere in the note, and measuring a realized table sheet lays its
// whole QTextDocument out. Without this, typing one character in a paragraph
// re-measured every table on screen.
void TestInteractivePreview::testAnUnchangedRebindDoesNotRemeasure() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QStringLiteral("prose\n\n") + QLatin1String(c_table));

  auto host = previewHost(editor);
  QVERIFY(host);
  QVERIFY(singlePreviewWidget(editor));

  auto measurements = [host]() { return host->property("vte_preview_measurements").toInt(); };
  // Rebinds, i.e. how many times updateItem() bound a snapshot to a live item.
  // This is the precondition of the whole test: without it, "the count did not
  // rise" would hold for the trivial reason that nothing reached the host.
  // reconcileDeliveries() is NOT this - it counts rebuilds from factory and
  // type changes, and a plain text edit produces none.
  auto binds = [host]() { return host->property("vte_preview_previews_bound").toInt(); };

  // Settle once more so the initial measurement is definitely behind us.
  settle(editor);
  const int before = measurements();
  const int bindsBefore = binds();
  QVERIFY2(before > 0, "nothing was ever measured, so the counter proves nothing");

  // Type in the prose, far from the table. The table's own source is
  // untouched, so its rendering - and therefore its size - cannot have changed.
  for (int i = 0; i < 5; ++i) {
    QTextCursor cursor(editor.document());
    cursor.setPosition(QStringLiteral("prose").size());
    cursor.insertText(QStringLiteral("x"));
    settle(editor);
  }

  // The edits really did rebind the item - otherwise the measurement count
  // below would be unchanged for the trivial reason that nothing happened.
  QVERIFY2(binds() > bindsBefore, "the edits rebound nothing, so the test proves nothing");
  QCOMPARE(measurements(), before);
}

// The other direction, which is the one that would corrupt the layout if the
// cache were too eager: editing the table's OWN source must re-measure it.
void TestInteractivePreview::testEditingTheTableDoesRemeasure() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QStringLiteral("prose\n\n") + QLatin1String(c_table));

  auto host = previewHost(editor);
  QVERIFY(host);
  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);

  auto measurements = [host]() { return host->property("vte_preview_measurements").toInt(); };

  settle(editor);
  const int before = measurements();
  const int heightBefore = widget->height();

  // Append two rows to the table itself. The sheet grows, so a stale
  // measurement would leave the reserved band too short and every following
  // block overlapping it.
  QTextCursor cursor(editor.document());
  cursor.movePosition(QTextCursor::End);
  cursor.insertText(QStringLiteral("| c | d |\n| e | f |\n"));
  settle(editor);

  QVERIFY2(measurements() > before, "a table which grew was not re-measured");

  // And the new size actually reached the widget.
  auto grown = singlePreviewWidget(editor);
  QVERIFY(grown);
  QTRY_VERIFY_WITH_TIMEOUT(grown->height() > heightBefore, 5000);
}

void TestInteractivePreview::testWidgetGeometryFollowsScrolling() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));

  QString text;
  for (int i = 0; i < 80; ++i) {
    text += QStringLiteral("filler line %1\n").arg(i);
  }
  text += QStringLiteral("\n");
  text += QLatin1String(c_table);

  editor.resize(600, 300);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  setTextAndSettle(editor, text);

  QVERIFY2(factory->m_widgets.size() == 1, qPrintable(QStringLiteral("created=%1 live=%2")
                                                          .arg(factory->m_widgets.size())
                                                          .arg(previewWidgets(editor).size())));
  auto widget = factory->m_widgets.first();
  auto vbar = editor.getTextEdit()->verticalScrollBar();
  QVERIFY(vbar->maximum() > 0);

  // Both sample points keep the preview ON SCREEN, deliberately.
  //
  // The placement pass only repositions the widgets inside the viewport plus
  // one viewport height of margin; one parked far outside that interval is
  // hidden and its stale viewport coordinates are not maintained, because
  // maintaining them is exactly the O(N)-per-scroll-tick cost that was
  // removed. What has to hold is that a VISIBLE widget tracks the scroll.
  vbar->setValue(vbar->maximum());
  QCoreApplication::processEvents();
  QVERIFY2(widget->isVisible(), "the preview is not on screen at the bottom of the document");
  const int bottomY = widget->y();

  vbar->setValue(qMax(vbar->minimum(), vbar->maximum() - 40));
  QCoreApplication::processEvents();
  QVERIFY2(widget->isVisible(), "the preview left the screen after a 40 px scroll");
  // Scrolling up moves the content down, so the widget's viewport y grows.
  QVERIFY2(widget->y() > bottomY, "the widget did not follow the scroll");

  // The document rect stays stable while only the viewport mapping moves.
  QVERIFY(!widget->previewContext()->assignedPreviewRect().isNull());
  QVERIFY(widget->isVisible());
}

// ---------------------------------------------------------------------------
// Regressions
// ---------------------------------------------------------------------------

void TestInteractivePreview::testReplacementRejectedOnChangedContainerChain() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QStringLiteral("> | a | b |\n> | --- | --- |\n> | c | d |\n"));

  QCOMPARE(factory->m_widgets.size(), 1);
  auto widget = factory->m_widgets.first();
  const QString before = editor.document()->toPlainText();

  // Dropping the block quote would lift the table out of its container.
  widget->previewContext()->requestSourceReplacement(
      QStringLiteral("| a | b |\n| --- | --- |\n| z | d |"));
  QVERIFY(!widget->m_lastResult.isAccepted());
  QCOMPARE(editor.document()->toPlainText(), before);

  // Deepening the block quote is a structural change too.
  widget->previewContext()->requestSourceReplacement(
      QStringLiteral(">> | a | b |\n>> | --- | --- |\n>> | z | d |"));
  QVERIFY(!widget->m_lastResult.isAccepted());
  QCOMPARE(editor.document()->toPlainText(), before);

  // Turning it into a list item is rejected as well.
  widget->previewContext()->requestSourceReplacement(
      QStringLiteral("- | a | b |\n  | --- | --- |\n  | z | d |"));
  QVERIFY(!widget->m_lastResult.isAccepted());
  QCOMPARE(editor.document()->toPlainText(), before);
}

void TestInteractivePreview::testReplacementRejectedWhenSplittingTrailingText() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Image});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QStringLiteral("lead ![a](b.png) trail\n"));

  QCOMPARE(factory->m_widgets.size(), 1);
  auto widget = factory->m_widgets.first();
  const QString before = editor.document()->toPlainText();

  // A multi-line replacement would push " trail" into a new block.
  widget->previewContext()->requestSourceReplacement(QStringLiteral("![a](b.png)\n![c](d.png)"));
  QVERIFY(!widget->m_lastResult.isAccepted());
  QCOMPARE(editor.document()->toPlainText(), before);

  // A single-line replacement is fine.
  widget->previewContext()->requestSourceReplacement(QStringLiteral("![c](d.png)"));
  QCOMPARE(widget->m_lastResult.status(), PreviewReplacementResult::Accepted);
  QVERIFY(editor.document()->toPlainText().contains(QStringLiteral("lead ![c](d.png) trail")));
}

void TestInteractivePreview::testSourceMismatchDoesNotRestoreStaleValues() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_table));

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);
  QVERIFY(!sheet->isReadOnly());

  // Change the source without letting a new snapshot be published.
  QTextCursor cursor(editor.document());
  cursor.setPosition(3);
  cursor.insertText(QStringLiteral("X"));

  editCell(sheet, 1, 1, QStringLiteral("edited"));
  flushSheet(sheet);

  // The live source no longer matches, so the widget must stop presenting the
  // superseded snapshot as the truth instead of restoring its old values.
  QVERIFY(sheet->isReadOnly());
  QCOMPARE(sheetCell(sheet, 1, 1), QStringLiteral("edited"));
  QVERIFY(editor.document()->toPlainText().contains(QStringLiteral("| hX1 | h2 |")));

  // The authoritative snapshot re-enables editing.
  settle(editor);
  auto refreshed = singlePreviewWidget(editor);
  QVERIFY(refreshed);
  QVERIFY(!sheetView(refreshed)->isReadOnly());
}

void TestInteractivePreview::testFactoryUnregisteringItselfFromCallback() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  int createCount = 0;
  auto suicidal = new RecordingPreviewFactory({PreviewElementType::Table});
  suicidal->m_createCountSink = &createCount;
  QPointer<RecordingPreviewFactory> guard(suicidal);
  QVERIFY(editor.registerPreviewWidgetFactory(suicidal, 5));
  suicidal->m_unregisterSelfIn = &editor;

  setTextAndSettle(editor, QLatin1String(c_table));

  // Unregistering from inside a callback destroys the factory without ever
  // reaching createWidget() on the now inactive instance.
  QVERIFY(guard.isNull());
  QVERIFY2(createCount == 0, qPrintable(QStringLiteral("create=%1").arg(createCount)));

  // The host fell through to the built-in renderer.
  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  QVERIFY(!qobject_cast<RecordingPreviewWidget *>(widget));
}

void TestInteractivePreview::testReentrantRegistrationRejected() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  factory->m_registerReentrantlyIn = &editor;

  setTextAndSettle(editor, QLatin1String(c_table));

  QVERIFY(factory->m_createCount > 0);
  QVERIFY(!factory->m_reentrantRegistrationAccepted);
  QVERIFY(qobject_cast<RecordingPreviewWidget *>(singlePreviewWidget(editor)));
}

void TestInteractivePreview::testEditorDestructionDestroysWidgetsAndContexts() {
  QPointer<PreviewWidget> widgetGuard;
  QPointer<PreviewWidgetContext> contextGuard;
  {
    VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
    setTextAndSettle(editor, QLatin1String(c_table));

    auto widget = singlePreviewWidget(editor);
    QVERIFY(widget);
    widgetGuard = widget;
    contextGuard = widget->previewContext();
    QVERIFY(!contextGuard.isNull());
  }

  // No event loop turn needed: nothing is left unowned behind the editor.
  QVERIFY(widgetGuard.isNull());
  QVERIFY(contextGuard.isNull());
}

void TestInteractivePreview::testWrappingWidgetGeometryIsStable() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Image});
  factory->m_wrapping = true;
  factory->m_hint = QSize(400, 40);
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));

  editor.resize(500, 400);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  // An inline image whose source span is much narrower than its size hint.
  setTextAndSettle(editor, QStringLiteral("lead ![a](b.png) trail\n"));

  QCOMPARE(factory->m_widgets.size(), 1);
  auto widget = factory->m_widgets.first();
  const QRectF assigned = widget->previewContext()->assignedPreviewRect();
  QVERIFY(!assigned.isNull());

  // The reserved height honors the width the widget is actually given.
  QCOMPARE(qRound(assigned.height()), widget->heightForWidth(qRound(assigned.width())));
  QCOMPARE(widget->height(), qRound(assigned.height()));

  // Applying the assigned geometry must not feed back into the measurement.
  QTest::qWait(200);
  QCoreApplication::processEvents();
  QCOMPARE(widget->previewContext()->assignedPreviewRect(), assigned);
}

void TestInteractivePreview::testEditorDestructionDestroysPendingRemovals() {
  QPointer<PreviewWidget> widgetGuard;
  QPointer<PreviewWidgetContext> contextGuard;
  {
    VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
    setTextAndSettle(editor, QLatin1String(c_table));

    auto widget = singlePreviewWidget(editor);
    QVERIFY(widget);
    widgetGuard = widget;
    contextGuard = widget->previewContext();

    // Remove the table so the item is queued for deferred deletion, and do not
    // let the event loop deliver it.
    QTextCursor cursor(editor.document());
    cursor.select(QTextCursor::Document);
    cursor.insertText(QStringLiteral("plain text\n"));
    editor.getHighlighter()->updateHighlight();
    QTRY_VERIFY(widgetGuard.isNull() || previewWidgets(editor).isEmpty());
  }

  // Nothing survives the editor, even when its deferred deletion never ran.
  QVERIFY(widgetGuard.isNull());
  QVERIFY(contextGuard.isNull());
}

void TestInteractivePreview::testWrappedInlineSourceMeasuredAtAssignedWidth() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Image});
  factory->m_wrapping = true;
  factory->m_hint = QSize(600, 60);
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));

  editor.resize(320, 400);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));

  // A long inline image whose own syntax wraps over several visual lines.
  const QString alt = QString(160, QLatin1Char('w'));
  setTextAndSettle(editor, QStringLiteral("lead ![%1](b.png) trail\n").arg(alt));

  QCOMPARE(factory->m_widgets.size(), 1);
  auto widget = factory->m_widgets.first();
  const QRectF assigned = widget->previewContext()->assignedPreviewRect();
  QVERIFY(!assigned.isNull());
  QVERIFY(assigned.width() > 0);

  // The reserved height matches the width the widget is actually given, even
  // though the source spans several visual lines.
  QCOMPARE(qRound(assigned.height()), widget->heightForWidth(qRound(assigned.width())));
  QCOMPARE(widget->width(), qRound(assigned.width()));
  QCOMPARE(widget->height(), qRound(assigned.height()));

  QTest::qWait(200);
  QCoreApplication::processEvents();
  QCOMPARE(widget->previewContext()->assignedPreviewRect(), assigned);
}

void TestInteractivePreview::testReplacementOfLaterInlineElement() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Image});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QStringLiteral("![first](a.png) ![second](b.png)\n"));

  QCOMPARE(factory->m_widgets.size(), 2);

  // Find the widget bound to the second image.
  RecordingPreviewWidget *second = nullptr;
  for (auto widget : factory->m_widgets) {
    if (widget->m_preview && widget->m_preview->startPos() > 0) {
      second = widget;
    }
  }
  QVERIFY(second);

  // Its probe carries the preceding image as line prefix; that must not make
  // the candidate ambiguous.
  second->previewContext()->requestSourceReplacement(QStringLiteral("![changed](c.png)"));
  QCOMPARE(second->m_lastResult.status(), PreviewReplacementResult::Accepted);
  QCOMPARE(editor.document()->toPlainText(), QStringLiteral("![first](a.png) ![changed](c.png)\n"));
}

void TestInteractivePreview::testWidgetDestroyingItselfOnUpdateFallsBack() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QLatin1String(c_table) + QStringLiteral("\ntail\n"));

  auto widget = qobject_cast<RecordingPreviewWidget *>(singlePreviewWidget(editor));
  QVERIFY(widget);
  const int createdBefore = factory->m_createCount;

  // Arm the widget so the next update destroys it from inside setPreview().
  widget->m_setPreviewCount = 1;
  widget->m_selfDestructOnUpdate = true;

  QTextCursor cursor(editor.document());
  cursor.movePosition(QTextCursor::End);
  cursor.insertText(QStringLiteral("appended\n"));
  settle(editor);

  // The host noticed and rebuilt through the factory chain instead of leaving
  // a dead entry behind.
  QVERIFY(factory->m_createCount > createdBefore);
  auto rebuilt = singlePreviewWidget(editor);
  QVERIFY(rebuilt);
  QVERIFY(rebuilt->previewContext());
  QCOMPARE(rebuilt->previewContext()->preview()->type(), PreviewElementType::Table);
}

void TestInteractivePreview::testCommitKeepsTheSameWidget() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QLatin1String(c_table) + QStringLiteral("\ntail\n"));

  auto widget = qobject_cast<RecordingPreviewWidget *>(singlePreviewWidget(editor));
  QVERIFY(widget);
  const quint64 identity = widget->previewContext()->identity();
  const int createdBefore = factory->m_createCount;

  widget->previewContext()->requestSourceReplacement(
      QStringLiteral("| h1 | h2 |\n| --- | --- |\n| z | b |"));
  QCOMPARE(widget->m_lastResult.status(), PreviewReplacementResult::Accepted);

  // The anchor was retargeted onto the replacement, so the reservation is not
  // dropped and the widget survives the commit.
  QCoreApplication::processEvents();
  QCOMPARE(singlePreviewWidget(editor), static_cast<PreviewWidget *>(widget));
  QVERIFY(!widget->previewContext()->assignedPreviewRect().isNull());

  settle(editor);
  QCOMPARE(singlePreviewWidget(editor), static_cast<PreviewWidget *>(widget));
  QCOMPARE(widget->previewContext()->identity(), identity);
  QCOMPARE(factory->m_createCount, createdBefore);
}

void TestInteractivePreview::testConfigChangeKeepsLiveAnchors() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QStringLiteral("head\n\n") + QLatin1String(c_table));

  auto widget = qobject_cast<RecordingPreviewWidget *>(singlePreviewWidget(editor));
  QVERIFY(widget);
  const int anchoredStart = widget->m_preview->startPos();

  // Edit before the table without letting a new parse generation land, then
  // force a rebuild through a source-bit change.
  QTextCursor cursor(editor.document());
  cursor.setPosition(0);
  cursor.insertText(QStringLiteral("prefix "));

  auto config = makeConfig();
  config->m_inplacePreviewSources = MarkdownEditorConfig::Table | MarkdownEditorConfig::ImageLink;
  editor.setConfig(config);
  QTest::qWait(50);
  QCoreApplication::processEvents();

  // The rebuilt preview must follow the edit, not fall back to the superseded
  // parse position.
  auto rebuilt = singlePreviewWidget(editor);
  QVERIFY(rebuilt);
  const QString anchored = editor.document()->toPlainText().mid(anchoredStart + 7, 4);
  QCOMPARE(anchored, QStringLiteral("| h1"));

  // A commit still resolves against the live source.
  auto recording = qobject_cast<RecordingPreviewWidget *>(rebuilt);
  QVERIFY(recording);
  recording->previewContext()->requestSourceReplacement(
      QStringLiteral("| h1 | h2 |\n| --- | --- |\n| z | b |"));
  QCOMPARE(recording->m_lastResult.status(), PreviewReplacementResult::Accepted);
  QVERIFY(editor.document()->toPlainText().startsWith(QStringLiteral("prefix head")));
}

void TestInteractivePreview::testReplacementRejectsExoticLineSeparators() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QLatin1String(c_table));

  auto widget = factory->m_widgets.first();
  const QString before = editor.document()->toPlainText();

  // QTextCursor::insertText() would start a new block on each of these while
  // cmark's line table only splits on '\n'.
  const QVector<QChar> separators{QChar(QLatin1Char('\r')), QChar(0x2028), QChar(0x2029)};
  for (const auto &separator : separators) {
    widget->previewContext()->requestSourceReplacement(QStringLiteral("| h1 | h2 |") + separator +
                                                       QStringLiteral("| --- | --- |") + separator +
                                                       QStringLiteral("| z | b |"));
    QCOMPARE(widget->m_lastResult.status(), PreviewReplacementResult::ParseFailure);
    QCOMPARE(editor.document()->toPlainText(), before);
  }
}

void TestInteractivePreview::testOversizedTableFallsBackToSource() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  // A QTextTable is not virtualized and relays the whole table out on every
  // keystroke, so the cell bound is a latency bound. Past it the raw Markdown
  // stays as the only rendering.
  QString text = QStringLiteral("| a | b | c | d | e |\n| --- | --- | --- | --- | --- |\n");
  for (int i = 0; i < 200; ++i) {
    text += QStringLiteral("| r | r | r | r | r |\n");
  }

  setTextAndSettle(editor, text);

  // No sheet is materialized; the raw Markdown stays as the only rendering.
  QVERIFY(previewWidgets(editor).isEmpty());
}

void TestInteractivePreview::testReadOnlyEditorDisablesCellEditing() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.getTextEdit()->setReadOnly(true);
  setTextAndSettle(editor, QLatin1String(c_table));

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);
  // The sheet is presented as a viewer rather than swallowing edits the host
  // would reject at commit time. Read-only still allows the caret, a selection
  // and a copy.
  QVERIFY(sheet->isReadOnly());

  editor.getTextEdit()->setReadOnly(false);
  editor.getHighlighter()->updateHighlight();
  QTest::qWait(50);
  QCoreApplication::processEvents();
  QVERIFY(!sheet->isReadOnly());
}

void TestInteractivePreview::testNoSnapshotWorkWithoutAClaimableFactory() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QStringLiteral("![a](b.png)\n\n```cpp\nint a;\n```\n\n$$\nx\n$$\n"));

  // Only Table has a built-in renderer, so no snapshot is produced for the
  // other types at all and the painted path is untouched.
  QSignalSpy spy(editor.getHighlighter(), &MarkdownHighlighter::previewElementsUpdated);
  editor.getHighlighter()->updateHighlight();
  QTRY_VERIFY(spy.count() > 0);

  const auto previews = spy.last().at(1).value<QVector<QSharedPointer<const Preview>>>();
  QVERIFY(previews.isEmpty());
  QVERIFY(previewWidgets(editor).isEmpty());

  // Registering a renderer makes the snapshots appear without a document edit.
  auto factory = new RecordingPreviewFactory({PreviewElementType::Image});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 1));
  QTest::qWait(50);
  QCoreApplication::processEvents();

  QCOMPARE(previewWidgets(editor).size(), 1);
  QCOMPARE(factory->m_widgets.first()->m_preview->type(), PreviewElementType::Image);
}

// ---------------------------------------------------------------------------
// Regressions
// ---------------------------------------------------------------------------

void TestInteractivePreview::testBackToBackReplacementsAccepted() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QLatin1String(c_table));

  auto widget = factory->m_widgets.first();
  auto context = widget->previewContext();

  context->requestSourceReplacement(QStringLiteral("| h1 | h2 |\n| --- | --- |\n| z | b |"));
  QCOMPARE(widget->m_lastResult.status(), PreviewReplacementResult::Accepted);

  // A second commit before the next parse generation lands. The bound snapshot
  // must describe what the first commit put in the document, otherwise this is
  // rejected as a SourceMismatch and the edit is silently dropped.
  context->requestSourceReplacement(QStringLiteral("| h1 | h2 |\n| --- | --- |\n| z | y |"));
  QCOMPARE(widget->m_lastResult.status(), PreviewReplacementResult::Accepted);
  QVERIFY(editor.document()->toPlainText().contains(QStringLiteral("| z | y |")));

  // And the snapshot the next parse generation delivers still matches.
  settle(editor);
  QCOMPARE(previewWidgets(editor).size(), 1);
}

void TestInteractivePreview::testBackToBackReplacementsAcceptedForNonTable() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  // Rebasing is not a table concern: any application renderer can commit twice
  // inside one parse generation.
  auto factory = new RecordingPreviewFactory({PreviewElementType::Code});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QStringLiteral("```cpp\nint a;\n```\n"));

  QCOMPARE(factory->m_widgets.size(), 1);
  auto context = factory->m_widgets.first()->previewContext();

  context->requestSourceReplacement(QStringLiteral("```cpp\nint b;\n```"));
  QCOMPARE(factory->m_widgets.first()->m_lastResult.status(), PreviewReplacementResult::Accepted);

  context->requestSourceReplacement(QStringLiteral("```cpp\nint c;\n```"));
  QCOMPARE(factory->m_widgets.first()->m_lastResult.status(), PreviewReplacementResult::Accepted);
  QVERIFY(editor.document()->toPlainText().contains(QStringLiteral("int c;")));
}

void TestInteractivePreview::testRebasedSourceSurvivesRebuild() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QLatin1String(c_table));

  const QString committed = QStringLiteral("| h1 | h2 |\n| --- | --- |\n| z | b |");
  factory->m_widgets.first()->previewContext()->requestSourceReplacement(committed);
  QCOMPARE(factory->m_widgets.first()->m_lastResult.status(), PreviewReplacementResult::Accepted);

  // A factory change rebuilds every item by replaying the parse generation,
  // which still holds the pre-commit source, and forces a re-emit of that same
  // generation on top. The binding has to keep describing what the live anchor
  // actually spans. Only the queued rebuild is awaited here: a fresh parse
  // generation would repair the state and mask the defect.
  auto other = new RecordingPreviewFactory({PreviewElementType::Image});
  QVERIFY(editor.registerPreviewWidgetFactory(other, 1));
  QCoreApplication::processEvents();
  QCoreApplication::processEvents();

  QVERIFY(!factory->m_widgets.isEmpty());
  auto rebuilt = factory->m_widgets.last();
  QVERIFY(rebuilt->m_preview);
  QCOMPARE(rebuilt->m_preview->sourceMarkdown(), committed);

  // And a further commit is still accepted against it.
  rebuilt->previewContext()->requestSourceReplacement(
      QStringLiteral("| h1 | h2 |\n| --- | --- |\n| z | y |"));
  QCOMPARE(rebuilt->m_lastResult.status(), PreviewReplacementResult::Accepted);
  QVERIFY(editor.document()->toPlainText().contains(QStringLiteral("| z | y |")));
}

void TestInteractivePreview::testReadOnlyToggleReachesLiveSheets() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_table));

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);
  QVERIFY(!sheet->isReadOnly());

  // QTextEdit::setReadOnly() emits no signal and changes no content, so nothing
  // would republish. The sheet still has to stop offering edits immediately.
  editor.getTextEdit()->setReadOnly(true);
  QVERIFY(sheet->isReadOnly());

  editor.getTextEdit()->setReadOnly(false);
  QVERIFY(!sheet->isReadOnly());
}

void TestInteractivePreview::testRaggedTableIsNotEditable() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  // The body row carries one cell more than the header declares. GFM ignores
  // the excess, so writing the sheet back must not promote it into the header.
  const QString ragged = QStringLiteral("| h1 | h2 |\n| --- | --- |\n| a | b | c |\n");
  setTextAndSettle(editor, ragged);

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);
  auto table = sheetTable(sheet);
  QVERIFY(table);

  // The extra cell stays visible, so nothing is hidden from the user.
  QCOMPARE(table->columns(), 3);

  // But the sheet is a viewer: it cannot be written back without changing what
  // the table renders to.
  QVERIFY(sheet->isReadOnly());

  // Even an edit which bypasses the read-only flag leaves the document
  // untouched, because the flush refuses to serialize a non round-trippable
  // sheet at all.
  const QString before = editor.document()->toPlainText();
  editCell(sheet, 1, 0, QStringLiteral("zz"));
  flushSheet(sheet);
  QCOMPARE(editor.document()->toPlainText(), before);
}

void TestInteractivePreview::testCommitKeepsCellEditorAcrossNextParse() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_table));

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);

  editCell(sheet, 1, 0, QStringLiteral("zz"));
  flushSheet(sheet);
  QVERIFY(editor.document()->toPlainText().contains(QStringLiteral("zz")));

  // Put the caret in another cell, then let the parse generation which merely
  // echoes this sheet's own commit arrive. Rebuilding the document here would
  // destroy the caret the user is typing at.
  putCaretIn(sheet, 1, 1);
  const int caret = sheet->textCursor().position();
  QVERIFY(sheet->textCursor().currentTable());

  settle(editor);

  QCOMPARE(singlePreviewWidget(editor), widget);
  QCOMPARE(sheetView(widget), sheet);
  QCOMPARE(sheet->textCursor().position(), caret);
  QCOMPARE(sheetCell(sheet, 1, 0), QStringLiteral("zz"));
}

void TestInteractivePreview::testTableIsOptInByDefault() {
  // A consumer which never asks for it must not get a preview which can
  // rewrite the document.
  auto textConfig = QSharedPointer<TextEditorConfig>::create();
  auto config = QSharedPointer<MarkdownEditorConfig>::create(textConfig);
  QVERIFY(!(config->m_inplacePreviewSources & MarkdownEditorConfig::Table));

  VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_table));
  QVERIFY(previewWidgets(editor).isEmpty());
}

void TestInteractivePreview::testMultiLineImageIsStandalone() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Image});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));

  // The construct spans two source lines but nothing else shares them, which
  // the painted path classifies as a block image. The widget path has to place
  // it the same way, not as an inline element above the line.
  setTextAndSettle(editor, QStringLiteral("![alt\ntext](img.png)\n"));

  QCOMPARE(factory->m_widgets.size(), 1);
  auto preview = factory->m_widgets.first()->m_preview;
  QVERIFY(preview);
  QCOMPARE(preview->placement(), PreviewPlacement::BlockAfterSource);
}

void TestInteractivePreview::testTableSheetRefitsAfterFontChange() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 400);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  setTextAndSettle(editor, QStringLiteral("| header | header |\n| --- | --- |\n| haha | haha |\n"));

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);
  QVERIFY(sheetTable(sheet));
  QCOMPARE(sheetTable(sheet)->columns(), 2);

  QTest::qWait(50);
  QCoreApplication::processEvents();

  auto fits = [&](const char *p_stage) {
    // Nothing is clipped: the table fits the band it was laid out in, and the
    // band the host reserved is tall enough for the whole document.
    QVERIFY2(tableWidth(sheet) <= sheet->viewport()->width() + 2,
             qPrintable(QStringLiteral("%1: the table is %2 wide inside a %3 viewport")
                            .arg(QLatin1String(p_stage))
                            .arg(tableWidth(sheet))
                            .arg(sheet->viewport()->width())));
    QVERIFY2(sheet->horizontalScrollBar()->maximum() == 0,
             qPrintable(QStringLiteral("%1: the sheet scrolls sideways, so a column is clipped")
                            .arg(QLatin1String(p_stage))));
    QVERIFY2(sheet->verticalScrollBar()->maximum() == 0,
             qPrintable(QStringLiteral("%1: the band is shorter than the sheet needs")
                            .arg(QLatin1String(p_stage))));
  };

  fits("initial");
  if (QTest::currentTestFailed()) {
    return;
  }

  // Growing a cell in the source, one keystroke at a time, is what an actual
  // edit session looks like. The reserved band has to keep up.
  QTextCursor cursor(editor.document());
  cursor.setPosition(editor.document()->toPlainText().indexOf(QStringLiteral("haha")) + 4);
  for (int i = 0; i < 12; ++i) {
    cursor.insertText(QStringLiteral("x"));
    settle(editor);

    fits("while typing");
    if (QTest::currentTestFailed()) {
      return;
    }
  }

  // The editor's font is what the sheet inherits, and an application may apply
  // its theme after the first measurement.
  QFont bigger = editor.getTextEdit()->font();
  bigger.setPointSize(bigger.pointSize() + 8);
  editor.getTextEdit()->setFont(bigger);

  QTest::qWait(100);
  QCoreApplication::processEvents();

  fits("after the font grew");
}

void TestInteractivePreview::testTableSheetFitsWithALargeThemeFont() {
  auto textConfig = QSharedPointer<TextEditorConfig>::create();
  textConfig->m_theme =
      Theme::createThemeFromFile(QStringLiteral(":/vtextedit/editor/data/themes/default.theme"));
  QVERIFY(textConfig->m_theme);

  auto config = QSharedPointer<MarkdownEditorConfig>::create(textConfig);
  config->m_inplacePreviewSources |= MarkdownEditorConfig::Table;
  // After construction: that is where overrideTextStyle() replaces the whole
  // generic text format with the Markdown one.
  config->overrideTextFontFamily(QStringLiteral("Courier New"));
  textConfig->m_theme->editorStyle(Theme::EditorStyle::Text).m_fontPointSize = 20;

  VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 400);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  setTextAndSettle(editor, QStringLiteral("| a | b |\n| --- | --- |\n| hello | hello |\n"));

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);

  QTest::qWait(50);
  QCoreApplication::processEvents();

  // A theme font much larger than the application default is the case which
  // originally under-reserved: the sheet measured itself with the 9pt default
  // while being painted with the theme font, and the shortfall clipped the
  // contents.
  QCOMPARE(sheet->font().pointSize(), 20);

  QVERIFY2(tableWidth(sheet) <= sheet->viewport()->width() + 2,
           qPrintable(QStringLiteral("the table is %1 wide inside a %2 viewport")
                          .arg(tableWidth(sheet))
                          .arg(sheet->viewport()->width())));
  QCOMPARE(sheet->horizontalScrollBar()->maximum(), 0);
  QCOMPARE(sheet->verticalScrollBar()->maximum(), 0);
}

void TestInteractivePreview::testTableSheetUsesTheThemeGenericFont() {
  auto textConfig = QSharedPointer<TextEditorConfig>::create();
  // A private theme instance: the default one is shared process wide.
  textConfig->m_theme =
      Theme::createThemeFromFile(QStringLiteral(":/vtextedit/editor/data/themes/default.theme"));
  QVERIFY(textConfig->m_theme);

  auto config = QSharedPointer<MarkdownEditorConfig>::create(textConfig);
  config->m_inplacePreviewSources |= MarkdownEditorConfig::Table;
  // Applied after construction, which is where overrideTextStyle() replaces the
  // generic text style with the Markdown one. A comma is what discriminates the
  // two candidate rules here: overrideTextFontFamily() writes the application
  // string straight into the single already-resolved family field, so a host
  // which re-splits it on ',' would measure with "Courier New" while the style
  // sheet declares the whole string.
  config->overrideTextFontFamily(QStringLiteral("Courier New, A"));

  VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 400);
  setTextAndSettle(editor, QStringLiteral("| a | b |\n| --- | --- |\n| hello | hello |\n"));

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);

  const auto &generic = editor.theme()->editorStyle(Theme::EditorStyle::Text);
  QCOMPARE(generic.m_fontFamily, QStringLiteral("Courier New, A"));

  // Before the editor is shown its style sheet has not been polished, so
  // VTextEdit::font() is still the application default. The sheet has to take
  // the font from the theme, otherwise the very first measurement - the one
  // the layout reserves space from - is made with the wrong metrics.
  QVERIFY2(sheet->font().family() == generic.m_fontFamily,
           qPrintable(QStringLiteral("sheet font %1 is not the theme's generic font %2")
                          .arg(sheet->font().family(), generic.m_fontFamily)));

  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  QTest::qWait(50);
  QCoreApplication::processEvents();

  QCOMPARE(sheet->font().family(), generic.m_fontFamily);
  QCOMPARE(sheet->font().pointSize(), editor.editorFontPointSize());

  // Zooming re-sizes the editor, and the sheet has to follow it.
  const int before = sheet->font().pointSize();
  editor.zoom(4);
  QTest::qWait(50);
  QCoreApplication::processEvents();

  QCOMPARE(sheet->font().pointSize(), editor.editorFontPointSize());
  QVERIFY2(sheet->font().pointSize() > before,
           qPrintable(QStringLiteral("point size %1 did not grow from %2")
                          .arg(sheet->font().pointSize())
                          .arg(before)));
}

// ---------------------------------------------------------------------------
// Sheet geometry
// ---------------------------------------------------------------------------

namespace {
// TablePreviewWidget::c_widthFraction, which lives in an internal header this
// target deliberately cannot reach. The sheet now spans the whole band: the
// column widths are owned by Qt's table layout, which distributes whatever
// width it is given, so there is no natural width to keep.
const qreal c_expectedWidthFraction = 1.0;

// The reserved band is a qreal rectangle turned into widget geometry with
// toAlignedRect(), which can round outwards by a pixel on either edge.
const int c_widthTolerance = 2;

// The whole width contract in one expression: whatever the contents, the sheet
// spans the text column.
int expectedSheetWidth(qreal p_available, int p_natural) {
  return qRound(qBound(p_available * c_expectedWidthFraction, qreal(p_natural), p_available));
}
} // namespace

void TestInteractivePreview::testTableSheetSpansContentWidth() {
  // Whatever the contents - a table which would be far narrower than the band,
  // and one whose single cell is far wider than it - the sheet is the band.
  const QVector<QString> tables{QStringLiteral("| a | b |\n| --- | --- |\n| c | d |\n"),
                                QStringLiteral("| h |\n| --- |\n| ") +
                                    QString(300, QLatin1Char('x')) + QStringLiteral(" |\n")};

  for (int i = 0; i < tables.size(); ++i) {
    VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
    editor.resize(600, 400);
    editor.show();
    QVERIFY(QTest::qWaitForWindowExposed(&editor));
    setTextAndSettle(editor, tables.at(i));

    auto widget = singlePreviewWidget(editor);
    QVERIFY(widget);
    QVERIFY(widget->previewContext());
    auto sheet = sheetView(widget);
    QVERIFY(sheet);

    const qreal available = widget->previewContext()->availableContentRect().width();
    QVERIFY(available > 0);

    // Width 0 on purpose: the sheet reports no natural width, so the host
    // resolves the band from preferredWidthFraction() alone.
    const int natural = widget->sizeHint().width();
    QCOMPARE(natural, 0);

    const int expected = expectedSheetWidth(available, natural);
    QVERIFY2(qAbs(widget->width() - expected) <= c_widthTolerance,
             qPrintable(QStringLiteral("table %1: sheet width %2 is not the expected %3 "
                                       "(available %4)")
                            .arg(i)
                            .arg(widget->width())
                            .arg(expected)
                            .arg(available)));

    // And the table really occupies that band rather than hugging the margin.
    QVERIFY2(tableWidth(sheet) > 0.9 * sheet->viewport()->width(),
             qPrintable(QStringLiteral("table %1: the table is %2 wide inside a %3 viewport")
                            .arg(i)
                            .arg(tableWidth(sheet))
                            .arg(sheet->viewport()->width())));

    // Even the very wide cell is wrapped into the band rather than clipped.
    QCOMPARE(sheet->horizontalScrollBar()->maximum(), 0);
    QCOMPARE(sheet->verticalScrollBar()->maximum(), 0);
  }
}

void TestInteractivePreview::testClickEditsACellInPlace() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(1100, 500);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));

  setTextAndSettle(editor, QStringLiteral("| Left | Center | Right |\n"
                                          "|:-----|:------:|------:|\n"
                                          "| *italic* | **bold** | `code` |\n"));
  QTest::qWait(50);
  QCoreApplication::processEvents();

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);
  QVERIFY(!sheet->isReadOnly());

  // One click inside the embedded sheet, near the start of the cell's text.
  const QRect cell = sheetCellRect(sheet, 1, 1);
  QVERIFY(cell.isValid());
  const QPoint pos(cell.left() + 2, cell.center().y());
  QTest::mouseClick(sheet->viewport(), Qt::LeftButton, Qt::NoModifier, pos);
  QTest::qWait(50);
  QCoreApplication::processEvents();

  // There is no edit mode and no cell editor: the click put the one caret at
  // the exact character under the pointer.
  const QTextCursor cursor = sheet->textCursor();
  QVERIFY2(cursor.currentTable(), "the click left the caret outside the table");
  const QTextTableCell hit = cursor.currentTable()->cellAt(cursor);
  QCOMPARE(hit.row(), 1);
  QCOMPARE(hit.column(), 1);
  QCOMPARE(sheetCell(sheet, 1, 1), QStringLiteral("**bold**"));

  // Nothing selected, so the value is not sitting there waiting to be wiped by
  // the next keystroke.
  QVERIFY(cursor.selectedText().isEmpty());
  QCOMPARE(cursor.position(), sheet->cursorForPosition(pos).position());
  QVERIFY2(cursor.position() < hit.lastCursorPosition().position(),
           qPrintable(QStringLiteral("the caret went to the end (%1) rather than the click")
                          .arg(cursor.position())));

  // Typing inserts at the caret, and the flush reaches the source.
  QTest::keyClicks(sheet, QStringLiteral("X"));
  QCOMPARE(sheetCell(sheet, 1, 1).size(), QStringLiteral("**bold**").size() + 1);
  flushSheet(sheet);

  QVERIFY2(editor.getTextEdit()->toPlainText().contains(QStringLiteral("bold")),
           "the committed cell lost its value");
  QVERIFY2(editor.getTextEdit()->toPlainText().contains(QLatin1Char('X')),
           "the typed character never reached the source");
}

void TestInteractivePreview::testTableSheetHeightMatchesItsRows() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(420, 600);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));

  // Cells far longer than the column they can be given: the sheet compresses
  // the columns into the text column and wraps what no longer fits, so the
  // rows have to be measured against the widths they actually got.
  setTextAndSettle(
      editor,
      QStringLiteral("| Component | Description | Supported |\n"
                     "|-----------|-------------|:---------:|\n"
                     "| `VTextEdit` | Base edit widget with cursor and selection | Yes |\n"
                     "| `VTextEditor` | Adds syntax highlight, Vi mode and folding | Yes |\n"
                     "| `VMarkdownEditor` | Markdown parsing and in-place preview | Yes |\n"));
  QTest::qWait(50);
  QCoreApplication::processEvents();

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);
  QVERIFY(sheetTable(sheet));
  QCOMPARE(sheetTable(sheet)->rows(), 4);

  qreal shortest = std::numeric_limits<qreal>::max();
  qreal tallest = 0;
  for (qreal height : rowHeights(sheet)) {
    shortest = qMin(shortest, height);
    tallest = qMax(tallest, height);
  }

  // The whole point of the narrow editor: a description cell no longer fits on
  // one line and is shown in full instead of being elided.
  QVERIFY2(
      tallest >= 2 * shortest,
      qPrintable(
          QStringLiteral("nothing wrapped: tallest %1, shortest %2").arg(tallest).arg(shortest)));

  // The band the host reserved is exactly the sheet, and the sheet is exactly
  // the document: no empty strip under the last row, and nothing clipped.
  QCOMPARE(widget->height(), sheet->height());
  QCOMPARE(sheet->verticalScrollBar()->maximum(), 0);
  QVERIFY2(totalRowHeight(sheet) <= sheet->viewport()->height(),
           qPrintable(QStringLiteral("the rows total %1 inside a %2 viewport")
                          .arg(totalRowHeight(sheet))
                          .arg(sheet->viewport()->height())));

  // Given room, the same table stops wrapping and the band shrinks with it.
  const int tallBand = widget->height();
  editor.resize(1100, 600);
  settle(editor);
  QTest::qWait(50);
  QCoreApplication::processEvents();

  qreal wideShortest = std::numeric_limits<qreal>::max();
  qreal wideTallest = 0;
  for (qreal height : rowHeights(sheet)) {
    wideShortest = qMin(wideShortest, height);
    wideTallest = qMax(wideTallest, height);
  }

  QVERIFY2(wideTallest < 2 * wideShortest,
           qPrintable(QStringLiteral("a row still wraps at full width: tallest %1, shortest %2")
                          .arg(wideTallest)
                          .arg(wideShortest)));
  QVERIFY2(
      widget->height() < tallBand,
      qPrintable(
          QStringLiteral("the band did not shrink: %1 vs %2").arg(widget->height()).arg(tallBand)));
  QCOMPARE(sheet->verticalScrollBar()->maximum(), 0);
}

void TestInteractivePreview::testTableSheetKeepsANaturalWidthInsideTheBand() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 400);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  setTextAndSettle(editor,
                   QStringLiteral("| header one | header two |\n| --- | --- |\n"
                                  "| a fairly long cell value | another long cell value |\n"));

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);

  // The band is the width, and the contents follow it: the sheet reports no
  // natural width of its own, so a table whose contents happen to be narrower
  // or wider than the band gets exactly the same treatment.
  for (int width : {600, 900}) {
    editor.resize(width, 400);
    settle(editor);
    QTest::qWait(50);
    QCoreApplication::processEvents();

    const qreal available = widget->previewContext()->availableContentRect().width();
    QVERIFY(available > 0);
    QCOMPARE(widget->sizeHint().width(), 0);
    QVERIFY2(qAbs(widget->width() - qRound(available)) <= c_widthTolerance,
             qPrintable(QStringLiteral("sheet width %1 is not the band %2 at editor width %3")
                            .arg(widget->width())
                            .arg(available)
                            .arg(width)));

    // And the table was laid out for that band rather than clipped inside it.
    QVERIFY2(tableWidth(sheet) <= sheet->viewport()->width() + c_widthTolerance,
             qPrintable(QStringLiteral("the table is %1 wide inside a %2 viewport")
                            .arg(tableWidth(sheet))
                            .arg(sheet->viewport()->width())));
    QCOMPARE(sheet->horizontalScrollBar()->maximum(), 0);
  }
}

void TestInteractivePreview::testInlinePreviewIgnoresTheWidthFraction() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Image});
  factory->m_hint = QSize(40, 20);
  factory->m_widthFraction = c_expectedWidthFraction;
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));

  editor.resize(600, 400);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  setTextAndSettle(editor, QStringLiteral("lead ![a](b.png) trail\n"));

  QCOMPARE(factory->m_widgets.size(), 1);
  auto widget = factory->m_widgets.first();
  QVERIFY(widget->m_preview);
  QCOMPARE(widget->m_preview->placement(), PreviewPlacement::InlineAboveLine);

  // An inline preview is bound to the text span it replaces, whatever fraction
  // it declares. The host restricts the fill by placement rather than by "the
  // span width came back unset", because an inline span whose width could not
  // be resolved reaches the same branch and must not be widened either - that
  // sub-case is prevented by construction, not covered here.
  const qreal available = widget->previewContext()->availableContentRect().width();
  QVERIFY(available > 0);
  QVERIFY2(widget->width() < available * c_expectedWidthFraction,
           qPrintable(QStringLiteral("the inline preview was widened to %1 of an available %2")
                          .arg(widget->width())
                          .arg(available)));
}

void TestInteractivePreview::testTableColumnsShareTheExtraWidth() {
  // Equal contents must stay equal, and unequal contents must keep their
  // order: a layout which hands the whole band to one column breaks both.
  const QVector<QString> tables{
      QStringLiteral("| aaaa | aaaa |\n| --- | --- |\n| bbbb | bbbb |\n"),
      QStringLiteral("| aaaaaaaaaaaaaaaa | b |\n| --- | --- |\n| cccccccccccccccc | d |\n")};

  for (int i = 0; i < tables.size(); ++i) {
    VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
    editor.resize(600, 400);
    editor.show();
    QVERIFY(QTest::qWaitForWindowExposed(&editor));
    setTextAndSettle(editor, tables.at(i));

    auto widget = singlePreviewWidget(editor);
    QVERIFY(widget);
    auto sheet = sheetView(widget);
    QVERIFY(sheet);
    QVERIFY(sheetTable(sheet));
    QCOMPARE(sheetTable(sheet)->columns(), 2);

    QTest::qWait(50);
    QCoreApplication::processEvents();

    QVERIFY2(tableWidth(sheet) > 0.9 * sheet->viewport()->width(),
             qPrintable(QStringLiteral("table %1: the table is %2 wide inside a %3 viewport")
                            .arg(i)
                            .arg(tableWidth(sheet))
                            .arg(sheet->viewport()->width())));

    const QVector<qreal> widths = columnWidths(sheet);
    QCOMPARE(widths.size(), 2);
    if (i == 0) {
      QVERIFY2(qAbs(widths.at(0) - widths.at(1)) <= c_widthTolerance,
               qPrintable(QStringLiteral("equal columns were distributed unequally: %1 vs %2")
                              .arg(widths.at(0))
                              .arg(widths.at(1))));
    } else {
      QVERIFY2(widths.at(0) > widths.at(1),
               qPrintable(QStringLiteral("the wide column %1 did not stay wider than %2")
                              .arg(widths.at(0))
                              .arg(widths.at(1))));
    }
  }
}

void TestInteractivePreview::testSingleColumnTableFillsTheSheet() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 400);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  setTextAndSettle(editor, QStringLiteral("| only |\n| --- |\n| a |\n"));

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);
  QVERIFY(sheetTable(sheet));
  QCOMPARE(sheetTable(sheet)->columns(), 1);

  QTest::qWait(50);
  QCoreApplication::processEvents();

  // The degenerate case: the band is still the whole text column, and the one
  // column still covers it.
  const qreal available = widget->previewContext()->availableContentRect().width();
  QVERIFY2(qAbs(widget->width() - qRound(available)) <= c_widthTolerance,
           qPrintable(QStringLiteral("the sheet is %1 wide inside a band of %2")
                          .arg(widget->width())
                          .arg(available)));
  QVERIFY2(tableWidth(sheet) > 0.9 * sheet->viewport()->width(),
           qPrintable(QStringLiteral("the only column %1 does not cover the viewport %2")
                          .arg(tableWidth(sheet))
                          .arg(sheet->viewport()->width())));
}

void TestInteractivePreview::testTableWidthFollowsEditorResize() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 400);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  setTextAndSettle(editor, QStringLiteral("| a | b |\n| --- | --- |\n| c | d |\n"));

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);

  const qreal availableBefore = widget->previewContext()->availableContentRect().width();
  const int widthBefore = widget->width();

  editor.resize(900, 400);
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  settle(editor);
  QTest::qWait(50);
  QCoreApplication::processEvents();

  const qreal available = widget->previewContext()->availableContentRect().width();
  QVERIFY2(available > availableBefore,
           qPrintable(QStringLiteral("the text column did not grow: %1 -> %2")
                          .arg(availableBefore)
                          .arg(available)));

  // Both the re-measurement against the new width basis and the relayout of
  // the table inside it have to re-run.
  const int expected = expectedSheetWidth(available, widget->sizeHint().width());
  QVERIFY2(qAbs(widget->width() - expected) <= c_widthTolerance,
           qPrintable(QStringLiteral("sheet width %1 is not the expected %2 after the resize "
                                     "(was %3)")
                          .arg(widget->width())
                          .arg(expected)
                          .arg(widthBefore)));
  QVERIFY2(tableWidth(sheet) > 0.9 * sheet->viewport()->width(),
           qPrintable(QStringLiteral("the table is %1 wide inside a %2 viewport after the resize")
                          .arg(tableWidth(sheet))
                          .arg(sheet->viewport()->width())));
}

// ---------------------------------------------------------------------------
// Debounced write-back against the host's item lifecycle
// ---------------------------------------------------------------------------

void TestInteractivePreview::testRemovalDuringTheDebounceKeepsTheEdit() {
  // The sheet holds an edit for 3000 ms before writing it back. If the host
  // drops the identity in that window, the flush the removal triggers arrives
  // after the identity is gone and is rejected as an UnknownIdentity, silently
  // losing the edit - unless the host flushes first, while the context and the
  // anchor are still authoritative.
  for (bool focused : {false, true}) {
    VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
    editor.resize(600, 400);
    editor.show();
    QVERIFY(QTest::qWaitForWindowExposed(&editor));
    setTextAndSettle(editor, QLatin1String(c_table));

    auto widget = singlePreviewWidget(editor);
    QVERIFY(widget);
    auto sheet = sheetView(widget);
    QVERIFY(sheet);

    if (focused) {
      sheet->setFocus();
      QCoreApplication::processEvents();
    }

    WarningRecorder recorder;

    editCell(sheet, 1, 0, QStringLiteral("kept"));
    // Still inside the idle window: nothing has been written back yet.
    QVERIFY2(!editor.document()->toPlainText().contains(QStringLiteral("kept")),
             "the edit was written back before the debounce elapsed");

    // Deleting the table's source removes the item.
    QTextCursor cursor(editor.document());
    cursor.movePosition(QTextCursor::Start);
    cursor.movePosition(QTextCursor::End, QTextCursor::KeepAnchor);
    cursor.insertText(QStringLiteral("plain paragraph\n"));
    settle(editor);
    QTest::qWait(c_commitDebounceMs + 200);
    QCoreApplication::processEvents();

    QVERIFY(previewWidgets(editor).isEmpty());
    // The edit was flushed before the identity was dropped, so the removal is
    // the only thing which reached the document afterwards - and no late
    // request was rejected.
    QVERIFY2(!recorder.contains(QStringLiteral("UnknownIdentity")),
             qPrintable(recorder.m_messages.join(QLatin1Char('\n'))));
    QCOMPARE(editor.document()->toPlainText(), QStringLiteral("plain paragraph\n"));
  }
}

void TestInteractivePreview::testRebuildDuringTheDebounceKeepsTheEdit() {
  // Same window, but the item is rebuilt rather than removed: registering a
  // factory replays the whole generation through removeItem()/createItem().
  for (bool focused : {false, true}) {
    VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
    editor.resize(600, 400);
    editor.show();
    QVERIFY(QTest::qWaitForWindowExposed(&editor));
    setTextAndSettle(editor, QLatin1String(c_table));

    auto widget = singlePreviewWidget(editor);
    QVERIFY(widget);
    auto sheet = sheetView(widget);
    QVERIFY(sheet);

    if (focused) {
      sheet->setFocus();
      QCoreApplication::processEvents();
    }

    // The rebuild's own trace is the only place the carry is observable: the
    // end states converge, because the flush edits the document and the parse
    // generation that follows recreates whatever the replay dropped.
    QLoggingCategory::setFilterRules(QStringLiteral("vte.preview.host=true"));
    WarningRecorder recorder;

    editCell(sheet, 1, 0, QStringLiteral("kept"));
    QVERIFY(!editor.document()->toPlainText().contains(QStringLiteral("kept")));

    auto other = new RecordingPreviewFactory({PreviewElementType::Image});
    QVERIFY(editor.registerPreviewWidgetFactory(other, 1));
    QCoreApplication::processEvents();
    QCoreApplication::processEvents();
    QTest::qWait(c_commitDebounceMs + 200);
    QCoreApplication::processEvents();

    const bool droppedToThePaintedPath =
        recorder.contains(QStringLiteral("carried across the rebuild is gone"));
    const bool lateRejection = recorder.contains(QStringLiteral("UnknownIdentity"));
    QLoggingCategory::setFilterRules(QString());

    // Neither data loss nor a late rejected request.
    QVERIFY2(editor.document()->toPlainText().contains(QStringLiteral("kept")),
             qPrintable(editor.document()->toPlainText()));
    QVERIFY2(!lateRejection, qPrintable(recorder.m_messages.join(QLatin1Char('\n'))));

    // And the replayed generation carried the item rather than dropping it. A
    // rebuild snapshots the live anchors before replaying, and an accepted
    // flush collapses the anchor it applies over - so a snapshot taken before
    // that flush leaves the element on the painted path until the next parse
    // generation resurrects it.
    QVERIFY2(!droppedToThePaintedPath,
             "the rebuild dropped the sheet and relied on the next parse to bring it back");

    // The rebuilt sheet shows the committed value.
    settle(editor);
    auto rebuilt = singlePreviewWidget(editor);
    QVERIFY(rebuilt);
    QCOMPARE(sheetCell(sheetView(rebuilt), 1, 0), QStringLiteral("kept"));
  }
}

void TestInteractivePreview::testEditorDestructionFlushesADirtySheet() {
  // The host is an ordinary QObject child, and QObject destroys its children
  // in creation order - which puts the text edit, its viewport and every
  // preview widget *before* the host. Unless the editor destroys the host
  // itself, its pre-removal flush runs after everything it needs is gone and
  // an edit still inside the debounce window is silently dropped.
  for (bool focused : {false, true}) {
    auto editor = new VMarkdownEditor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
    editor->resize(600, 400);
    editor->show();
    QVERIFY(QTest::qWaitForWindowExposed(editor));
    setTextAndSettle(*editor, QLatin1String(c_table));

    auto widget = singlePreviewWidget(*editor);
    QVERIFY(widget);
    auto sheet = sheetView(widget);
    QVERIFY(sheet);

    if (focused) {
      sheet->setFocus();
      QCoreApplication::processEvents();
    }

    // The document dies with the editor, so what it held has to be sampled
    // while it is still alive.
    QString lastText;
    QObject sink;
    auto doc = editor->document();
    QObject::connect(doc, &QTextDocument::contentsChanged, &sink,
                     [doc, &lastText]() { lastText = doc->toPlainText(); });

    editCell(sheet, 1, 0, QStringLiteral("kept"));
    QVERIFY(!editor->document()->toPlainText().contains(QStringLiteral("kept")));

    delete editor;
    QCoreApplication::processEvents();

    QVERIFY2(lastText.contains(QStringLiteral("kept")), qPrintable(lastText));
  }
}

void TestInteractivePreview::testUndoReachesTheEditorAfterTheFlush() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 400);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  setTextAndSettle(editor, QLatin1String(c_table) + QStringLiteral("\ntrailing\n"));

  // An unrelated earlier operation on the editor's own undo stack. Forwarding
  // Ctrl+Z straight through while a table edit is still inside the debounce
  // window would undo *this*, and the pending edit would then be committed on
  // top of whatever the undo restored.
  QTextCursor cursor(editor.document());
  cursor.movePosition(QTextCursor::End);
  cursor.insertText(QStringLiteral("unrelated\n"));
  settle(editor);
  QVERIFY(editor.document()->toPlainText().contains(QStringLiteral("unrelated")));

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);

  editCell(sheet, 1, 0, QStringLiteral("typed"));
  QVERIFY(!editor.document()->toPlainText().contains(QStringLiteral("typed")));

  // Pressed inside the idle window: the flush goes first, so the undo the
  // editor performs is the table commit, not the unrelated insertion.
  QTest::keyClick(sheet, Qt::Key_Z, Qt::ControlModifier);
  QCoreApplication::processEvents();

  const QString after = editor.document()->toPlainText();
  QVERIFY2(after.contains(QStringLiteral("unrelated")), qPrintable(after));
  QVERIFY2(!after.contains(QStringLiteral("typed")), qPrintable(after));
  QVERIFY2(after.contains(QStringLiteral("| a | b |")) ||
               after.contains(QStringLiteral("| a   | b   |")),
           qPrintable(after));
}

void TestInteractivePreview::testArrowOutMovesTheEditorCaretToTheLiveAnchor() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 400);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  setTextAndSettle(editor, QStringLiteral("head\n\n") + QLatin1String(c_table) +
                               QStringLiteral("\ntail\n"));

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);

  // An unrelated edit before the table moves the source. The sheet only knows
  // its snapshot coordinates, which are stale by now, so the destination has
  // to be resolved from the host's live anchor at delivery time.
  QTextCursor cursor(editor.document());
  cursor.setPosition(0);
  cursor.insertText(QStringLiteral("prefix "));
  QCoreApplication::processEvents();

  const QString text = editor.document()->toPlainText();
  const int sourceStart = text.indexOf(QStringLiteral("| h1"));
  QVERIFY(sourceStart > 0);
  const int sourceEnd =
      text.indexOf(QStringLiteral("| a | b |")) + QStringLiteral("| a | b |").size();
  QVERIFY(sourceEnd > sourceStart);

  // Up out of the first row returns to the folded source's visible header.
  const auto sourceHeader = editor.document()->findBlock(sourceStart);
  const int visibleSourceEnd = sourceHeader.position() + sourceHeader.length() - 1;
  editor.activateWindow();
  QApplication::setActiveWindow(&editor);
  putCaretIn(sheet, 0, 1);
  sheet->setFocus();
  QTRY_VERIFY(sheet->hasFocus());
  QTest::keyClick(sheet, Qt::Key_Up);
  QCoreApplication::processEvents();

  QTRY_VERIFY2(editor.getTextEdit()->hasFocus(), "the editor did not take the focus back");
  QCOMPARE(editor.getTextEdit()->textCursor().position(), visibleSourceEnd);
  QVERIFY(editor.getTextEdit()->textCursor().block().isVisible());

  // Down out of the last row lands just past the source's own line.
  editor.activateWindow();
  QApplication::setActiveWindow(&editor);
  sheet->setFocus();
  QTRY_VERIFY(sheet->hasFocus());
  putCaretIn(sheet, 1, 1);
  QTest::keyClick(sheet, Qt::Key_Down);
  QCoreApplication::processEvents();

  QTRY_VERIFY(editor.getTextEdit()->hasFocus());
  QCOMPARE(editor.getTextEdit()->textCursor().position(), sourceEnd + 1);
}

// ---------------------------------------------------------------------------
// Review fixes
// ---------------------------------------------------------------------------

void TestInteractivePreview::testRejectionAfterAcceptKeepsCommittedValues() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_table));

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto context = widget->previewContext();
  QVERIFY(context);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);

  // An accepted commit rebases the binding onto the text now in the document.
  editCell(sheet, 1, 1, QStringLiteral("committed"));
  flushSheet(sheet);
  QVERIFY(editor.document()->toPlainText().contains(QStringLiteral("committed")));
  const QString afterCommit = editor.document()->toPlainText();

  // A non-authoritative rejection makes the sheet restore itself from the
  // binding. The widget's own cached snapshot still describes the pre-commit
  // source, so restoring from it would revert the accepted commit.
  context->requestSourceReplacement(QStringLiteral("   "));
  QCOMPARE(sheetCell(sheet, 1, 1), QStringLiteral("committed"));
  QCOMPARE(editor.document()->toPlainText(), afterCommit);

  // And the next commit must not write the reverted matrix back: it would pass
  // the source check (both texts equal the rebased source) and be accepted.
  editCell(sheet, 1, 0, QStringLiteral("second"));
  flushSheet(sheet);
  const QString after = editor.document()->toPlainText();
  QVERIFY2(after.contains(QStringLiteral("committed")), qPrintable(after));
  QVERIFY2(after.contains(QStringLiteral("second")), qPrintable(after));
}

void TestInteractivePreview::testReconcileIsDeferredDuringWidgetCallback() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QLatin1String(c_table));

  // Drain every queued pass of the setup before taking a baseline.
  QTest::qWait(50);
  QCoreApplication::processEvents();
  QCOMPARE(factory->m_widgets.size(), 1);

  auto widget = factory->m_widgets.first();
  const int createdBefore = factory->m_createCount;

  int observedCreateCount = -1;
  PreviewWidget *observedWidget = nullptr;
  widget->m_duringSpin = [&]() {
    observedCreateCount = factory->m_createCount;
    observedWidget = singlePreviewWidget(editor);
  };
  widget->m_spinOnNextSetPreview = true;

  // From outside any callback, so the registration is not rejected as
  // reentrant. A rebuild is now owed and one delivery is queued.
  auto second = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(second, 1));

  // Registration edits no document, so this re-emits synchronously and the
  // host reaches setPreview() before the queued delivery gets an ordinary
  // event loop turn.
  editor.getHighlighter()->updateHighlight();
  QCOMPARE(widget->m_spinCount, 1);

  // The rebuild must not have run while the callback was on the stack.
  QCOMPARE(observedCreateCount, createdBefore);
  QCOMPARE(observedWidget, static_cast<PreviewWidget *>(widget));

  // Once the callback returns, the owed rebuild is delivered exactly once.
  QTest::qWait(50);
  QCoreApplication::processEvents();
  QCOMPARE(factory->m_createCount, createdBefore + 1);
  QCOMPARE(previewWidgets(editor).size(), 1);

  auto rebuilt = qobject_cast<RecordingPreviewWidget *>(singlePreviewWidget(editor));
  QVERIFY(rebuilt);
  QVERIFY(rebuilt->previewContext());
  QCOMPARE(rebuilt->previewContext()->preview()->type(), PreviewElementType::Table);
}

void TestInteractivePreview::testBlockedReconcileIsNotRearmedWhileBlocked() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QLatin1String(c_table));

  QTest::qWait(50);
  QCoreApplication::processEvents();
  QCOMPARE(factory->m_widgets.size(), 1);

  auto widget = factory->m_widgets.first();
  const int createdBefore = factory->m_createCount;
  widget->m_deliveryCounterSource = previewHost(editor);
  QVERIFY(widget->m_deliveryCounterSource);
  widget->m_spinOnNextSetPreview = true;

  auto second = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(second, 1));

  editor.getHighlighter()->updateHighlight();
  QCOMPARE(widget->m_spinCount, 1);

  // A delivery which finds the host blocked is consumed once and left to an
  // unblock hook. Re-arming from the blocked branch instead would spin: the
  // nested loop keeps delivering each newly armed zero timer while the flag it
  // waits on can only be cleared by the frame that loop is holding open.
  QVERIFY(widget->m_deliveriesBeforeSpin >= 0);
  QVERIFY(widget->m_deliveriesAfterSpin >= widget->m_deliveriesBeforeSpin);
  const int delta = widget->m_deliveriesAfterSpin - widget->m_deliveriesBeforeSpin;
  QVERIFY2(delta <= 1, qPrintable(QStringLiteral("%1 deliveries ran while blocked").arg(delta)));

  // The owed rebuild is not lost either.
  QTest::qWait(50);
  QCoreApplication::processEvents();
  QCOMPARE(factory->m_createCount, createdBefore + 1);
  QVERIFY(reconcileDeliveries(editor) > widget->m_deliveriesAfterSpin);
}

void TestInteractivePreview::testMeasurementIsNotRepeatedWhenNothingChanged() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));

  editor.resize(600, 400);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  setTextAndSettle(editor, QLatin1String(c_table));

  QCOMPARE(factory->m_widgets.size(), 1);
  auto widget = factory->m_widgets.first();

  // The widget is placed after its source block, so the width it is measured
  // at is the available content width, while the width it reports is its own.
  // Caching the derived width as the guard key never compares equal.
  QCOMPARE(widget->m_preview->placement(), PreviewPlacement::BlockAfterSource);

  auto host = previewHost(editor);
  QVERIFY(host);

  // Drain the queued layout requests of the setup before taking a baseline.
  QTest::qWait(100);
  QCoreApplication::processEvents();
  const int baseline = widget->m_sizeHintCount;
  QVERIFY(baseline > 0);

  for (int i = 0; i < 5; ++i) {
    QVERIFY(QMetaObject::invokeMethod(host, "schedulePublish", Qt::DirectConnection));
    QTest::qWait(20);
    QCoreApplication::processEvents();
  }

  QVERIFY2(widget->m_sizeHintCount == baseline,
           qPrintable(QStringLiteral("measured %1 more time(s) although nothing changed")
                          .arg(widget->m_sizeHintCount - baseline)));
}

void TestInteractivePreview::testWideCellSurvivesRoundTrip() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_table));

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);

  // A very long cell is emitted verbatim and never widens any other row: the
  // canonical form is compact.
  const QString wide = QString(200, QLatin1Char('w'));
  editCell(sheet, 1, 0, wide);
  flushSheet(sheet);
  QVERIFY(editor.document()->toPlainText().contains(wide));

  const auto before = widget->previewContext()->preview().staticCast<const TablePreview>();
  QVERIFY(before);

  settle(editor);

  auto reparsed = singlePreviewWidget(editor);
  QVERIFY(reparsed);
  auto after = reparsed->previewContext()->preview().staticCast<const TablePreview>();
  QVERIFY(after);

  QCOMPARE(after->cells(), before->cells());
  QCOMPARE(after->alignments(), before->alignments());
  QCOMPARE(after->cells().value(1).value(0), wide);
}

void TestInteractivePreview::testRebasedTableMatchesGenerationSnapshot() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QStringLiteral("> | h1 | h2 |\n> | :-- | --: |\n> | a | b |\n"));

  QCOMPARE(factory->m_widgets.size(), 1);
  auto widget = factory->m_widgets.first();

  widget->previewContext()->requestSourceReplacement(
      QStringLiteral("> | h1 | h2 |\n> | :-- | --: |\n> | z | b |"));
  QCOMPARE(widget->m_lastResult.status(), PreviewReplacementResult::Accepted);

  auto rebased = widget->previewContext()->preview().staticCast<const TablePreview>();
  QVERIFY(rebased);

  // The next parse generation describes the very same text. A second copy of
  // the element-to-snapshot conversion is how the two drift apart.
  settle(editor);

  auto generated = widget->previewContext()->preview().staticCast<const TablePreview>();
  QVERIFY(generated);
  QVERIFY(generated != rebased);

  QCOMPARE(generated->cells(), rebased->cells());
  QCOMPARE(generated->rowPrefixes(), rebased->rowPrefixes());
  QCOMPARE(generated->delimiterPrefix(), rebased->delimiterPrefix());
  QCOMPARE(generated->alignments(), rebased->alignments());
  QCOMPARE(generated->columnCount(), rebased->columnCount());
}

void TestInteractivePreview::testStaleGenerationReplayAfterShrink() {
  QString tail;
  for (int i = 0; i < 6; ++i) {
    tail += QStringLiteral("trailing paragraph %1 which stays behind\n").arg(i);
  }

  // (a) A snapshot which never became an item - its factory declined - is
  // still replayed from the parse generation, and nothing carried an anchor
  // for it, so its coordinates go through makeAnchor() unmediated.
  {
    WarningRecorder warnings;

    VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
    auto declining = new RecordingPreviewFactory({PreviewElementType::Image});
    declining->m_decline = true;
    QVERIFY(editor.registerPreviewWidgetFactory(declining, 5));

    setTextAndSettle(editor, QStringLiteral("![a](b.png)\n\n") + tail);
    QVERIFY(declining->m_createCount > 0);
    QVERIFY(previewWidgets(editor).isEmpty());

    // Truncate below the replayed coordinates, without letting a new parse
    // generation land, then force the replay through the queued rebuild.
    QTextCursor cursor(editor.document());
    cursor.select(QTextCursor::Document);
    cursor.insertText(QStringLiteral("ab\n"));

    auto other = new RecordingPreviewFactory({PreviewElementType::Table});
    QVERIFY(editor.registerPreviewWidgetFactory(other, 1));
    QCoreApplication::processEvents();
    QCoreApplication::processEvents();

    QVERIFY(previewWidgets(editor).isEmpty());
    QVERIFY2(!warnings.contains(QStringLiteral("QTextCursor::setPosition")),
             qPrintable(warnings.m_messages.join(QLatin1Char('\n'))));
  }

  // (b) A live item whose source is deleted from the middle. Its carried
  // anchor collapses, which is evidence the tracked source is gone - not the
  // same as having no carried state. The replayed coordinates are still
  // numerically in bounds here, because the trailing text remains.
  {
    WarningRecorder warnings;

    VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
    setTextAndSettle(editor, QLatin1String(c_table) + QStringLiteral("\n") + tail);

    auto widget = singlePreviewWidget(editor);
    QVERIFY(widget);
    const int start = widget->previewContext()->preview()->startPos();
    const int end = widget->previewContext()->preview()->endPos();

    // Delete exactly the table, so its anchor collapses while the stale
    // [start, end) range still resolves against the trailing text.
    QTextCursor cursor(editor.document());
    cursor.setPosition(start);
    cursor.setPosition(end, QTextCursor::KeepAnchor);
    cursor.removeSelectedText();
    QVERIFY(editor.document()->characterCount() - 1 > end);

    // Force the replay without a new parse generation.
    auto other = new RecordingPreviewFactory({PreviewElementType::Image});
    QVERIFY(editor.registerPreviewWidgetFactory(other, 1));
    QCoreApplication::processEvents();
    QCoreApplication::processEvents();

    // No item may be recreated: neither over a collapsed range, nor over the
    // unrelated text which now occupies the replayed coordinates.
    const auto live = previewWidgets(editor);
    QVERIFY2(live.isEmpty(),
             qPrintable(QStringLiteral("%1 preview(s) survived the deletion of their source")
                            .arg(live.size())));
    QVERIFY2(!warnings.contains(QStringLiteral("QTextCursor::setPosition")),
             qPrintable(warnings.m_messages.join(QLatin1Char('\n'))));
  }
}

// ---------------------------------------------------------------------------
// Local review fixes
// ---------------------------------------------------------------------------

void TestInteractivePreview::testUnregisteringTheBuiltinFactoryIsSafe() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_table));
  QVERIFY(singlePreviewWidget(editor));

  auto host = previewHost(editor);
  QVERIFY(host);

  // The built-in table renderer is an ordinary registered factory, so the
  // public API can unregister it like any other. The host keeps a direct
  // reference to it for the per-publish read-only push, which must not outlive
  // the object.
  const auto factories =
      host->findChildren<PreviewWidgetFactory *>(QString(), Qt::FindDirectChildrenOnly);
  QCOMPARE(factories.size(), 1);
  QPointer<PreviewWidgetFactory> guard(factories.first());

  QVERIFY(editor.unregisterPreviewWidgetFactory(factories.first()));
  QTest::qWait(50);
  QCoreApplication::processEvents();
  QVERIFY(guard.isNull());
  QVERIFY(previewWidgets(editor).isEmpty());

  // Every path which used to touch the built-in factory directly.
  editor.getTextEdit()->setReadOnly(true);
  editor.getTextEdit()->setReadOnly(false);
  QVERIFY(QMetaObject::invokeMethod(host, "schedulePublish", Qt::DirectConnection));
  settle(editor);

  // Nothing renders the table anymore, and the editor is still usable.
  QVERIFY(previewWidgets(editor).isEmpty());
  QVERIFY(editor.document()->toPlainText().contains(QStringLiteral("| h1 | h2 |")));
}

void TestInteractivePreview::testReentrantRegistrationFromSupportedTypesRejected() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Image});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QLatin1String(c_table));

  // supportedTypes() is reached from the registry scan, not only from widget
  // construction. That scan must mark the span as a callback too, otherwise a
  // factory can mutate the registry from inside the very loop walking it.
  factory->m_registerReentrantlyInSupportedTypes = &editor;

  // Re-enabling recomputes the claimable type mask, which scans the registry.
  editor.setInplacePreviewEnabled(false);
  QCoreApplication::processEvents();
  editor.setInplacePreviewEnabled(true);
  QTest::qWait(50);
  QCoreApplication::processEvents();

  QVERIFY(!factory->m_registerReentrantlyInSupportedTypes);
  QVERIFY2(!factory->m_reentrantRegistrationAccepted,
           "a factory registered itself from inside the registry scan");

  // And the host is still coherent.
  QVERIFY(singlePreviewWidget(editor));
}

void TestInteractivePreview::testGenerationDeliveredDuringCallbackIsNotLost() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QLatin1String(c_table));

  QTest::qWait(50);
  QCoreApplication::processEvents();
  QCOMPARE(factory->m_widgets.size(), 1);

  auto widget = factory->m_widgets.first();
  auto host = previewHost(editor);
  QVERIFY(host);

  const quint64 nextRevision = widget->previewContext()->preview()->revision() + 1;
  bool delivered = false;

  // A widget callback can spin a nested event loop, which delivers whatever
  // the highlighter has queued. Standing in for that here: a newer generation
  // arrives while the reconciliation pass that called us is still running.
  widget->m_duringSpin = [&]() {
    delivered = QMetaObject::invokeMethod(
        host, "updatePreviews", Qt::DirectConnection, Q_ARG(quint64, nextRevision),
        Q_ARG(QVector<QSharedPointer<const Preview>>, QVector<QSharedPointer<const Preview>>()));
  };
  widget->m_spinOnNextSetPreview = true;

  editor.getHighlighter()->updateHighlight();
  QCOMPARE(widget->m_spinCount, 1);
  QVERIFY(delivered);

  QTest::qWait(50);
  QCoreApplication::processEvents();

  // The newer generation described no elements at all. Dropping it would leave
  // the sheet bound to superseded source with nothing to ever replay it.
  QVERIFY2(previewWidgets(editor).isEmpty(),
           "the generation delivered during the callback was discarded");
}

void TestInteractivePreview::testReplacementCannotSplitATableCell() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Image});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));

  // An inline element inside a table row. A single line is not a table to
  // cmark - that needs the delimiter row - so the validation probe cannot see
  // that '|' is structural here.
  setTextAndSettle(editor, QStringLiteral("| a | ![i](x.png) |\n| --- | --- |\n| b | c |\n"));

  QVERIFY2(factory->m_widgets.size() == 1,
           qPrintable(QStringLiteral("created=%1").arg(factory->m_widgets.size())));
  auto widget = factory->m_widgets.first();
  const QString before = editor.document()->toPlainText();

  // Would split the cell and silently give the table a third column.
  widget->previewContext()->requestSourceReplacement(QStringLiteral("![i|j](y.png)"));
  QVERIFY2(!widget->m_lastResult.isAccepted(), qPrintable(editor.document()->toPlainText()));
  QCOMPARE(editor.document()->toPlainText(), before);

  // An escaped pipe is not structural, and a plain replacement is fine.
  widget->previewContext()->requestSourceReplacement(QStringLiteral("![i](z.png)"));
  QCOMPARE(widget->m_lastResult.status(), PreviewReplacementResult::Accepted);
  QVERIFY(editor.document()->toPlainText().contains(QStringLiteral("| a | ![i](z.png) |")));
}

void TestInteractivePreview::testSourceTextRectFollowsTheSource() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));

  editor.resize(600, 500);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  setTextAndSettle(editor, QLatin1String(c_table) + QStringLiteral("\ntail\n"));

  QCOMPARE(factory->m_widgets.size(), 1);
  auto context = factory->m_widgets.first()->previewContext();
  QVERIFY(context);

  QTest::qWait(50);
  QCoreApplication::processEvents();

  const QRectF before = context->sourceTextRect();
  QVERIFY(!before.isNull());

  // The rect is cached, so an edit which pushes the source down has to
  // invalidate it. A stale rect would keep reporting the old position.
  QTextCursor cursor(editor.document());
  cursor.setPosition(0);
  cursor.insertText(QStringLiteral("head\n\nlines\n\n"));
  settle(editor);

  QTest::qWait(50);
  QCoreApplication::processEvents();

  const QRectF after = context->sourceTextRect();
  QVERIFY(!after.isNull());
  QVERIFY2(after.top() > before.top(),
           qPrintable(QStringLiteral("source rect stayed at %1 after the source moved down "
                                     "(was %2)")
                          .arg(after.top())
                          .arg(before.top())));
}

// ---------------------------------------------------------------------------
// Preview driven folding
// ---------------------------------------------------------------------------

namespace {
bool blockVisible(VMarkdownEditor &p_editor, int p_blockNumber) {
  const QTextBlock block = p_editor.document()->findBlockByNumber(p_blockNumber);
  return block.isValid() && block.isVisible();
}

// The fold evaluation is coalesced through a zero timer, and folding a range
// schedules another pass, so give the chain a few turns to come to rest.
void settleFolding() {
  QTest::qWait(30);
  QCoreApplication::processEvents();
  QCoreApplication::processEvents();
}

QSharedPointer<MarkdownEditorConfig> makeAutoFoldConfig(bool p_enabled) {
  auto config = makeConfig();
  config->m_autoFoldPreviewedBlocksEnabled = p_enabled;
  return config;
}

void putEditorCaretInBlock(VMarkdownEditor &p_editor, int p_blockNumber) {
  QTextCursor cursor = p_editor.getTextEdit()->textCursor();
  cursor.setPosition(p_editor.document()->findBlockByNumber(p_blockNumber).position());
  p_editor.getTextEdit()->setTextCursor(cursor);
}

// The widget whose source starts earliest, i.e. the first table in the
// document. The host hands them out in hash order.
RecordingPreviewWidget *firstWidgetBySource(RecordingPreviewFactory *p_factory) {
  RecordingPreviewWidget *first = nullptr;
  for (auto widget : p_factory->m_widgets) {
    auto context = widget ? widget->previewContext() : nullptr;
    if (!context || !context->preview()) {
      continue;
    }

    if (!first || context->preview()->startPos() < first->previewContext()->preview()->startPos()) {
      first = widget;
    }
  }

  return first;
}

int foldRefreshes(VMarkdownEditor &p_editor) {
  auto host = previewHost(p_editor);
  return host ? host->property("vte_preview_fold_refreshes").toInt() : -1;
}

// The gutter. It is an internal widget, so it is located by its class name and
// driven with plain Qt mouse events.
QWidget *indicatorsBorder(VMarkdownEditor &p_editor) {
  const auto children = p_editor.findChildren<QWidget *>();
  for (auto child : children) {
    if (QLatin1String(child->metaObject()->className()) == QLatin1String("vte::IndicatorsBorder")) {
      return child;
    }
  }

  return nullptr;
}

// Fold or unfold the range starting on @p_blockNumber the way a user does: by
// clicking the folding marker in the gutter. This is the only way a test can
// change the live fold state without the queued refresh having written it onto
// the preview item first, which is exactly the race the rewrite path guards
// against.
//
// The marker column sits at the right edge of the border, before a two pixel
// separator; a few offsets are tried so the exact metrics do not have to be
// reproduced here. @p_probeBlock is a block the toggle changes the visibility
// of. No event is processed after the click, so the caller still sees the item
// state the last delivered refresh left behind.
bool toggleFoldFromGutter(VMarkdownEditor &p_editor, int p_blockNumber, int p_probeBlock) {
  QWidget *border = indicatorsBorder(p_editor);
  if (!border || border->width() <= 0) {
    return false;
  }

  QTextCursor cursor(p_editor.document());
  cursor.setPosition(p_editor.document()->findBlockByNumber(p_blockNumber).position());
  const int y = p_editor.getTextEdit()->cursorRect(cursor).center().y();
  const bool before = blockVisible(p_editor, p_probeBlock);

  const QVector<int> offsets{3, 2, 5, 8, 11};
  for (int offset : offsets) {
    const int x = border->width() - offset;
    if (x < 0) {
      continue;
    }

    const QPointF pos(x, y);
    const QPointF global = border->mapToGlobal(pos.toPoint());

    QMouseEvent move(QEvent::MouseMove, pos, global, Qt::NoButton, Qt::NoButton, Qt::NoModifier);
    QCoreApplication::sendEvent(border, &move);
    // The gutter resolves the range under the pointer on a 300 ms timer.
    QTest::qWait(350);

    QMouseEvent press(QEvent::MouseButtonPress, pos, global, Qt::LeftButton, Qt::LeftButton,
                      Qt::NoModifier);
    QCoreApplication::sendEvent(border, &press);
    QMouseEvent release(QEvent::MouseButtonRelease, pos, global, Qt::LeftButton, Qt::NoButton,
                        Qt::NoModifier);
    QCoreApplication::sendEvent(border, &release);

    if (blockVisible(p_editor, p_probeBlock) != before) {
      return true;
    }
  }

  return false;
}

// Records, at every viewport paint, whether the edited element's interior block
// is visible. A fold which is dropped and restored inside one event-loop turn is
// invisible to the user; one which a paint straddles is the flash the user
// reports. Nothing else in this file states that property: the nearest test
// samples visibility only after the write-back call returns, which cannot see a
// paint forced from inside it.
class OpenSourcePaintProbe : public QObject {
public:
  OpenSourcePaintProbe(VMarkdownEditor *p_editor, int p_interiorBlock)
      : m_editor(p_editor), m_interiorBlock(p_interiorBlock) {}

  int m_paints = 0;
  int m_openPaints = 0;

protected:
  bool eventFilter(QObject *p_watched, QEvent *p_event) Q_DECL_OVERRIDE {
    if (p_event->type() == QEvent::Paint) {
      ++m_paints;
      if (blockVisible(*m_editor, m_interiorBlock)) {
        ++m_openPaints;
      }
    }

    return QObject::eventFilter(p_watched, p_event);
  }

private:
  VMarkdownEditor *m_editor = nullptr;
  int m_interiorBlock = 0;
};
} // namespace

// A previewed table comes up folded: only its header row stays visible.
void TestInteractivePreview::testPreviewedTableIsFoldedOnce() {
  VMarkdownEditor editor(makeAutoFoldConfig(true), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_table) + QStringLiteral("\ntail\n"));
  QVERIFY(singlePreviewWidget(editor));

  settleFolding();
  QVERIFY(blockVisible(editor, 0));
  QVERIFY2(!blockVisible(editor, 1), "the previewed table did not fold");
  QVERIFY(!blockVisible(editor, 2));

  // The decision is taken once: a later parse must not re-run it, and the
  // widget is still there to render what the fold hides.
  settle(editor);
  settleFolding();
  QVERIFY(!blockVisible(editor, 1));
  QVERIFY(singlePreviewWidget(editor));
}

void TestInteractivePreview::testTablePreviewFollowsItsOwnFold_data() {
  QTest::addColumn<QString>("tableSource");
  QTest::newRow("pipe") << QString::fromLatin1(c_table);
  QTest::newRow("html") << QStringLiteral("<table>\n<tr><th>h1</th><th>h2</th></tr>\n"
                                          "<tr><td>a</td><td>b</td></tr>\n</table>\n");
}

void TestInteractivePreview::testTablePreviewFollowsItsOwnFold() {
  QFETCH(QString, tableSource);
  auto config = makeAutoFoldConfig(false);
  config->m_autoFormatTableSourceEnabled = false;
  VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QStringLiteral("lead\n\n") + tableSource + QStringLiteral("\ntail\n"));
  QPointer<PreviewWidget> widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  QVERIFY(sheetView(widget));
  QTRY_VERIFY(widget->isVisible());
  auto context = widget->previewContext();
  const auto identity = context->identity();
  const int start = context->preview()->startPos();
  const int end = context->preview()->endPos();
  const auto first = editor.document()->findBlock(start);
  const auto last = editor.document()->findBlock(end - 1);
  QVERIFY(last.blockNumber() > first.blockNumber());
  QVERIFY(last.isVisible());
  const QString source = editor.document()->toPlainText();
  editor.document()->setModified(false);
  const bool undoAvailable = editor.document()->isUndoAvailable();
  const QRectF expandedBand = context->assignedPreviewRect();
  QVERIFY(!expandedBand.isEmpty());
  const qreal expandedHeight = editor.document()->documentLayout()->documentSize().height();
  QTextCursor lastCursor(last);
  lastCursor.movePosition(QTextCursor::EndOfBlock);
  const int sourceGap = widget->y() - editor.getTextEdit()->cursorRect(lastCursor).bottom();
  QVERIFY(sourceGap >= 0);

  putEditorCaretInBlock(editor, first.blockNumber());
  QVERIFY(editor.foldAtCursor());
  QTRY_VERIFY(!last.isVisible());
  QTRY_VERIFY(widget && widget->isVisible());
  QTRY_VERIFY(context->assignedPreviewRect().top() < expandedBand.top());
  const QRectF foldedBand = context->assignedPreviewRect();
  QCOMPARE(singlePreviewWidget(editor), widget.data());
  QCOMPARE(context->identity(), identity);
  QCOMPARE(context->preview()->startPos(), start);
  QCOMPARE(context->preview()->endPos(), end);
  QCOMPARE(foldedBand.size(), expandedBand.size());
  QTextCursor firstCursor(first);
  firstCursor.movePosition(QTextCursor::EndOfBlock);
  QVERIFY(qAbs(widget->y() - editor.getTextEdit()->cursorRect(firstCursor).bottom() - sourceGap) <=
          1);
  const qreal foldedHeight = editor.document()->documentLayout()->documentSize().height();
  QVERIFY(qAbs((expandedHeight - foldedHeight) - (expandedBand.top() - foldedBand.top())) <= 1);
  QTextCursor following(last.next());
  QVERIFY(widget->geometry().bottom() <= editor.getTextEdit()->cursorRect(following).top());

  QVERIFY(editor.unfoldAtCursor());
  QTRY_VERIFY(last.isVisible());
  QTRY_COMPARE(context->assignedPreviewRect(), expandedBand);
  QCOMPARE(singlePreviewWidget(editor), widget.data());
  QCOMPARE(editor.document()->documentLayout()->documentSize().height(), expandedHeight);
  QCOMPARE(editor.document()->toPlainText(), source);
  QVERIFY(!editor.document()->isModified());
  QCOMPARE(editor.document()->isUndoAvailable(), undoAvailable);
}

void TestInteractivePreview::testWrapperFoldHidesTheTablePreview() {
  VMarkdownEditor editor(makeAutoFoldConfig(true), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QStringLiteral("## Wrapper\n\n") + QLatin1String(c_table) +
                               QStringLiteral("\ninside\n\n## After\n\nafter\n"));
  QPointer<PreviewWidget> widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  QTRY_VERIFY(!blockVisible(editor, 4));
  QTRY_VERIFY(widget->isVisible());
  const auto identity = widget->previewContext()->identity();
  const QRectF tableBand = widget->previewContext()->assignedPreviewRect();
  QVERIFY(!tableBand.isEmpty());

  putEditorCaretInBlock(editor, 0);
  QVERIFY(editor.foldAtCursor());
  QTRY_VERIFY(!blockVisible(editor, 2));
  QTRY_VERIFY(widget && !widget->isVisible());
  QVERIFY(widget->previewContext()->assignedPreviewRect().isEmpty());
  QVERIFY(editor.getVisiblePreviewWidgetLocations().isEmpty());
  QVERIFY(blockVisible(editor, 0));
  QVERIFY(blockVisible(editor, 8));

  QVERIFY(editor.unfoldAtCursor());
  QTRY_VERIFY(blockVisible(editor, 2));
  QVERIFY(!blockVisible(editor, 4));
  QTRY_VERIFY(widget && widget->isVisible());
  QCOMPARE(widget->previewContext()->identity(), identity);
  QTRY_COMPARE(widget->previewContext()->assignedPreviewRect(), tableBand);
}

void TestInteractivePreview::testFocusedSheetKeepsPendingEditsAcrossFolds() {
  VMarkdownEditor editor(makeAutoFoldConfig(false), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QStringLiteral("lead\n\n") + QLatin1String(c_table) +
                               QStringLiteral("\ntail\n"));
  QPointer<PreviewWidget> widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  QPointer<QTextEdit> sheet = sheetView(widget);
  QVERIFY(sheet);
  putEditorCaretInBlock(editor, 2);
  sheet->setFocus();
  QTRY_VERIFY(sheet->hasFocus());
  editCell(sheet, 1, 0, QStringLiteral("pending"));
  const QString source = editor.document()->toPlainText();
  QVERIFY(!source.contains(QStringLiteral("pending")));
  const auto identity = widget->previewContext()->identity();
  const QRectF expandedBand = widget->previewContext()->assignedPreviewRect();

  QVERIFY(editor.foldAtCursor());
  QTRY_VERIFY(!blockVisible(editor, 4));
  QTRY_VERIFY(widget && widget->isVisible());
  QTRY_VERIFY(widget->previewContext()->assignedPreviewRect().top() < expandedBand.top());
  QVERIFY(sheet && sheet->hasFocus());
  QCOMPARE(singlePreviewWidget(editor), widget.data());
  QCOMPARE(widget->previewContext()->identity(), identity);
  QCOMPARE(sheetCell(sheet, 1, 0), QStringLiteral("pending"));
  QCOMPARE(editor.document()->toPlainText(), source);

  QVERIFY(editor.unfoldAtCursor());
  QTRY_VERIFY(blockVisible(editor, 4));
  QTRY_COMPARE(widget->previewContext()->assignedPreviewRect(), expandedBand);
  QVERIFY(sheet && sheet->hasFocus());
  QCOMPARE(widget->previewContext()->identity(), identity);
  QCOMPARE(sheetCell(sheet, 1, 0), QStringLiteral("pending"));
  QCOMPARE(editor.document()->toPlainText(), source);

  flushSheet(sheet);
  QVERIFY(editor.document()->toPlainText().contains(QStringLiteral("pending")));
}

void TestInteractivePreview::testFoldedTableRewriteAndUndo_data() {
  testTablePreviewFollowsItsOwnFold_data();
}

void TestInteractivePreview::testFoldedTableRewriteAndUndo() {
  QFETCH(QString, tableSource);
  auto config = makeAutoFoldConfig(true);
  config->m_autoFormatTableSourceEnabled = false;
  VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());
  const QString source = QStringLiteral("lead\n\n") + tableSource + QStringLiteral("\ntail\n");
  setTextAndSettle(editor, source);
  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);
  QTRY_VERIFY(!blockVisible(editor, 3));
  const QRectF foldedBand = widget->previewContext()->assignedPreviewRect();
  editCell(sheet, 1, 0, QStringLiteral("rewritten"));
  flushSheet(sheet);
  QVERIFY(editor.document()->toPlainText().contains(QStringLiteral("rewritten")));
  QVERIFY(!blockVisible(editor, 3));
  QVERIFY(widget->isVisible());
  QCOMPARE(widget->previewContext()->assignedPreviewRect().top(), foldedBand.top());
  settle(editor);
  settleFolding();
  widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto terminal = editor.document()->findBlock(widget->previewContext()->preview()->endPos() - 1);
  QVERIFY(!terminal.isVisible());
  QCOMPARE(sheetCell(sheetView(widget), 1, 0), QStringLiteral("rewritten"));

  // Undo is a new source generation: leave its caret outside the element so
  // its normal one-time auto-fold decision can restore the folded preview.
  editor.document()->undo();
  putEditorCaretInBlock(editor, editor.document()->blockCount() - 1);
  settle(editor);
  settleFolding();
  QCOMPARE(editor.document()->toPlainText(), source);
  widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  terminal = editor.document()->findBlock(widget->previewContext()->preview()->endPos() - 1);
  QVERIFY(!terminal.isVisible());
  QVERIFY(widget->isVisible());
  QCOMPARE(sheetCell(sheetView(widget), 1, 0), QStringLiteral("a"));
  QCOMPARE(widget->previewContext()->assignedPreviewRect().top(), foldedBand.top());
}

void TestInteractivePreview::testTerminalCaretMovesToVisibleFoldHeader_data() {
  QTest::addColumn<bool>("gutter");
  QTest::addColumn<int>("column");
  QTest::newRow("direct-preserve") << false << 3;
  QTest::newRow("direct-clamp") << false << 20;
  QTest::newRow("gutter-preserve") << true << 3;
  QTest::newRow("gutter-clamp") << true << 20;
}

void TestInteractivePreview::testTerminalCaretMovesToVisibleFoldHeader() {
  QFETCH(bool, gutter);
  QFETCH(int, column);
  auto config = makeAutoFoldConfig(false);
  config->m_autoFormatTableSourceEnabled = false;
  VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QStringLiteral("lead\n\n| h |\n| --- |\n"
                                          "| a much longer body |\n\ntail\n"));
  const auto first = editor.document()->findBlockByNumber(2);
  const auto last = editor.document()->findBlockByNumber(4);
  QVERIFY(first.isVisible());
  QVERIFY(last.isVisible());
  QTextCursor cursor(last);
  cursor.setPosition(last.position() + column);
  editor.getTextEdit()->setTextCursor(cursor);

  if (gutter) {
    QVERIFY2(toggleFoldFromGutter(editor, 2, 4), "could not reach the gutter folding marker");
  } else {
    QVERIFY(editor.foldAtCursor());
  }
  QVERIFY(!last.isVisible());
  cursor = editor.getTextEdit()->textCursor();
  QVERIFY(cursor.block().isVisible());
  QCOMPARE(cursor.blockNumber(), first.blockNumber());
  QCOMPARE(cursor.positionInBlock(), qMin(column, first.length() - 1));
}

void TestInteractivePreview::testUnfoldDoesNotScrollToCaret_data() {
  QTest::addColumn<bool>("gutter");
  QTest::addColumn<bool>("offscreen");
  QTest::addColumn<int>("profile");
  QTest::newRow("command-visible") << false << false << 0;
  QTest::newRow("command-offscreen") << false << true << 0;
  QTest::newRow("gutter-visible") << true << false << 0;
  QTest::newRow("gutter-offscreen") << true << true << 0;
  QTest::newRow("concealed-command-offscreen") << false << true << 1;
  QTest::newRow("concealed-gutter-offscreen") << true << true << 1;
  QTest::newRow("demo-command-offscreen") << false << true << 2;
  QTest::newRow("demo-gutter-caret-above") << true << true << 2;
  QTest::newRow("demo-gutter-visible") << true << false << 2;
}

void TestInteractivePreview::testUnfoldDoesNotScrollToCaret() {
  QFETCH(bool, gutter);
  QFETCH(bool, offscreen);
  QFETCH(int, profile);
  auto config = makeAutoFoldConfig(false);
  config->m_autoFormatTableSourceEnabled = profile == 2;
  if (profile != 0) {
    for (const auto kind :
         {MarkdownConcealElement::EmphasisMarkers, MarkdownConcealElement::StrongMarkers,
          MarkdownConcealElement::StrikethroughMarkers, MarkdownConcealElement::MarkMarkers,
          MarkdownConcealElement::InlineCodeMarkers, MarkdownConcealElement::LinkSyntax,
          MarkdownConcealElement::HeadingMarkers, MarkdownConcealElement::InlineFormulaMarkers}) {
      config->m_concealRules.set(kind, MarkdownConcealHideSyntax{});
    }
  }
  if (profile == 2) {
    config->m_textEditorConfig->m_inputMode = InputMode::ViMode;
    config->m_textEditorConfig->m_lineSpacing = 1.25;
    config->m_autoNumberOrderedListsEnabled = true;
  }
  const QString table = profile == 0
                            ? QLatin1String(c_table)
                            : QStringLiteral("| h1 | h2 |\n| --- | --- |\n| `a` | **b** |\n");
  VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QStringLiteral("before\n").repeated(20) + table +
                               QStringLiteral("\nafter\n").repeated(150));
  if (profile == 2) {
    // Let the demo's source formatter finish before measuring a visibility-only action.
    QTest::qWait(600);
    settle(editor);
  }
  editor.activateWindow();
  QApplication::setActiveWindow(&editor);
  auto textEdit = editor.getTextEdit();
  textEdit->setFocus();
  QTRY_VERIFY(textEdit->hasFocus());
  auto doc = editor.document();
  const auto first = doc->findBlockByNumber(20);
  const auto last = doc->findBlockByNumber(22);
  textEdit->setTextCursor(QTextCursor(first));
  QVERIFY(editor.foldAtCursor());
  QTRY_VERIFY(!last.isVisible());
  auto vbar = textEdit->verticalScrollBar();
  vbar->setValue(qRound(doc->documentLayout()->blockBoundingRect(first).top()) -
                 textEdit->viewport()->height() / 3);
  QTRY_VERIFY(singlePreviewWidget(editor) && singlePreviewWidget(editor)->isVisible());
  settleFolding();

  // A gutter click can unfold a visible table without moving a distant caret.
  // The command instead operates on its own off-screen fold header.
  const auto caretBlock =
      gutter && offscreen ? doc->findBlockByNumber(profile == 2 ? 0 : 200) : first;
  QTextCursor cursor(caretBlock);
  cursor.setPosition(caretBlock.position() + 1);
  cursor.setPosition(caretBlock.position() + 3, QTextCursor::KeepAnchor);
  textEdit->setTextCursor(cursor);
  QCoreApplication::processEvents();
  const int headerY = qRound(doc->documentLayout()->blockBoundingRect(first).top());
  vbar->setValue(!gutter && offscreen ? headerY + textEdit->viewport()->height()
                                      : headerY - textEdit->viewport()->height() / 3);
  settleFolding();
  const int scroll = vbar->value();
  QVERIFY(scroll > vbar->minimum() && scroll < vbar->maximum());
  QCOMPARE(!textEdit->viewport()->rect().intersects(textEdit->cursorRect()), offscreen);
  const QString source = doc->toPlainText();
  const bool modified = doc->isModified();
  const bool undoAvailable = doc->isUndoAvailable();

  if (gutter) {
    QVERIFY(toggleFoldFromGutter(editor, first.blockNumber(), last.blockNumber()));
  } else {
    QVERIFY(editor.unfoldAtCursor());
  }
  QVERIFY(last.isVisible());
  QCOMPARE(textEdit->textCursor().position(), cursor.position());
  QCOMPARE(textEdit->textCursor().anchor(), cursor.anchor());
  QCOMPARE(vbar->value(), scroll);
  // The demo can publish another highlight after visible source changes. That
  // passive completion must not undo the unfold's viewport guarantee either.
  settle(editor);
  QCOMPARE(vbar->value(), scroll);
  QCOMPARE(textEdit->textCursor().position(), cursor.position());
  QCOMPARE(textEdit->textCursor().anchor(), cursor.anchor());
  QCOMPARE(doc->toPlainText(), source);
  QCOMPARE(doc->isModified(), modified);
  QCOMPARE(doc->isUndoAvailable(), undoAvailable);
}

void TestInteractivePreview::testConcealNavigationKeepsCaretVisible_data() {
  QTest::addColumn<bool>("vi");
  QTest::addColumn<bool>("deferred");
  QTest::addColumn<bool>("supersede");
  QTest::newRow("normal") << false << false << false;
  QTest::newRow("vi") << true << false << false;
  QTest::newRow("normal-deferred") << false << true << false;
  QTest::newRow("vi-deferred") << true << true << false;
  QTest::newRow("latest-deferred-caret") << false << true << true;
}

void TestInteractivePreview::testConcealNavigationKeepsCaretVisible() {
  QFETCH(bool, vi);
  QFETCH(bool, deferred);
  QFETCH(bool, supersede);
  auto config = makeConfig();
  config->m_textEditorConfig->m_inputMode = vi ? InputMode::ViMode : InputMode::NormalMode;
  config->m_concealRules.set(MarkdownConcealElement::LinkUrl);
  const QString url = QStringLiteral("https://example.test/") + QString(800, QLatin1Char('a'));
  const QString source = QStringLiteral("before\n").repeated(20) + QStringLiteral("[link](") + url +
                         QStringLiteral(") tail\n") + QStringLiteral("after\n").repeated(100);
  VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());
  editor.resize(450, 260);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  editor.activateWindow();
  QApplication::setActiveWindow(&editor);
  setTextAndSettle(editor, source);
  auto edit = editor.getTextEdit();
  edit->setFocus();
  QTRY_VERIFY(edit->hasFocus());
  const auto block = editor.document()->findBlockByNumber(20);
  const int end = source.indexOf(url) + url.size();
  QTextCursor cursor(editor.document());
  cursor.setPosition(end);
  edit->setTextCursor(cursor);
  settleFolding();
  QCOMPARE(block.layout()->lineCount(), 1);
  auto bar = edit->verticalScrollBar();
  bar->setValue(bar->value() + edit->cursorRect().bottom() - edit->viewport()->height() + 4);
  QCoreApplication::processEvents();
  QVERIFY(edit->viewport()->rect().intersects(edit->cursorRect()));
  QVERIFY(edit->cursorRect().bottom() > edit->viewport()->height() * 3 / 4);
  const bool modified = editor.document()->isModified();
  const bool undoAvailable = editor.document()->isUndoAvailable();
  auto enterUrl = [&]() {
    if (vi) {
      QTest::keyClicks(edit, QStringLiteral("h"));
    } else {
      QTest::keyClick(edit, Qt::Key_Left);
    }
  };
  bool entered = false;
  bool superseded = false;
  bool deferredAtRequest = false;
  QMetaObject::Connection connection;
  if (deferred) {
    connection = connect(editor.document()->documentLayout(), &QAbstractTextDocumentLayout::update,
                         &editor, [&](const QRectF &) {
                           if (!editor.documentLayout()->isBusy()) {
                             return;
                           }
                           if (!entered) {
                             entered = true;
                             enterUrl();
                             deferredAtRequest = block.layout()->lineCount() == 1;
                           } else if (supersede && !superseded && block.layout()->lineCount() > 1) {
                             superseded = true;
                             auto latest = edit->textCursor();
                             latest.setPosition(end - 2);
                             edit->setTextCursor(latest);
                           }
                         });
    editor.resize(editor.width() + 20, editor.height());
    QTRY_VERIFY(entered);
    QVERIFY(deferredAtRequest);
  } else {
    enterUrl();
  }
  QTRY_VERIFY(block.layout()->lineCount() > 1);
  if (supersede) {
    QTRY_VERIFY(superseded);
  }
  QTRY_COMPARE(edit->textCursor().position(), end - (supersede ? 2 : 1));
  QTRY_VERIFY(edit->viewport()->rect().intersects(edit->cursorRect()));
  settleFolding();
  QVERIFY(edit->viewport()->rect().intersects(edit->cursorRect()));
  QCOMPARE(editor.document()->toPlainText(), source);
  QCOMPARE(editor.document()->isModified(), modified);
  QCOMPARE(editor.document()->isUndoAvailable(), undoAvailable);
  disconnect(connection);
}

void TestInteractivePreview::testGutterDragAcrossIndicators_data() {
  QTest::addColumn<bool>("startOnMarker");
  QTest::newRow("number-to-marker") << false;
  QTest::newRow("marker-to-number") << true;
}

void TestInteractivePreview::testGutterDragAcrossIndicators() {
  QFETCH(bool, startOnMarker);
  auto config = makeAutoFoldConfig(false);
  config->m_autoFormatTableSourceEnabled = false;
  VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QStringLiteral("lead\n\n| h |\n| --- |\n| body |\n\ntail\n"));
  auto border = indicatorsBorder(editor);
  QVERIFY(border);
  const auto first = editor.document()->findBlockByNumber(2);
  const auto last = editor.document()->findBlockByNumber(4);
  QTextCursor cursor(last);
  cursor.setPosition(last.position() + 3);
  editor.getTextEdit()->setTextCursor(cursor);
  const int y = editor.getTextEdit()->cursorRect(QTextCursor(first)).center().y();
  const QPoint marker(border->width() - 3, y);
  const QPoint number(4, y);
  auto send = [border](QEvent::Type p_type, const QPoint &p_pos, Qt::MouseButton p_button,
                       Qt::MouseButtons p_buttons) {
    QMouseEvent event(p_type, p_pos, border->mapToGlobal(p_pos), p_button, p_buttons,
                      Qt::NoModifier);
    QCoreApplication::sendEvent(border, &event);
  };
  const auto press = startOnMarker ? marker : number;
  const auto release = startOnMarker ? number : marker;
  send(QEvent::MouseMove, press, Qt::NoButton, Qt::NoButton);
  QTest::qWait(350);
  send(QEvent::MouseButtonPress, press, Qt::LeftButton, Qt::LeftButton);
  send(QEvent::MouseMove, release, Qt::NoButton, Qt::LeftButton);
  QTest::qWait(350);
  send(QEvent::MouseButtonRelease, release, Qt::LeftButton, Qt::NoButton);
  QVERIFY(last.isVisible());
  if (startOnMarker) {
    QCOMPARE(editor.getTextEdit()->textCursor().position(), cursor.position());
  } else {
    QCOMPARE(editor.getTextEdit()->textCursor().anchor(), first.position());
    QCOMPARE(editor.getTextEdit()->textCursor().position(), first.next().position());
  }

  // The completed gesture must not leave the editor selecting on a later move.
  const auto settled = editor.getTextEdit()->textCursor();
  QTest::mouseMove(editor.getTextEdit()->viewport(),
                   editor.getTextEdit()->cursorRect(QTextCursor(last)).center());
  QCOMPARE(editor.getTextEdit()->textCursor().position(), settled.position());
  QCOMPARE(editor.getTextEdit()->textCursor().anchor(), settled.anchor());
  QVERIFY(toggleFoldFromGutter(editor, 2, 4));
  QVERIFY(!last.isVisible());
}

void TestInteractivePreview::testSheetEscapeUsesVisibleSource_data() {
  QTest::addColumn<bool>("folded");
  QTest::addColumn<bool>("atEnd");
  QTest::newRow("expanded-following") << false << false;
  QTest::newRow("folded-following") << true << false;
  QTest::newRow("expanded-eof") << false << true;
  QTest::newRow("folded-eof") << true << true;
}

void TestInteractivePreview::testSheetEscapeUsesVisibleSource() {
  QFETCH(bool, folded);
  QFETCH(bool, atEnd);
  auto config = makeAutoFoldConfig(folded);
  config->m_autoFormatTableSourceEnabled = false;
  VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QStringLiteral("lead\n\n") + QString::fromLatin1(c_table).trimmed() +
                               (atEnd ? QString() : QStringLiteral("\n\ntail\n")));
  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);
  const auto first = editor.document()->findBlockByNumber(2);
  const auto last = editor.document()->findBlockByNumber(4);
  QTRY_COMPARE(last.isVisible(), !folded);
  const auto anchor = folded ? first : last;
  const int anchorEnd = anchor.position() + anchor.length() - 1;

  sheet->setFocus();
  putCaretIn(sheet, 0, 1);
  QTest::keyClick(sheet, Qt::Key_Up);
  QTRY_VERIFY(editor.getTextEdit()->hasFocus());
  QCOMPARE(editor.getTextEdit()->textCursor().position(), anchorEnd);
  QVERIFY(editor.getTextEdit()->textCursor().block().isVisible());

  sheet->setFocus();
  putCaretIn(sheet, 1, 1);
  QTest::keyClick(sheet, Qt::Key_Down);
  QTRY_VERIFY(editor.getTextEdit()->hasFocus());
  QCOMPARE(editor.getTextEdit()->textCursor().position(),
           atEnd ? anchorEnd : last.next().position());
  QVERIFY(editor.getTextEdit()->textCursor().block().isVisible());
}

void TestInteractivePreview::testAutoFoldIsOptional() {
  VMarkdownEditor editor(makeAutoFoldConfig(false), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_table) + QStringLiteral("\ntail\n"));
  QVERIFY(singlePreviewWidget(editor));

  settleFolding();
  QVERIFY(blockVisible(editor, 1));

  settle(editor);
  settleFolding();
  QVERIFY(blockVisible(editor, 1));
}

// Any source caret after the header, including the terminal row, vetoes folding.
void TestInteractivePreview::testCaretInsideKeepsTheSourceOpen_data() {
  QTest::addColumn<int>("caretBlock");
  QTest::newRow("interior") << 1;
  QTest::newRow("terminal") << 2;
}

void TestInteractivePreview::testCaretInsideKeepsTheSourceOpen() {
  QFETCH(int, caretBlock);
  VMarkdownEditor editor(makeAutoFoldConfig(true), QSharedPointer<TextEditorParameters>::create());

  // Shown before the text, so the first parse generation already has a
  // viewport to realize the preview into. See setTextAndSettle(): this test
  // cannot use that helper because the caret has to be placed BEFORE the
  // generation lands, so the setText/settle pair is spelled out here.
  editor.resize(600, 400);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));

  // The caret is placed before the parse generation lands, so the very first
  // decision sees it inside the table.
  editor.setText(QLatin1String(c_table) + QStringLiteral("\ntail\n"));
  putEditorCaretInBlock(editor, caretBlock);
  settle(editor);
  settleFolding();

  QVERIFY(singlePreviewWidget(editor));
  QVERIFY2(blockVisible(editor, caretBlock), "the caret's own line was folded away");
  QCOMPARE(editor.getTextEdit()->textCursor().blockNumber(), caretBlock);

  // Moving the caret away does not re-decide it.
  putEditorCaretInBlock(editor, editor.document()->blockCount() - 1);
  settle(editor);
  settleFolding();
  QVERIFY(blockVisible(editor, 1));
}

// Editing a cell through the sheet rewrites the whole table source, which
// destroys its folding range. The source must not expand, not even for one
// event-loop turn.
void TestInteractivePreview::testFoldSurvivesASheetCellEdit() {
  auto config = makeAutoFoldConfig(true);
  VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_table) + QStringLiteral("\ntail\n"));

  settleFolding();
  QVERIFY(!blockVisible(editor, 1));

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);

  // The folded-line background band is an extra selection: a collapsed cursor
  // on the folded range's first block. ExtraSelectionMgr coalesces through a
  // 200ms timer, so let it land - that is the state a user typing into an
  // already folded table starts from.
  const auto &theme = config->m_textEditorConfig->m_theme;
  QVERIFY(theme);
  const QColor foldedBackground =
      theme->editorStyle(Theme::FoldedFoldingRangeLine).backgroundColor();
  QVERIFY(foldedBackground.isValid());

  auto foldedBandBlocks = [&editor, &foldedBackground]() {
    QVector<int> blocks;
    const auto selections = editor.getTextEdit()->extraSelections();
    for (const auto &selection : selections) {
      // Discriminated by colour: the cursor line is a full-width band too.
      if (selection.cursor.hasSelection() ||
          !selection.format.hasProperty(QTextFormat::FullWidthSelection) ||
          selection.format.background().color() != foldedBackground) {
        continue;
      }
      blocks.append(selection.cursor.blockNumber());
    }
    return blocks;
  };

  QTRY_COMPARE(foldedBandBlocks(), QVector<int>() << 0);

  editCell(sheet, 1, 0, QStringLiteral("zz"));
  // Not flushSheet(): the write-back is synchronous inside the focus-out
  // delivery, and no event loop may run before the assertions below, or the
  // 200ms coalescing timer could repair the band on its own and hide a missing
  // synchronous flush.
  {
    QFocusEvent out(QEvent::FocusOut);
    QCoreApplication::sendEvent(sheet, &out);
  }
  QVERIFY(editor.document()->toPlainText().contains(QStringLiteral("zz")));

  // Immediately after the write-back, before any parse could have run.
  QVERIFY2(!blockVisible(editor, 1), "the rewritten table expanded");

  // The rewrite replaces the table in place starting exactly at the band's
  // position, so Qt drags the applied cursor past the inserted text, onto the
  // table's last block. TextFolding does rebuild the list when the range is
  // dropped and restored, but ExtraSelectionMgr would only apply it 200ms later
  // - one visible blink per keystroke - unless restoreFoldAfterPreviewRewrite()
  // flushes it synchronously. Without the flush this is empty: the caret which
  // the rewrite moved forces an intermediate apply of a list whose folded entry
  // had already been dropped.
  QCOMPARE(foldedBandBlocks(), QVector<int>() << 0);

  QCoreApplication::processEvents();

  settle(editor);
  settleFolding();
  QVERIFY(!blockVisible(editor, 1));
  QVERIFY(singlePreviewWidget(editor));
}

// A replacement may carry trailing whitespace, which the anchor spans but the
// parsed element does not. Both the query and the restore have to describe the
// element, otherwise a second rewrite issued before the next parse misses the
// live range.
void TestInteractivePreview::testFoldSurvivesARewriteWithTrailingBlankLines() {
  VMarkdownEditor editor(makeAutoFoldConfig(true), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QLatin1String(c_table) + QStringLiteral("\ntail\n"));

  settleFolding();
  QVERIFY(!blockVisible(editor, 1));
  QCOMPARE(factory->m_widgets.size(), 1);

  auto widget = factory->m_widgets.first();
  widget->previewContext()->requestSourceReplacement(
      QStringLiteral("| h1 | h2 |\n| --- | --- |\n| z | b |\n\n"));
  QVERIFY2(widget->m_lastResult.isAccepted(), qPrintable(widget->m_lastResult.diagnostic()));
  QVERIFY(editor.document()->toPlainText().contains(QStringLiteral("| z | b |")));
  QVERIFY2(!blockVisible(editor, 1), "the restored range missed the trimmed extent");
  // The terminal row is hidden, but the following blank line is outside the
  // trimmed element. An untrimmed restore would hide that blank line as well.
  QVERIFY(!blockVisible(editor, 2));
  QVERIFY2(blockVisible(editor, 3), "the restore used the anchor's untrimmed extent");

  // A second rewrite before the next parse still finds the restored range.
  widget->previewContext()->requestSourceReplacement(
      QStringLiteral("| h1 | h2 |\n| --- | --- |\n| y | b |\n\n"));
  QVERIFY2(widget->m_lastResult.isAccepted(), qPrintable(widget->m_lastResult.diagnostic()));
  QVERIFY(editor.document()->toPlainText().contains(QStringLiteral("| y | b |")));
  QVERIFY(!blockVisible(editor, 1));
  QVERIFY(!blockVisible(editor, 2));
  QVERIFY(blockVisible(editor, 3));

  // And the next parse agrees with the extent the restore used.
  settle(editor);
  settleFolding();
  QVERIFY(!blockVisible(editor, 1));
  QVERIFY(!blockVisible(editor, 2));
  QVERIFY(blockVisible(editor, 3));
}

// The property the user actually reports: not "is it folded afterwards", but
// "was it ever *painted* open".
//
// This one is a floor, not the discriminator. Measurement showed it already
// held before the fix - Qt coalesces the whole edit into a single repaint, so
// no paint ever observed the interval during which the source was expanded.
// testNoDocumentSizeIsPublishedForTheOpenSource() below is what actually
// caught the flash, and what actually fails without the fix. This one pins that
// no future change starts forcing a repaint or spinning an event loop across
// the rewrite, which would make that interval visible.
void TestInteractivePreview::testNoPaintObservesTheOpenSourceDuringACellEdit() {
  auto config = makeAutoFoldConfig(true);
  VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 400);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));

  setTextAndSettle(editor, QLatin1String(c_table) + QStringLiteral("\ntail\n"));
  settleFolding();
  QVERIFY(!blockVisible(editor, 1));

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);

  // Drain everything the initial fold owes before arming, so only paints caused
  // by the cell edit are counted.
  settle(editor);
  settleFolding();

  OpenSourcePaintProbe probe(&editor, 1);
  editor.getTextEdit()->viewport()->installEventFilter(&probe);

  editCell(sheet, 1, 0, QStringLiteral("zz"));
  {
    QFocusEvent out(QEvent::FocusOut);
    QCoreApplication::sendEvent(sheet, &out);
  }
  QVERIFY(editor.document()->toPlainText().contains(QStringLiteral("zz")));
  QVERIFY2(!blockVisible(editor, 1), "the rewritten table expanded");
  QVERIFY2(probe.m_openPaints == 0,
           "a paint was delivered while the rewritten source was still expanded");

  // And across the parse which follows, where updateFoldingRegions() drops and
  // recreates the range.
  settle(editor);
  settleFolding();
  QVERIFY(!blockVisible(editor, 1));

  // A zero count only means something if paints were delivered at all.
  QVERIFY2(probe.m_paints > 0, "the viewport never repainted - the probe proves nothing");
  QCOMPARE(probe.m_openPaints, 0);

  editor.getTextEdit()->viewport()->removeEventFilter(&probe);
}

// The flash the user reports, measured where it actually is.
//
// A paint never observes the expanded source - Qt coalesces the whole edit into
// one repaint - but the DOCUMENT SIZE did. TextFolding maintains itself from
// contentsChange, which Qt emits BEFORE it hands the change to the layout
// (QTextDocumentPrivate::finishEdit()), so a restore made after
// endEditBlock() returns is one layout pass too late: documentChanged() has
// already run over a document whose folded-away rows were visible again, and
// TextDocumentLayout published documentSizeChanged() for that taller document.
// Every consumer of it - the scroll range, the preview geometry, anything
// tracking the document height - saw the table open and then closed again.
// The layout update signal is the stricter probe: TextFolding's own dirty
// notification is synchronous, so it catches an expanded layout even when the
// overall document size happens not to change.
//
// The restore runs inside the same contentsChange emission. Any published
// size describes the folded document; unchanged geometry need not emit a size.
void TestInteractivePreview::testNoDocumentSizeIsPublishedForTheOpenSource() {
  VMarkdownEditor editor(makeAutoFoldConfig(true), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 400);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  setTextAndSettle(editor, QLatin1String(c_table) + QStringLiteral("\ntail\n"));
  settleFolding();
  QVERIFY(!blockVisible(editor, 1));

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);

  // Drain what the initial fold owes, so only the cell edit is measured.
  settle(editor);
  settleFolding();

  const QTextBlock firstSourceBlock = editor.document()->findBlockByNumber(0);
  const QTextBlock interiorSourceBlock = editor.document()->findBlockByNumber(1);
  const QTextBlock lastSourceBlock = editor.document()->findBlockByNumber(2);

  int layoutUpdates = 0;
  int openLayoutUpdates = 0;
  QObject::connect(editor.document()->documentLayout(), &QAbstractTextDocumentLayout::update,
                   &editor, [&layoutUpdates, &openLayoutUpdates, &editor](const QRectF &) {
                     ++layoutUpdates;
                     if (blockVisible(editor, 1)) {
                       ++openLayoutUpdates;
                     }
                   });

  int contentChanges = 0;
  int openContentChanges = 0;
  QObject::connect(
      editor.document(), &QTextDocument::contentsChange, &editor,
      [&contentChanges, &openContentChanges, &editor](int, int p_charsRemoved, int p_charsAdded) {
        if (p_charsRemoved == 0 && p_charsAdded == 0) {
          return;
        }
        ++contentChanges;
        if (blockVisible(editor, 1)) {
          ++openContentChanges;
        }
      });
  int openPublications = 0;
  QObject::connect(editor.document()->documentLayout(),
                   &QAbstractTextDocumentLayout::documentSizeChanged, &editor,
                   [&openPublications, &editor](const QSizeF &) {
                     if (blockVisible(editor, 1)) {
                       ++openPublications;
                     }
                   });

  editCell(sheet, 1, 0, QStringLiteral("zz"));
  {
    QFocusEvent out(QEvent::FocusOut);
    QCoreApplication::sendEvent(sheet, &out);
  }
  QVERIFY(editor.document()->toPlainText().contains(QStringLiteral("| zz | b |")));
  QVERIFY(!blockVisible(editor, 1));
  QVERIFY(editor.document()->findBlockByNumber(0) == firstSourceBlock);
  QVERIFY(editor.document()->findBlockByNumber(1) == interiorSourceBlock);
  QVERIFY(editor.document()->findBlockByNumber(2) == lastSourceBlock);

  QVERIFY2(layoutUpdates > 0, "the layout emitted no update - the probe proves nothing");
  QVERIFY2(openLayoutUpdates == 0,
           "the layout published an update while the rewritten source was expanded");

  QVERIFY2(contentChanges > 0,
           "the document emitted no non-empty change - the probe proves nothing");
  QVERIFY2(openContentChanges == 0, "a contentsChange observer saw the rewritten source expanded");
  // layoutUpdates/contentChanges above are the positive probes: the edit was
  // observed. Equal geometry may emit no size signal; any emitted size must
  // still describe the folded document.
  QVERIFY2(openPublications == 0,
           "a document size was published while the rewritten source was expanded");

  settle(editor);
  settleFolding();
  QVERIFY(!blockVisible(editor, 1));
  QCOMPARE(openPublications, 0);
}

// The same continuity, for an HTML-backed table. Its folding region comes from
// the scanner's own span rather than from the HTML block node, and its commit
// re-serializes tags instead of pipes, so neither the query nor the restore
// extent is shared with the Markdown path.
void TestInteractivePreview::testFoldSurvivesASheetCellEditInAnHtmlTable() {
  VMarkdownEditor editor(makeAutoFoldConfig(true), QSharedPointer<TextEditorParameters>::create());

  // Blocks: 0..4 the table, 5 "", 6 "tail", 7 "".
  setTextAndSettle(editor, QStringLiteral("<table>\n"
                                          "<tr><th>a</th></tr>\n"
                                          "<tr><td>b</td></tr>\n"
                                          "<tr><td>c</td></tr>\n"
                                          "</table>\n\n"
                                          "tail\n"));
  settleFolding();

  QCOMPARE(editor.document()->findBlockByNumber(0).text(), QStringLiteral("<table>"));
  QCOMPARE(editor.document()->findBlockByNumber(4).text(), QStringLiteral("</table>"));
  QVERIFY2(!blockVisible(editor, 2), "the HTML table's source did not fold");

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);

  // Row 1 is the first body row; its only cell holds "b".
  editCell(sheet, 1, 0, QStringLiteral("zz"));
  {
    QFocusEvent out(QEvent::FocusOut);
    QCoreApplication::sendEvent(sheet, &out);
  }
  QVERIFY2(editor.document()->toPlainText().contains(QStringLiteral("zz")),
           qPrintable(editor.document()->toPlainText()));

  // Immediately after the synchronous write-back, before any parse.
  QVERIFY2(!blockVisible(editor, 2), "the rewritten HTML table expanded");

  settle(editor);
  settleFolding();
  QVERIFY2(!blockVisible(editor, 2), "the parse lost the HTML table's fold");
  QVERIFY(singlePreviewWidget(editor));
}

// A merge converts a pipe table into HTML, so the replacement is longer, has a
// different shape and a different backing than the source it replaces. It is
// driven through the real context-menu action rather than a synthetic
// requestSourceReplacement(), so the sheet mutation, the arming and the
// debounced write-back are all the ones a user gets.
void TestInteractivePreview::testFoldSurvivesAMergeAction() {
  VMarkdownEditor editor(makeAutoFoldConfig(true), QSharedPointer<TextEditorParameters>::create());
  editor.resize(700, 500);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));

  setTextAndSettle(editor, QLatin1String(c_table) + QStringLiteral("\ntail\n"));
  settleFolding();
  QVERIFY2(!blockVisible(editor, 1), "the table did not fold");

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);
  QTextTable *table = sheetTable(sheet);
  QVERIFY(table);

  // A rectangle across the two cells of the body row. It survives the sheet's
  // selection clamp precisely so Merge can read it.
  QTextCursor selection = table->cellAt(1, 0).firstCursorPosition();
  selection.setPosition(table->cellAt(1, 1).lastCursorPosition().position(),
                        QTextCursor::KeepAnchor);
  sheet->setTextCursor(selection);
  QCoreApplication::processEvents();
  QVERIFY2(sheet->textCursor().hasComplexSelection(), "the rectangle did not survive the clamp");

  OpenSourcePaintProbe probe(&editor, 1);
  editor.getTextEdit()->viewport()->installEventFilter(&probe);

  // contextMenuEvent() runs QMenu::exec(), so the action has to be triggered
  // from inside that nested loop, and the loop has to be left on EVERY path or
  // sendEvent() below never returns. Strictly INSIDE the rectangle: a click
  // outside it retargets the caret and collapses it before Merge is offered.
  const QPoint inside = sheet->cursorRect(table->cellAt(1, 1).firstCursorPosition()).center();
  bool merged = false;
  auto driveMenu = [&merged](int p_attemptsLeft, auto &&p_self) -> void {
    auto popup = qobject_cast<QMenu *>(QApplication::activePopupWidget());
    if (!popup) {
      // The menu is shown before exec() spins its loop, so this should not
      // happen; retry a bounded number of times rather than hang if it does.
      if (p_attemptsLeft > 0) {
        QTimer::singleShot(10, [p_attemptsLeft, &p_self]() { p_self(p_attemptsLeft - 1, p_self); });
      } else {
        QApplication::closeAllWindows();
      }
      return;
    }

    QAction *merge =
        popup->findChild<QAction *>(QStringLiteral("MergeCells"), Qt::FindChildrenRecursively);
    if (merge && merge->isEnabled()) {
      merge->trigger();
      merged = true;
    }

    popup->close();
  };
  QTimer::singleShot(0, sheet, [&driveMenu]() { driveMenu(20, driveMenu); });

  QContextMenuEvent menuEvent(QContextMenuEvent::Mouse, inside,
                              sheet->viewport()->mapToGlobal(inside));
  QCoreApplication::sendEvent(sheet->viewport(), &menuEvent);
  QVERIFY2(merged, "the Merge action was never triggered");

  // The merge is written back through the sheet's own commit, which the merge
  // arms rather than performs, so let it land.
  QTRY_VERIFY_WITH_TIMEOUT(editor.document()->toPlainText().contains(QStringLiteral("colspan")),
                           c_commitDebounceMs + 200);

  settle(editor);
  settleFolding();
  QVERIFY2(!blockVisible(editor, 1), "the merged table lost its fold");
  QVERIFY2(probe.m_paints > 0, "the viewport never repainted - the probe proves nothing");
  QVERIFY2(probe.m_openPaints == 0, "a paint observed the merged table's source expanded");

  editor.getTextEdit()->viewport()->removeEventFilter(&probe);
}

// A table under a blockquote carries a container prefix on every line, and the
// quote itself is a folding region coextensive with the table. The de-duplication
// which resolves that has never been exercised across a rewrite.
void TestInteractivePreview::testFoldSurvivesASheetCellEditInABlockquotedTable() {
  VMarkdownEditor editor(makeAutoFoldConfig(true), QSharedPointer<TextEditorParameters>::create());

  // Blocks: 0..2 the quoted table, 3 "", 4 "tail", 5 "".
  setTextAndSettle(editor, QStringLiteral("> | h1 | h2 |\n> | --- | --- |\n> | a | b |\n"
                                          "\ntail\n"));
  settleFolding();
  QVERIFY2(!blockVisible(editor, 1), "the quoted table's source did not fold");

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);

  editCell(sheet, 1, 0, QStringLiteral("zz"));
  {
    QFocusEvent out(QEvent::FocusOut);
    QCoreApplication::sendEvent(sheet, &out);
  }
  // The replacement keeps the "> " prefix, or it would be refused outright.
  QVERIFY2(editor.document()->toPlainText().contains(QStringLiteral("> | zz | b |")),
           qPrintable(editor.document()->toPlainText()));

  QVERIFY2(!blockVisible(editor, 1), "the rewritten quoted table expanded");

  settle(editor);
  settleFolding();
  QVERIFY2(!blockVisible(editor, 1), "the parse lost the quoted table's fold");
}

// What a user typing actually hits: the commit is fired by the 3000 ms idle
// timer, from the event loop, with the sheet still focused - not from a
// focus-out inside a call the test controls. Every other fold test here drives
// the focus-out path.
void TestInteractivePreview::testFoldSurvivesADebouncedCommit() {
  VMarkdownEditor editor(makeAutoFoldConfig(true), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 400);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));

  setTextAndSettle(editor, QLatin1String(c_table) + QStringLiteral("\ntail\n"));
  settleFolding();
  QVERIFY2(!blockVisible(editor, 1), "the table did not fold");

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);
  sheet->setFocus();
  QVERIFY2(sheet->hasFocus(), "the sheet did not take the focus");

  settle(editor);
  settleFolding();

  OpenSourcePaintProbe probe(&editor, 1);
  editor.getTextEdit()->viewport()->installEventFilter(&probe);

  editCell(sheet, 1, 0, QStringLiteral("zz"));

  // No flushSheet(): the debounce is the point.
  QTRY_VERIFY_WITH_TIMEOUT(editor.document()->toPlainText().contains(QStringLiteral("| zz | b |")),
                           c_commitDebounceMs + 200);
  QVERIFY2(!blockVisible(editor, 1), "the debounced commit expanded the source");
  QVERIFY2(probe.m_openPaints == 0,
           "a paint observed the source expanded during the debounced commit");

  settle(editor);
  settleFolding();
  QVERIFY2(!blockVisible(editor, 1), "the parse after a debounced commit lost the fold");
  QVERIFY2(probe.m_paints > 0, "the viewport never repainted - the probe proves nothing");
  QCOMPARE(probe.m_openPaints, 0);

  editor.getTextEdit()->viewport()->removeEventFilter(&probe);
}

// A rewrite which changes the row count shifts every range below it. Those
// ranges must keep their fold state, which is what the live-position
// reconciliation buys.
void TestInteractivePreview::testRewriteKeepsAFoldedTableBelowFolded() {
  VMarkdownEditor editor(makeAutoFoldConfig(true), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor,
                   QLatin1String(c_table) + QStringLiteral("\ntail\n\n") + QLatin1String(c_table));

  settleFolding();
  QCOMPARE(factory->m_widgets.size(), 2);
  // The second table starts at block 5: 0..2 table, 3 blank, 4 tail, 5..7.
  QVERIFY2(!blockVisible(editor, 1), "the first table did not fold");
  QVERIFY2(!blockVisible(editor, 7), "the second table did not fold");

  auto first = firstWidgetBySource(factory);
  QVERIFY(first);
  first->previewContext()->requestSourceReplacement(
      QStringLiteral("| h1 | h2 |\n| --- | --- |\n| a | b |\n| c | d |"));
  QVERIFY2(first->m_lastResult.isAccepted(), qPrintable(first->m_lastResult.diagnostic()));

  // Everything below moved down by one block.
  QVERIFY(!blockVisible(editor, 1));
  QVERIFY2(!blockVisible(editor, 8), "the table below the rewrite lost its fold");

  settle(editor);
  settleFolding();
  QVERIFY(!blockVisible(editor, 1));
  QVERIFY(!blockVisible(editor, 8));
}

// A region left open for the caret stays open across its own rewrite: the
// rewrite restores what was there, not what the option would have chosen.
void TestInteractivePreview::testCaretSkippedTableStaysOpenAcrossARewrite() {
  VMarkdownEditor editor(makeAutoFoldConfig(true), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));

  editor.setText(QLatin1String(c_table) + QStringLiteral("\ntail\n"));
  putEditorCaretInBlock(editor, 1);
  settle(editor);
  settleFolding();

  QCOMPARE(factory->m_widgets.size(), 1);
  QVERIFY(blockVisible(editor, 1));

  auto widget = factory->m_widgets.first();
  widget->previewContext()->requestSourceReplacement(
      QStringLiteral("| h1 | h2 |\n| --- | --- |\n| z | b |"));
  QVERIFY2(widget->m_lastResult.isAccepted(), qPrintable(widget->m_lastResult.diagnostic()));
  QVERIFY(blockVisible(editor, 1));

  putEditorCaretInBlock(editor, editor.document()->blockCount() - 1);
  settle(editor);
  settleFolding();
  QVERIFY2(blockVisible(editor, 1), "the rewrite folded a region which was open");
}

// With text folding switched off there is no gutter to unfold with, so nothing
// may hide source - and what the preview remembers has to survive untouched.
void TestInteractivePreview::testRewriteWhileFoldingIsDisabledKeepsTheState() {
  auto config = makeAutoFoldConfig(true);
  VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QLatin1String(c_table) + QStringLiteral("\ntail\n"));

  settleFolding();
  QVERIFY(!blockVisible(editor, 1));

  config->m_textEditorConfig->m_textFoldingEnabled = false;
  editor.setConfig(config);
  settle(editor);
  settleFolding();
  QVERIFY2(blockVisible(editor, 1), "disabling text folding left source hidden");

  auto widget = factory->m_widgets.last();
  QVERIFY(widget);
  widget->previewContext()->requestSourceReplacement(
      QStringLiteral("| h1 | h2 |\n| --- | --- |\n| z | b |"));
  QVERIFY2(widget->m_lastResult.isAccepted(), qPrintable(widget->m_lastResult.diagnostic()));
  QVERIFY(blockVisible(editor, 1));

  // Re-enabling brings back what the preview remembered.
  config->m_textEditorConfig->m_textFoldingEnabled = true;
  editor.setConfig(config);
  settle(editor);
  settleFolding();
  QVERIFY2(!blockVisible(editor, 1), "the remembered fold state was lost");
}

// Rebuilding the *renderer* of an existing element - here a widget which
// refuses the next snapshot - is not a new initial decision. The option is off
// by then, so only the state carried across the rebuild can fold it again.
void TestInteractivePreview::testFoldStateSurvivesAWidgetRebuild() {
  auto config = makeAutoFoldConfig(true);
  VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QLatin1String(c_table) + QStringLiteral("\ntail\n"));

  settleFolding();
  QVERIFY(!blockVisible(editor, 1));
  QCOMPARE(factory->m_widgets.size(), 1);

  // From now on a fresh decision would leave it open.
  config->m_autoFoldPreviewedBlocksEnabled = false;
  editor.setConfig(config);

  // Destroy every range and every entry *before* forcing the rebuild. With
  // text folding off the fold pass early-returns, so it can neither fold
  // anything nor write a state back onto the new item: the only way the
  // remembered Folded can reach the rebuilt item is createItem()'s carry.
  config->m_textEditorConfig->m_textFoldingEnabled = false;
  editor.setConfig(config);
  settle(editor);
  settleFolding();
  QVERIFY(blockVisible(editor, 1));

  // Force the remove + create rebuild: the live widget refuses the snapshot.
  factory->m_widgets.first()->m_refuseNextSetPreview = true;
  settle(editor);
  settleFolding();
  QVERIFY(factory->m_widgets.size() > 1);
  QVERIFY(blockVisible(editor, 1));

  // With the option off, only the state the rebuilt item carries can fold the
  // table when the ranges come back.
  config->m_textEditorConfig->m_textFoldingEnabled = true;
  editor.setConfig(config);
  settle(editor);
  settleFolding();
  QVERIFY2(!blockVisible(editor, 1), "the rebuilt widget lost its fold state");
}

// The fold evaluation is queued, so a fold or an unfold made from the gutter is
// not on the item yet when a rewrite arrives. The rewrite samples the live
// state instead of trusting the item, in both directions.
void TestInteractivePreview::testGutterUnfoldBeforeARewriteIsHonoured() {
  VMarkdownEditor editor(makeAutoFoldConfig(true), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));

  editor.resize(700, 500);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  setTextAndSettle(editor, QLatin1String(c_table) + QStringLiteral("\ntail\n"));

  settleFolding();
  QVERIFY(!blockVisible(editor, 1));

  // The item still remembers Folded from here on: nothing is processed between
  // the click and the rewrite.
  QVERIFY2(toggleFoldFromGutter(editor, 0, 1), "could not reach the gutter's folding marker");
  QVERIFY(blockVisible(editor, 1));

  auto widget = factory->m_widgets.last();
  QVERIFY(widget);
  widget->previewContext()->requestSourceReplacement(
      QStringLiteral("| h1 | h2 |\n| --- | --- |\n| z | b |"));
  QVERIFY2(widget->m_lastResult.isAccepted(), qPrintable(widget->m_lastResult.diagnostic()));

  QVERIFY2(blockVisible(editor, 1), "the rewrite re-folded a table the user had just opened");

  settle(editor);
  settleFolding();
  QVERIFY(blockVisible(editor, 1));
}

void TestInteractivePreview::testGutterFoldBeforeARewriteIsHonoured() {
  VMarkdownEditor editor(makeAutoFoldConfig(true), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));

  editor.resize(700, 500);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));

  // Settled unfolded by the caret rule, so the item remembers Unfolded.
  editor.setText(QLatin1String(c_table) + QStringLiteral("\ntail\n"));
  putEditorCaretInBlock(editor, 1);
  settle(editor);
  settleFolding();
  QVERIFY(blockVisible(editor, 1));

  QVERIFY2(toggleFoldFromGutter(editor, 0, 1), "could not reach the gutter's folding marker");
  QVERIFY(!blockVisible(editor, 1));

  auto widget = factory->m_widgets.last();
  QVERIFY(widget);
  widget->previewContext()->requestSourceReplacement(
      QStringLiteral("| h1 | h2 |\n| --- | --- |\n| z | b |"));
  QVERIFY2(widget->m_lastResult.isAccepted(), qPrintable(widget->m_lastResult.diagnostic()));

  QVERIFY2(!blockVisible(editor, 1), "the rewrite lost a fold the user had just made");

  settle(editor);
  settleFolding();
  QVERIFY(!blockVisible(editor, 1));
}

// Undo of a rewrite performs the inverse destructive replacement, which
// collapses the item's anchor. There is no post-edit retarget hook for it, so
// the next generation is a fresh element and the option decides again. This is
// documented behaviour, and the assertion is here to pin it down.
void TestInteractivePreview::testUndoOfARewriteReDecides() {
  VMarkdownEditor editor(makeAutoFoldConfig(true), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));

  // Deliberately left open by the caret rule.
  editor.setText(QLatin1String(c_table) + QStringLiteral("\ntail\n"));
  putEditorCaretInBlock(editor, 1);
  settle(editor);
  settleFolding();
  QVERIFY(blockVisible(editor, 1));

  auto widget = factory->m_widgets.first();
  widget->previewContext()->requestSourceReplacement(
      QStringLiteral("| h1 | h2 |\n| --- | --- |\n| z | b |"));
  QVERIFY(widget->m_lastResult.isAccepted());
  QVERIFY(blockVisible(editor, 1));

  editor.document()->undo();
  putEditorCaretInBlock(editor, editor.document()->blockCount() - 1);
  settle(editor);
  settleFolding();

  QVERIFY2(!blockVisible(editor, 1), "the documented re-decide after an undo no longer happens");

  // A redo is the same kind of destructive replacement, and re-decides the
  // same way. With the caret away from the interior, the option folds the
  // fresh element again.
  editor.document()->redo();
  putEditorCaretInBlock(editor, editor.document()->blockCount() - 1);
  settle(editor);
  settleFolding();

  QVERIFY(editor.document()->toPlainText().contains(QStringLiteral("| z | b |")));
  QVERIFY2(!blockVisible(editor, 1), "the documented re-decide after a redo no longer happens");
}

// A full replacement is a new document: every identity and every range is gone,
// so the option decides from scratch.
void TestInteractivePreview::testFullReplacementReDecides() {
  VMarkdownEditor editor(makeAutoFoldConfig(true), QSharedPointer<TextEditorParameters>::create());

  editor.setText(QLatin1String(c_table) + QStringLiteral("\ntail\n"));
  putEditorCaretInBlock(editor, 1);
  settle(editor);
  settleFolding();
  QVERIFY(blockVisible(editor, 1));

  setTextAndSettle(editor, QLatin1String(c_table) + QStringLiteral("\ntail\n"));
  settleFolding();
  QVERIFY2(!blockVisible(editor, 1), "a fresh document did not re-decide");
}

// A deleted source leaves the item alive until the next parse removes it. Its
// anchor has collapsed, so it describes no range and nothing may be folded for
// it.
void TestInteractivePreview::testDeletedSourceFoldsNothing() {
  VMarkdownEditor editor(makeAutoFoldConfig(true), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_table) + QStringLiteral("\ntail\n"));

  settleFolding();
  QVERIFY(!blockVisible(editor, 1));

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  const int start = widget->previewContext()->preview()->startPos();
  const int end = widget->previewContext()->preview()->endPos();

  QTextCursor cursor(editor.document());
  cursor.setPosition(start);
  cursor.setPosition(end, QTextCursor::KeepAnchor);
  cursor.removeSelectedText();

  settleFolding();
  settle(editor);
  settleFolding();

  QVERIFY(previewWidgets(editor).isEmpty());
  for (int i = 0; i < editor.document()->blockCount(); ++i) {
    QVERIFY2(
        blockVisible(editor, i),
        qPrintable(QStringLiteral("block %1 stayed hidden after its source was deleted").arg(i)));
  }
}

// A widget callback may spin a real nested event loop, which delivers the
// host's own queued timers. The fold evaluation must not run against a
// half-reconciled item set.
void TestInteractivePreview::testFoldRefreshIsDeferredDuringWidgetCallback() {
  VMarkdownEditor editor(makeAutoFoldConfig(true), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QLatin1String(c_table) + QStringLiteral("\ntail\n"));

  settleFolding();
  QCOMPARE(factory->m_widgets.size(), 1);
  QVERIFY(!blockVisible(editor, 1));

  auto widget = factory->m_widgets.first();
  int duringSpin = -1;
  widget->m_foldCounterSource = previewHost(editor);
  widget->m_duringSpin = [&]() { duringSpin = foldRefreshes(editor); };
  widget->m_spinOnNextSetPreview = true;

  settle(editor);
  QCOMPARE(widget->m_spinCount, 1);

  // The nested loop delivers the host's own queued timers, and the fold pass
  // owed by this very parse generation lands right in the middle of it. It must
  // decline while the item set is half reconciled.
  QVERIFY(widget->m_foldRefreshesBeforeSpin >= 0);
  QVERIFY(duringSpin >= 0);
  QCOMPARE(duringSpin, widget->m_foldRefreshesBeforeSpin);

  settleFolding();

  // And it must run afterwards, on the settled item set.
  QVERIFY2(foldRefreshes(editor) > duringSpin, "the deferred fold pass never ran");
  QCOMPARE(previewWidgets(editor).size(), 1);
  QVERIFY(!blockVisible(editor, 1));
}

// ---------------------------------------------------------------------------
// Scrolling while a preview widget has the focus
// ---------------------------------------------------------------------------

namespace {
// A table at the top, then enough filler that a caret parked at the end of the
// document is far off-screen while the sheet stays visible at the top.
QString tableAboveFiller() {
  QString text = QLatin1String(c_table);
  for (int i = 0; i < 200; ++i) {
    text += QStringLiteral("filler line %1\n").arg(i);
  }

  return text;
}

// Filler on both sides, so the sheet can be brought on screen at a scroll
// position which is neither the minimum nor the maximum.
QString tableBetweenFiller() {
  QString text;
  for (int i = 0; i < 100; ++i) {
    text += QStringLiteral("leading line %1\n").arg(i);
  }

  text += QLatin1Char('\n');
  text += QLatin1String(c_table);
  text += QLatin1Char('\n');

  for (int i = 0; i < 100; ++i) {
    text += QStringLiteral("trailing line %1\n").arg(i);
  }

  return text;
}

// Caret at the end of the document, viewport parked at the top. The minimum is
// a stable parking spot: an auto-folded source changes the scrollbar *range*,
// which would move any other value on its own.
void parkCaretOffScreenAtTop(VMarkdownEditor &p_editor) {
  auto textEdit = p_editor.getTextEdit();
  QTextCursor cursor(p_editor.document());
  cursor.movePosition(QTextCursor::End);
  textEdit->setTextCursor(cursor);

  auto vbar = textEdit->verticalScrollBar();
  vbar->setValue(vbar->minimum());
  QCoreApplication::processEvents();
}

// Scroll until the document's single preview has been realized, and return it.
//
// A preview whose reserved band is nowhere near the viewport is BOUND but not
// REALIZED: it owns a band and folds its source, but no widget has been built
// for it yet. That is the point of lazy realization, and it means a fixture
// which parks a table 100 lines down has no widget to inspect until something
// brings it on screen.
//
// The scan walks the bar rather than jumping to a computed offset because the
// band's height is an estimate until the widget exists, so the offset that
// would centre it is not knowable in advance.
PreviewWidget *scrollUntilPreviewRealized(VMarkdownEditor &p_editor) {
  auto vbar = p_editor.getTextEdit()->verticalScrollBar();
  const int span = vbar->maximum() - vbar->minimum();
  const int step = qMax(1, span / 40);

  for (int value = vbar->minimum(); value <= vbar->maximum(); value += step) {
    vbar->setValue(value);
    QCoreApplication::processEvents();
    QTest::qWait(20);
    QCoreApplication::processEvents();
    if (auto widget = singlePreviewWidget(p_editor)) {
      return widget;
    }
  }

  return nullptr;
}
} // namespace

// The reported bug: an in-place edit rewrites the source, the highlighter
// completes, and the editor scrolls to its own caret - which is nowhere near
// the sheet the user is typing in.
void TestInteractivePreview::testSheetEditDoesNotScrollToTheEditorCaret() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 300);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  setTextAndSettle(editor, tableAboveFiller());

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  QPointer<QTextEdit> sheet = sheetView(widget);
  QVERIFY(sheet);

  auto vbar = editor.getTextEdit()->verticalScrollBar();
  QVERIFY(vbar->maximum() > vbar->minimum());
  parkCaretOffScreenAtTop(editor);
  QCOMPARE(vbar->value(), vbar->minimum());

  sheet->setFocus();
  QVERIFY2(sheet->hasFocus(), "the sheet did not take the focus");

  editCell(sheet, 1, 1, QStringLiteral("changed"));

  // Let the sheet's own 3000 ms debounce fire. flushSheet() would fake a
  // FocusOut without moving the real focus, and the real focus is the very
  // thing under test here.
  QTRY_VERIFY_WITH_TIMEOUT(
      editor.document()->toPlainText().contains(QStringLiteral("| a | changed |")),
      c_commitDebounceMs + 200);
  QVERIFY(sheet);
  QVERIFY2(sheet->hasFocus(), "the commit moved the focus out of the sheet");

  // Drive the parse generation the rewrite owes. Before the fix this is where
  // the viewport jumped to the editor's caret at the end of the document.
  settle(editor);

  QVERIFY(sheet);
  QVERIFY2(sheet->hasFocus(), "the parse moved the focus out of the sheet");
  QCOMPARE(vbar->value(), vbar->minimum());
}

// The centering path is reached from cursorPositionChanged, so it is exercised
// directly: whether an edit which merely displaces the caret re-emits that
// signal is a Qt detail this guard must not rest on.
void TestInteractivePreview::testCenterCursorIsSkippedWhileASheetHasTheFocus() {
  auto config = makeConfig();
  config->m_textEditorConfig->m_centerCursor = CenterCursor::AlwaysCenter;

  VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 300);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  setTextAndSettle(editor, tableAboveFiller());

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);

  auto textEdit = editor.getTextEdit();
  auto vbar = textEdit->verticalScrollBar();
  QVERIFY(vbar->maximum() > vbar->minimum());
  parkCaretOffScreenAtTop(editor);
  QCOMPARE(vbar->value(), vbar->minimum());

  sheet->setFocus();
  QVERIFY2(sheet->hasFocus(), "the sheet did not take the focus");
  textEdit->checkCenterCursor();
  QCOMPARE(vbar->value(), vbar->minimum());

  // And it centers again as soon as the editor owns the focus.
  textEdit->setFocus();
  QVERIFY2(textEdit->hasFocus(), "the editor did not take the focus back");
  vbar->setValue(vbar->minimum());
  textEdit->checkCenterCursor();
  QVERIFY2(vbar->value() > vbar->minimum(),
           "the editor did not center on its own caret once it had the focus");
}

// Source input is navigation intent; a background parse by itself is not.
void TestInteractivePreview::testTypingRevealsOffscreenEditorCaret() {
  auto config = makeConfig();
  config->m_textEditorConfig->m_inputMode = InputMode::NormalMode;
  VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 300);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  editor.activateWindow();
  QApplication::setActiveWindow(&editor);
  setTextAndSettle(editor, tableAboveFiller());
  QVERIFY(singlePreviewWidget(editor));

  auto textEdit = editor.getTextEdit();
  textEdit->setFocus();
  QVERIFY2(textEdit->hasFocus(), "the editor did not take the focus");
  parkCaretOffScreenAtTop(editor);
  QVERIFY(!textEdit->viewport()->rect().intersects(textEdit->cursorRect()));
  QVERIFY(!textEdit->textCursor().hasSelection());
  QString expected = editor.document()->toPlainText();
  expected.insert(textEdit->textCursor().position(), QStringLiteral("typed"));

  QTest::keyClicks(textEdit, QStringLiteral("typed"));
  QCOMPARE(editor.document()->toPlainText(), expected);
  QVERIFY(textEdit->viewport()->rect().intersects(textEdit->cursorRect()));
  settle(editor);
  QVERIFY(textEdit->viewport()->rect().intersects(textEdit->cursorRect()));
}

// An arrow key at a table edge hands the focus back to the editor and puts the
// caret on the source. Escape no longer does (decision D3): it belongs to the
// sheet's input mode, which is how Vi's insert and visual modes are left.
void TestInteractivePreview::testAnEdgeArrowFromASheetHandsTheFocusBack() {
  auto config = makeConfig();
  config->m_textEditorConfig->m_centerCursor = CenterCursor::AlwaysCenter;

  VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 300);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  setTextAndSettle(editor, tableAboveFiller());

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);

  auto textEdit = editor.getTextEdit();
  auto vbar = textEdit->verticalScrollBar();
  QVERIFY(vbar->maximum() > vbar->minimum());
  parkCaretOffScreenAtTop(editor);
  QCOMPARE(vbar->value(), vbar->minimum());

  putCaretIn(sheet, 0, 1);
  sheet->setFocus();
  QVERIFY2(sheet->hasFocus(), "the sheet did not take the focus");

  // Row 0 is the first row, so Up is at the top edge.
  QTest::keyClick(sheet, Qt::Key_Up);
  QCoreApplication::processEvents();

  QVERIFY2(textEdit->hasFocus(), "the editor did not take the focus back");

  // Escape is the mode's now, and with no Vi mode installed nothing claims it:
  // the sheet keeps the focus.
  sheet->setFocus();
  QVERIFY(sheet->hasFocus());
  QTest::keyClick(sheet, Qt::Key_Escape);
  QCoreApplication::processEvents();
  QVERIFY2(sheet->hasFocus(), "Escape must no longer hand the focus back");
}

void TestInteractivePreview::testLeavingViReplaceRestoresInsertion_data() {
  QTest::addColumn<int>("destination");
  QTest::newRow("normal") << int(InputMode::NormalMode);
  QTest::newRow("vscode") << int(InputMode::VscodeMode);
}

void TestInteractivePreview::testLeavingViReplaceRestoresInsertion() {
  QFETCH(int, destination);
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QStringLiteral("abcd"));
  auto *edit = editor.getTextEdit();
  edit->setFocus();
  QTRY_VERIFY(edit->hasFocus());
  edit->moveCursor(QTextCursor::Start);
  editor.setInputMode(InputMode::ViMode);
  QTest::keyClicks(edit, QStringLiteral("R"));
  QCOMPARE(editor.getEditorMode(), EditorMode::ViModeReplace);
  QVERIFY(edit->overwriteMode());
  QTest::keyClicks(edit, QStringLiteral("x"));
  QCOMPARE(edit->toPlainText(), QStringLiteral("xbcd"));

  editor.setInputMode(static_cast<InputMode>(destination));
  QCOMPARE(editor.getEditorMode(), EditorMode::NormalModeInsert);
  QVERIFY(!edit->overwriteMode());
  QCOMPARE(edit->cursorWidth(), 1);
  QTest::keyClicks(edit, QStringLiteral("y"));
  QCOMPARE(edit->toPlainText(), QStringLiteral("xybcd"));

  QTest::keyClick(edit, Qt::Key_Insert);
  QVERIFY(edit->overwriteMode());
  editor.setInputMode(InputMode::ViMode);
  QCOMPARE(editor.getEditorMode(), EditorMode::ViModeNormal);
  QVERIFY(!edit->overwriteMode());
  QTest::keyClicks(edit, QStringLiteral("iz"));
  QCOMPARE(edit->toPlainText(), QStringLiteral("xyzbcd"));
}

void TestInteractivePreview::testViCursorBlinkingIsEditorLocal_data() {
  QTest::addColumn<int>("flashTime");
  QTest::newRow("enabled") << 760;
  QTest::newRow("disabled") << 0;
}

void TestInteractivePreview::testViCursorBlinkingIsEditorLocal() {
  QFETCH(int, flashTime);
  auto *hints = QGuiApplication::styleHints();
  const int previous = hints->cursorFlashTime();
  const auto restore = qScopeGuard([=]() { hints->setCursorFlashTime(previous); });
  hints->setCursorFlashTime(flashTime);
  QSignalSpy changed(hints, &QStyleHints::cursorFlashTimeChanged);
  QWidget window;
  QVBoxLayout layout(&window);
  VMarkdownEditor first(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  layout.addWidget(&first);
  window.resize(600, 500);
  window.show();
  QVERIFY(QTest::qWaitForWindowExposed(&window));
  auto *edit = first.getTextEdit();
  edit->setFocus();
  QTRY_VERIFY(edit->hasFocus());
  first.setInputMode(InputMode::ViMode);
  QCOMPARE(hints->cursorFlashTime(), flashTime);
  QCOMPARE(edit->cursorWidth(), 0);
  {
    auto config = makeConfig();
    config->m_textEditorConfig->m_inputMode = InputMode::ViMode;
    VMarkdownEditor second(config, QSharedPointer<TextEditorParameters>::create());
    layout.addWidget(&second);
    second.show();
    QCOMPARE(second.getEditorMode(), EditorMode::ViModeNormal);
    QCOMPARE(second.getTextEdit()->cursorWidth(), 0);
    // The empty document has a four-pixel block at its start. Check the
    // rendered cursor as well as the native width: hiding it alone isn't enough.
    const auto caretPixel = [edit]() {
      const auto rect = edit->cursorRect();
      return edit->viewport()
          ->grab(QRect(rect.x() + 1, rect.center().y(), 1, 1))
          .toImage()
          .pixelColor(0, 0);
    };
    edit->setFocus();
    QTRY_VERIFY(edit->hasFocus());
    const auto focusedColor = caretPixel();
    auto *other = second.getTextEdit();
    other->setFocus();
    QTRY_VERIFY(other->hasFocus());
    QVERIFY(caretPixel() != focusedColor);
    QTest::keyClicks(other, QStringLiteral("i"));
    QCOMPARE(other->cursorWidth(), 1);
    QCOMPARE(edit->cursorWidth(), 0);
    QCOMPARE(hints->cursorFlashTime(), flashTime);
    edit->setFocus();
    QTRY_VERIFY(edit->hasFocus());
    QCOMPARE(caretPixel(), focusedColor);
  }
  QVERIFY(edit->hasFocus());
  QTest::keyClicks(edit, QStringLiteral("i"));
  QCOMPARE(edit->cursorWidth(), 1);
  QTest::keyClick(edit, Qt::Key_Escape);
  QCOMPARE(edit->cursorWidth(), 0);
  first.setInputMode(InputMode::NormalMode);
  QCOMPARE(edit->cursorWidth(), 1);
  QCOMPARE(hints->cursorFlashTime(), flashTime);
  QCOMPARE(changed.count(), 0);
}

// The sheet runs the editor's configured input mode (decision D6), and tracks
// a change to it - which is what makes typing inside a previewed table behave
// like typing outside one.
void TestInteractivePreview::testASheetFollowsTheEditorsInputMode() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 300);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  editor.setInputMode(InputMode::ViMode);
  setTextAndSettle(editor, tableAboveFiller());

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = qobject_cast<VTextEdit *>(sheetView(widget));
  QVERIFY2(sheet, "the sheet is not a VTextEdit, so no input mode can run in it");

  // Decision D5: recorded, not built. A note can hold dozens of previewed
  // tables and a Vi mode is a whole KateVi::InputModeManager plus a command
  // bar; only a sheet the user moves into pays for one.
  QVERIFY2(!sheet->getInputMode(), "the mode was built before the sheet was focused");

  sheet->setFocus();
  QVERIFY(sheet->hasFocus());
  QCoreApplication::processEvents();

  QVERIFY(sheet->getInputMode());
  QCOMPARE(sheet->getInputMode()->mode(), InputMode::ViMode);

  // And it tracks a change. Sourced from the editor's existing modeChanged()
  // signal plus a query of the mode (decision D8), so no new signal was added.
  editor.setInputMode(InputMode::VscodeMode);
  QCOMPARE(sheet->getInputMode()->mode(), InputMode::VscodeMode);

  editor.setInputMode(InputMode::NormalMode);
  QCOMPARE(sheet->getInputMode()->mode(), InputMode::NormalMode);
}

// Decision D4: while a sheet holds the focus its mode's status widget takes the
// editor's single slot, and the editor takes it back on the way out.
void TestInteractivePreview::testAFocusedSheetTakesTheEditorsStatusSlot() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 300);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  editor.setInputMode(InputMode::ViMode);
  setTextAndSettle(editor, tableAboveFiller());

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);

  QSignalSpy published(&editor, &VTextEditor::inputModeStatusWidgetChanged);

  const QSharedPointer<QWidget> editorWidget = editor.inputModeStatusWidget();
  QVERIFY2(editorWidget, "Vi mode has a status widget");

  sheet->setFocus();
  QVERIFY(sheet->hasFocus());
  QCoreApplication::processEvents();

  const QSharedPointer<QWidget> sheetWidget = editor.inputModeStatusWidget();
  QVERIFY2(sheetWidget, "the sheet's mode has a status widget of its own");
  QVERIFY2(sheetWidget != editorWidget, "the sheet did not take the editor's status slot");
  QVERIFY(published.count() > 0);

  auto textEdit = editor.getTextEdit();
  textEdit->setFocus();
  QVERIFY(textEdit->hasFocus());
  QCoreApplication::processEvents();

  QCOMPARE(editor.inputModeStatusWidget(), editorWidget);

  // Destroying the editor here is also the teardown test: the sheet's mode has
  // to die with its status bar already unparented, which ViInputMode asserts.
}

// Switching a FOCUSED sheet from a mode with no status widget to one that has
// one has to mount it. The Normal and vscode modes have none, so the "who owns
// the slot" bookkeeping reads 0 at exactly the moment the swap happens.
void TestInteractivePreview::testAFocusedModeSwitchMountsTheNewStatusWidget() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 300);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  editor.setInputMode(InputMode::NormalMode);
  setTextAndSettle(editor, tableAboveFiller());

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);

  sheet->setFocus();
  QVERIFY(sheet->hasFocus());
  QCoreApplication::processEvents();

  // Normal mode: nobody has a status widget, so the slot is empty.
  QVERIFY(!editor.inputModeStatusWidget());

  editor.setInputMode(InputMode::ViMode);
  QCoreApplication::processEvents();

  const QSharedPointer<QWidget> mounted = editor.inputModeStatusWidget();
  QVERIFY2(mounted, "no status widget was mounted after the switch to Vi");

  // It is the SHEET's, not the editor's: the sheet still has the focus.
  auto sheetEdit = qobject_cast<VTextEdit *>(sheet);
  QVERIFY(sheetEdit);
  QVERIFY(sheetEdit->getInputMode());
  QVERIFY(sheetEdit->getInputMode()->statusWidget());
  QCOMPARE(mounted, sheetEdit->getInputMode()->statusWidget()->widget());

  // Back to a mode without one, still focused: the slot empties again rather
  // than keeping a widget whose mode is gone.
  editor.setInputMode(InputMode::VscodeMode);
  QCoreApplication::processEvents();
  QVERIFY(!editor.inputModeStatusWidget());
}

// Removing the FOCUSED preview has to hand the focus, and with it the input
// mode's notion of who is being typed into, back to the editor.
void TestInteractivePreview::testRemovingAFocusedSheetReturnsTheEditorsMode() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 300);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  editor.setInputMode(InputMode::ViMode);
  setTextAndSettle(editor, tableAboveFiller());

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);

  auto textEdit = editor.getTextEdit();

  sheet->setFocus();
  QVERIFY(sheet->hasFocus());
  QCoreApplication::processEvents();

  // The sheet's mode holds the status slot while it has the focus.
  const QSharedPointer<QWidget> sheetWidget = editor.inputModeStatusWidget();
  QVERIFY(sheetWidget);

  // Rewriting the source away destroys the item under the focus. The status
  // slot has to come back BEFORE the mode is destroyed - ViInputMode asserts
  // its status bar is unparented - and the focus has to land on the editor.
  setTextAndSettle(editor, QStringLiteral("just text, no table at all\n"));

  QVERIFY2(!singlePreviewWidget(editor), "the table preview should be gone");
  QVERIFY2(textEdit->hasFocus(), "the editor did not take the focus back");

  // The editor's own mode owns the slot again.
  auto editorMode = editor.getInputMode();
  QVERIFY(editorMode);
  QVERIFY(editorMode->statusWidget());
  QCOMPARE(editor.inputModeStatusWidget(), editorMode->statusWidget()->widget());

  // And it is usable: the editor is in Vi normal mode and answers a motion.
  QCOMPARE(editor.getEditorMode(), EditorMode::ViModeNormal);
}

// The same removal, but with the sheet's Vi command bar holding the focus.
//
// The bar is mounted in the EDITOR's status slot, so it is not a descendant of
// the preview: a removal which only looked inside the preview's widget subtree
// would leave the focus on a bar whose mode is about to be destroyed. Handing
// the slot back also hides and unparents the bar synchronously, which can emit
// a focus change re-entrantly - so the ownership snapshot has to be taken
// before that.
void TestInteractivePreview::testRemovingASheetWhoseCommandBarHasFocus() {
  // A real host window: the editor above, its status widget below. The command
  // bar is only focusable once it is actually mounted in that status widget,
  // which is the whole point - it is outside the preview.
  QWidget host;
  auto layout = new QVBoxLayout(&host);
  layout->setContentsMargins(0, 0, 0, 0);

  auto editor = new VMarkdownEditor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  layout->addWidget(editor);

  auto status = editor->statusWidget();
  QVERIFY(status);
  layout->addWidget(status.data());

  host.resize(600, 360);
  host.show();
  QVERIFY(QTest::qWaitForWindowExposed(&host));
  host.activateWindow();
  QTest::qWaitForWindowActive(&host);

  editor->setInputMode(InputMode::ViMode);
  setTextAndSettle(*editor, tableAboveFiller());

  auto widget = singlePreviewWidget(*editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);

  auto textEdit = editor->getTextEdit();

  sheet->setFocus();
  if (!sheet->hasFocus()) {
    QSKIP("the platform did not grant the keyboard focus");
  }
  QCoreApplication::processEvents();

  // ':' opens the emulated command bar, which then takes the focus.
  QTest::keyClick(sheet, Qt::Key_Colon);
  QCoreApplication::processEvents();

  QWidget *focus = QApplication::focusWidget();
  if (!focus || focus == sheet || sheet->isAncestorOf(focus)) {
    QSKIP("the command bar did not take the focus in this environment");
  }
  QVERIFY2(!widget->isAncestorOf(focus),
           "the command bar is expected to live outside the preview widget");

  // Rewriting the source away destroys the item, and with it the mode which
  // owns the bar that currently has the focus.
  setTextAndSettle(*editor, QStringLiteral("just text, no table at all\n"));

  QVERIFY2(!singlePreviewWidget(*editor), "the table preview should be gone");
  QVERIFY2(textEdit->hasFocus(), "the editor did not take the focus back from the command bar");

  auto editorMode = editor->getInputMode();
  QVERIFY(editorMode);
  QVERIFY(editorMode->statusWidget());
  QCOMPARE(editor->inputModeStatusWidget(), editorMode->statusWidget()->widget());
}

void TestInteractivePreview::testSheetViSearchPromptHandoff() {
  QWidget host;
  auto layout = new QVBoxLayout(&host);
  auto editor = new VMarkdownEditor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  layout->addWidget(editor);
  // Exercise StatusIndicator's real focus wiring, including its sheet override.
  const auto status = editor->statusWidget();
  layout->addWidget(status.data());
  host.resize(800, 400);
  host.show();
  host.activateWindow();
  QVERIFY(QTest::qWaitForWindowActive(&host));
  editor->setInputMode(InputMode::ViMode);
  const auto source = QStringLiteral("| h1 | h2 |\n| --- | --- |\n| alpha beta alpha | beta |\n");
  setTextAndSettle(*editor, source);
  auto sheet = sheetView(singlePreviewWidget(*editor));
  auto table = sheetTable(sheet);
  QVERIFY(table);
  sheet->setFocus();
  QVERIFY(sheet->hasFocus());
  const auto first = table->cellAt(1, 0).firstCursorPosition();
  sheet->setTextCursor(first);
  const auto slot = editor->inputModeStatusWidget();
  QVERIFY(slot && slot->isVisible());
  auto prompt =
      slot->findChild<QLineEdit *>(QStringLiteral("CommandText.EmulatedCommandBar.KateVi"));
  auto count = slot->findChild<QLabel *>(QStringLiteral("SearchCount.EmulatedCommandBar.KateVi"));
  QVERIFY(prompt && count);
  QSignalSpy changes(editor, &VTextEditor::inputModeStatusWidgetChanged);
  QTest::keyClicks(sheet, "/");
  QVERIFY(prompt->hasFocus());
  QVERIFY(slot->property("vteInputModePromptActive").toBool());
  QTest::keyClicks(prompt, "b.ta");
  QCOMPARE(sheet->textCursor().position(), first.position() + 6);
  QTRY_VERIFY(count->isVisible());
  QCOMPARE(count->text(), QStringLiteral("[1/1]"));
  QTest::keyClick(prompt, Qt::Key_Return);
  QVERIFY(sheet->hasFocus());
  QVERIFY(!slot->property("vteInputModePromptActive").toBool());
  QVERIFY(!prompt->isVisible());
  QVERIFY(count->isVisible());
  QCOMPARE(count->text(), QStringLiteral("[1/1]"));

  // History completion, including its popup, belongs to the same sheet.
  QTest::keyClicks(sheet, "?");
  QVERIFY(prompt->hasFocus());
  QTest::keyClick(prompt, Qt::Key_Up);
  QCOMPARE(prompt->text(), QStringLiteral("b.ta"));
  QCOMPARE(editor->inputModeStatusWidget(), slot);
  QTest::keyClick(prompt, Qt::Key_Return);
  QVERIFY(sheet->hasFocus());
  QVERIFY(!QApplication::activePopupWidget());
  auto message =
      slot->findChild<QLabel *>(QStringLiteral("CommandResponseMessage.EmulatedCommandBar.KateVi"));
  QVERIFY(message && message->isVisible());
  QCOMPARE(message->text(), QStringLiteral("Search wrapped to bottom"));
  QTest::keyClicks(sheet, ":");
  QVERIFY(prompt->hasFocus());
  QTest::keyClicks(prompt, "noh");
  QTest::keyClick(prompt, Qt::Key_Return);
  QVERIFY(sheet->hasFocus());
  QVERIFY(!count->isVisible());
  QVERIFY(!message->isVisible());
  QCOMPARE(changes.count(), 0);
  QCOMPARE(sheetCell(sheet, 1, 0), QStringLiteral("alpha beta alpha"));
  QCOMPARE(editor->getText(), source);
}

void TestInteractivePreview::testSheetViSearchPromptHostSwitch() {
  QWidget host;
  auto layout = new QVBoxLayout(&host);
  auto editor = new VMarkdownEditor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  layout->addWidget(editor);
  const auto status = editor->statusWidget();
  layout->addWidget(status.data());
  host.resize(800, 400);
  host.show();
  host.activateWindow();
  QVERIFY(QTest::qWaitForWindowActive(&host));
  editor->setInputMode(InputMode::ViMode);
  setTextAndSettle(*editor, QStringLiteral("| h1 | h2 |\n| --- | --- |\n| alpha beta | b |\n"));
  const auto sourceSlot = editor->inputModeStatusWidget();
  auto sheet = sheetView(singlePreviewWidget(*editor));
  auto table = sheetTable(sheet);
  QVERIFY(table);
  sheet->setFocus();
  QVERIFY(sheet->hasFocus());
  const auto origin = table->cellAt(1, 0).firstCursorPosition();
  sheet->setTextCursor(origin);
  const auto slot = editor->inputModeStatusWidget();
  QVERIFY(slot && slot != sourceSlot);
  auto prompt =
      slot->findChild<QLineEdit *>(QStringLiteral("CommandText.EmulatedCommandBar.KateVi"));
  QVERIFY(prompt);
  QTest::keyClicks(sheet, "d/");
  QVERIFY(prompt->hasFocus());
  QTest::keyClicks(prompt, "beta");
  QCOMPARE(sheet->textCursor().position(), origin.position() + 6);
  auto edit = editor->getTextEdit();
  edit->setFocus();
  QVERIFY(edit->hasFocus());
  QCOMPARE(editor->inputModeStatusWidget(), sourceSlot);
  QVERIFY(!slot->property("vteInputModePromptActive").toBool());
  QVERIFY(!slot->parentWidget());
  QCOMPARE(sheet->textCursor().position(), origin.position());
  sheet->setFocus();
  QVERIFY(sheet->hasFocus());
  QVERIFY(!prompt->isVisible());
  QTest::keyClicks(sheet, "l");
  QCOMPARE(sheet->textCursor().position(), origin.position() + 1);
  QCOMPARE(sheetCell(sheet, 1, 0), QStringLiteral("alpha beta"));

  // A sheet may also disappear while the bar, not the sheet, holds focus.
  QTest::keyClicks(sheet, "d/");
  QVERIFY(prompt->hasFocus());
  QTest::keyClicks(prompt, "beta");
  setTextAndSettle(*editor, QStringLiteral("no table here"));
  QVERIFY(!singlePreviewWidget(*editor));
  QVERIFY(edit->hasFocus());
  QCOMPARE(editor->inputModeStatusWidget(), sourceSlot);
  QVERIFY(!slot->property("vteInputModePromptActive").toBool());
  QVERIFY(!prompt->isVisible());
}

// ---------------------------------------------------------------------------
// The cursor line follows a preview widget which takes the focus
// ---------------------------------------------------------------------------

namespace {
// Settle the host's owed-work drain, which is where the cursor move runs.
void settleCursorLineSync() {
  QTest::qWait(30);
  QCoreApplication::processEvents();
  QCoreApplication::processEvents();
}
} // namespace

// The point of the feature: the caret, and with it the cursor-line highlight
// and the gutter's current line, land on the first block of the focused
// preview's source.
void TestInteractivePreview::testFocusingASheetMovesTheCursorLine() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 300);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  setTextAndSettle(editor, tableAboveFiller());

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);

  auto textEdit = editor.getTextEdit();
  putEditorCaretInBlock(editor, 20);
  QCOMPARE(textEdit->textCursor().blockNumber(), 20);

  sheet->setFocus();
  QVERIFY2(sheet->hasFocus(), "the sheet did not take the focus");

  QTRY_COMPARE(textEdit->textCursor().blockNumber(), 0);
  QVERIFY2(!textEdit->textCursor().hasSelection(), "the sync selected text");
  QVERIFY2(sheet->hasFocus(), "the cursor move stole the focus from the sheet");
}

// The caret move saves the scroll position and puts it back with both bars'
// signals blocked. setTextCursor() relayouts on the way, so a viewport which
// just grew shrinks the maximum and that first restore clamps to a smaller
// value. valueChanged is the only thing that tells QAbstractScrollArea its new
// offset and re-places the preview widgets, so a clamped restore used to leave
// the widgets mapped for the saved value while the text was painted at the
// settled one - the previews ended up drawn over the source until an unrelated
// scroll. The blockers also silence ScrollBar's own range extension, so the
// clamp is owed a retry once that extension is replayed.
//
// The range is shrunk from a cursorPositionChanged handler, which runs
// synchronously inside setTextCursor() while the blockers are up. That is the
// same seam a resize hits, without depending on when the layout settles.
void TestInteractivePreview::testFocusingASheetResyncsAClampedScrollRestore() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 300);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  setTextAndSettle(editor, tableBetweenFiller());

  // The table is 100 lines down, so it is bound but not realized at scroll
  // zero. Bring it on screen first; everything below is about what happens to
  // the scroll position once a live sheet takes the focus.
  auto widget = scrollUntilPreviewRealized(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);

  auto textEdit = editor.getTextEdit();
  auto vbar = textEdit->verticalScrollBar();
  QVERIFY(vbar->maximum() > vbar->minimum());

  // Bring the sheet on screen at a scroll position well above the minimum, so
  // the maximum can be pulled below it later.
  QTRY_VERIFY(widget->y() != 0);
  vbar->setValue(vbar->value() + widget->y() - 40);
  QCoreApplication::processEvents();
  QTRY_VERIFY2(sheet->isVisible(), "the sheet is not on screen at this scroll position");

  putEditorCaretInBlock(editor, editor.document()->blockCount() - 1);

  const int saved = vbar->value();
  QVERIFY(saved > vbar->minimum() + 10);
  // Where the band sits in the document, which no scrolling may change.
  const int documentTop = widget->y() + saved;
  const QString before = editor.document()->toPlainText();

  // Armed only for the sync's own caret move, and only once.
  auto shrink = QSharedPointer<QMetaObject::Connection>::create();
  *shrink = connect(textEdit, &QTextEdit::cursorPositionChanged, textEdit, [&, shrink]() {
    disconnect(*shrink);
    vbar->setMaximum(saved - 10);
  });

  sheet->setFocus();
  QVERIFY2(sheet->hasFocus(), "the sheet did not take the focus");

  QTRY_VERIFY2(textEdit->textCursor().block().text().startsWith(QStringLiteral("| h1")),
               "the caret did not land on the first line of the table source");
  settleCursorLineSync();

  // VTextEdit's ScrollBar extends the maximum from rangeChanged so the bottom
  // of the content can still be scrolled up. The range moved while the bar was
  // blocked, so that extension is owed too - and nothing would revisit it
  // until the range happened to change again.
  QVERIFY2(vbar->maximum() > saved - 10,
           "the blocked range change lost ScrollBar's maximum extension");

  // The blocked restore necessarily clamped - the maximum was pulled below the
  // saved value while the bar could not answer with its extension. Once the
  // range replay puts that extension back, the saved value is representable
  // again and must be recovered: leaving the clamped position there is the
  // viewport visibly scrolling away under a click on the sheet.
  QVERIFY2(saved <= vbar->maximum(),
           "the replayed range cannot hold the saved value, so this is not the case under test");
  QCOMPARE(vbar->value(), saved);

  // Whatever the scroll settled on, the widget is placed for that same value.
  QCOMPARE(widget->y() + vbar->value(), documentTop);

  QVERIFY2(sheet->hasFocus(), "the sync dropped the focus out of the sheet");
  QCOMPARE(editor.document()->toPlainText(), before);
}

// The caret move must not scroll: the viewport shifting would hide the sheet,
// which drops its focus and triggers a write-back of whatever it holds.
void TestInteractivePreview::testFocusingASheetDoesNotScrollTheViewport() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 300);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  setTextAndSettle(editor, tableAboveFiller());

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);

  auto textEdit = editor.getTextEdit();
  auto vbar = textEdit->verticalScrollBar();
  auto hbar = textEdit->horizontalScrollBar();
  QVERIFY(vbar->maximum() > vbar->minimum());

  // Scroll until the sheet sits at the top of the viewport, so the source
  // rendered above it is off screen while the sheet itself is still there.
  QVERIFY2(widget->y() > 0, "the sheet is already at the top of the viewport");
  vbar->setValue(qMin(vbar->maximum(), vbar->value() + widget->y()));
  QCoreApplication::processEvents();
  QTRY_VERIFY2(sheet->isVisible(), "the sheet is not on screen at this scroll position");

  putEditorCaretInBlock(editor, 20);
  const int vvalue = vbar->value();
  const int hvalue = hbar->value();
  const QString before = editor.document()->toPlainText();

  QSignalSpy vspy(vbar, &QScrollBar::valueChanged);
  QSignalSpy hspy(hbar, &QScrollBar::valueChanged);

  sheet->setFocus();
  QVERIFY2(sheet->hasFocus(), "the sheet did not take the focus");

  QTRY_COMPARE(textEdit->textCursor().blockNumber(), 0);
  settleCursorLineSync();

  QCOMPARE(vspy.count(), 0);
  QCOMPARE(hspy.count(), 0);
  QCOMPARE(vbar->value(), vvalue);
  QCOMPARE(hbar->value(), hvalue);
  QVERIFY2(sheet->hasFocus(), "the sync dropped the focus out of the sheet");
  QCOMPARE(editor.document()->toPlainText(), before);
}

// A caret the user deliberately parked inside the source is left alone, which
// is what keeps FocusEscapeDirection::Keep and a focus return stable.
void TestInteractivePreview::testFocusingASheetKeepsACaretAlreadyInTheSource() {
  VMarkdownEditor editor(makeAutoFoldConfig(false), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 300);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  setTextAndSettle(editor, tableAboveFiller());

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);

  auto textEdit = editor.getTextEdit();
  // Keep the source expanded so a deliberate caret can occupy its last row,
  // inside the range but away from the first block used by the focus sync.
  QVERIFY(blockVisible(editor, 2));
  putEditorCaretInBlock(editor, 2);
  QCOMPARE(textEdit->textCursor().blockNumber(), 2);
  const int position = textEdit->textCursor().position();

  sheet->setFocus();
  QVERIFY2(sheet->hasFocus(), "the sheet did not take the focus");
  settleCursorLineSync();

  QCOMPARE(textEdit->textCursor().blockNumber(), 2);
  QCOMPARE(textEdit->textCursor().position(), position);
}

// The sync goes through the host's blocked-aware scheduler, so a widget which
// grabs the focus from inside its own callback - while a nested event loop is
// delivering the host's timers - is served only after the block unwinds.
void TestInteractivePreview::testCursorLineSyncIsDeferredDuringWidgetCallback() {
  VMarkdownEditor editor(makeAutoFoldConfig(false), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 300);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, tableAboveFiller());
  QCOMPARE(factory->m_widgets.size(), 1);

  auto widget = factory->m_widgets.first();
  auto textEdit = editor.getTextEdit();
  // The caret is outside the source, but the widget must stay on screen: a
  // hidden widget cannot take the focus at all.
  putEditorCaretInBlock(editor, 20);
  textEdit->verticalScrollBar()->setValue(textEdit->verticalScrollBar()->minimum());
  QCoreApplication::processEvents();
  QTRY_VERIFY2(widget->isVisible(), "the preview widget is not on screen");

  // The widget itself is the focusable thing here; a real renderer focuses a
  // descendant, which the host resolves the same way.
  widget->setFocusPolicy(Qt::StrongFocus);

  int duringSpin = -1;
  widget->m_duringSpin = [&]() {
    widget->setFocus();
    duringSpin = textEdit->textCursor().blockNumber();
  };
  widget->m_spinOnNextSetPreview = true;

  settle(editor);
  QCOMPARE(widget->m_spinCount, 1);
  QVERIFY2(duringSpin == 20, "the cursor moved while a widget callback was on the stack");

  settleCursorLineSync();
  QVERIFY2(widget->hasFocus(), "the widget lost the focus before the deferred sync ran");
  QCOMPARE(textEdit->textCursor().blockNumber(), 0);
}

// A caret moved into a hidden block is relocated by
// VTextEdit::handleCursorPositionChange(), which would land it somewhere the
// user never asked for. The sync declines instead.
void TestInteractivePreview::testFocusingASheetWithAHiddenFirstBlockKeepsTheCaret() {
  VMarkdownEditor editor(makeAutoFoldConfig(false), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 300);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  setTextAndSettle(editor, tableAboveFiller());

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);

  auto textEdit = editor.getTextEdit();
  putEditorCaretInBlock(editor, 20);
  QCOMPARE(textEdit->textCursor().blockNumber(), 20);

  QTextBlock firstSourceBlock = editor.document()->findBlockByNumber(0);
  firstSourceBlock.setVisible(false);
  QVERIFY(!blockVisible(editor, 0));

  sheet->setFocus();
  QVERIFY2(sheet->hasFocus(), "the sheet did not take the focus");
  settleCursorLineSync();

  QCOMPARE(textEdit->textCursor().blockNumber(), 20);
}

// The focus is watched application wide, so a host must serve only the widgets
// it owns: identities are per host and collide across editors.
void TestInteractivePreview::testFocusingASheetOnlyMovesItsOwnEditorsCursor() {
  VMarkdownEditor first(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  first.resize(600, 300);
  first.show();
  QVERIFY(QTest::qWaitForWindowExposed(&first));
  setTextAndSettle(first, tableAboveFiller());

  VMarkdownEditor second(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  second.resize(600, 300);
  second.show();
  QVERIFY(QTest::qWaitForWindowExposed(&second));
  setTextAndSettle(second, tableAboveFiller());

  auto secondSheet = sheetView(singlePreviewWidget(second));
  QVERIFY(secondSheet);

  putEditorCaretInBlock(first, 20);
  putEditorCaretInBlock(second, 20);

  secondSheet->setFocus();
  QVERIFY2(secondSheet->hasFocus(), "the sheet did not take the focus");

  QTRY_COMPARE(second.getTextEdit()->textCursor().blockNumber(), 0);
  settleCursorLineSync();
  QCOMPARE(first.getTextEdit()->textCursor().blockNumber(), 20);
}

// ---------------------------------------------------------------------------
// A preview selection is dropped when the focus goes back to the text editor
// ---------------------------------------------------------------------------

namespace {
// Select the whole content of one cell, which is what a drag or a Ctrl+A
// inside a cell leaves behind.
void selectCell(QTextEdit *p_sheet, int p_row, int p_column) {
  QTextTable *table = sheetTable(p_sheet);
  QVERIFY(table);
  const QTextTableCell cell = table->cellAt(p_row, p_column);
  QVERIFY(cell.isValid());

  QTextCursor cursor = p_sheet->textCursor();
  cursor.setPosition(cell.firstPosition());
  cursor.setPosition(cell.lastPosition(), QTextCursor::KeepAnchor);
  p_sheet->setTextCursor(cursor);
  QVERIFY(p_sheet->textCursor().hasSelection());
}

QString twoTables() {
  return QLatin1String(c_table) + QStringLiteral("\nmiddle\n\n") + QLatin1String(c_table);
}

// The widgets of a document holding two tables, ordered by their source
// position. The host hands them out in hash order.
QList<PreviewWidget *> widgetsBySourceStart(VMarkdownEditor &p_editor) {
  QList<PreviewWidget *> widgets = previewWidgets(p_editor);
  std::sort(widgets.begin(), widgets.end(), [](PreviewWidget *p_a, PreviewWidget *p_b) {
    return p_a->previewContext()->preview()->startPos() <
           p_b->previewContext()->preview()->startPos();
  });
  return widgets;
}
} // namespace

// The point of the feature: two competing highlights are never shown at once.
void TestInteractivePreview::testFocusReturningToTheEditorClearsTheSheetSelection() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 300);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  setTextAndSettle(editor, QLatin1String(c_table));

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);

  sheet->setFocus();
  QVERIFY2(sheet->hasFocus(), "the sheet did not take the focus");
  selectCell(sheet, 1, 1);
  const int caret = sheet->textCursor().position();

  editor.getTextEdit()->setFocus();
  QVERIFY2(editor.getTextEdit()->hasFocus(), "the editor did not take the focus back");
  QCoreApplication::processEvents();

  QVERIFY2(!sheet->textCursor().hasSelection(), "the sheet kept its selection");
  QCOMPARE(sheet->textCursor().position(), caret);
}

// handleFocusEscape() sets the editor caret and then takes the focus, so it
// runs through the very same branch. The caret it placed must survive.
void TestInteractivePreview::testFocusEscapeClearsTheSelectionAndKeepsTheCaret() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 400);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  setTextAndSettle(editor, QStringLiteral("head\n\n") + QLatin1String(c_table) +
                               QStringLiteral("\ntail\n"));

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);

  const QString text = editor.document()->toPlainText();
  const QString firstRow = QStringLiteral("| h1 | h2 |");
  const int sourceEnd = text.indexOf(firstRow) + firstRow.size();
  QVERIFY(sourceEnd > 0);

  sheet->setFocus();
  selectCell(sheet, 0, 1);
  QTest::keyClick(sheet, Qt::Key_Up);
  QCoreApplication::processEvents();

  QVERIFY2(editor.getTextEdit()->hasFocus(), "the editor did not take the focus back");
  QCOMPARE(editor.getTextEdit()->textCursor().position(), sourceEnd);
  QVERIFY2(!sheet->textCursor().hasSelection(), "the sheet kept its selection");
}

// Preview A -> preview B resets the focused identity, so clearing only the
// last focused one would let A's selection survive the return to the editor.
void TestInteractivePreview::testASecondPreviewKeepsTheSelectionUntilTheEditor() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 400);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  setTextAndSettle(editor, twoTables());

  const auto widgets = widgetsBySourceStart(editor);
  QCOMPARE(widgets.size(), 2);
  auto firstSheet = sheetView(widgets.at(0));
  auto secondSheet = sheetView(widgets.at(1));
  QVERIFY(firstSheet);
  QVERIFY(secondSheet);

  firstSheet->setFocus();
  QVERIFY(firstSheet->hasFocus());
  selectCell(firstSheet, 1, 1);

  secondSheet->setFocus();
  QVERIFY2(secondSheet->hasFocus(), "the second sheet did not take the focus");
  selectCell(secondSheet, 1, 0);
  QCoreApplication::processEvents();

  QVERIFY2(firstSheet->textCursor().hasSelection(),
           "a preview to preview move dropped the first selection");

  editor.getTextEdit()->setFocus();
  QVERIFY(editor.getTextEdit()->hasFocus());
  QCoreApplication::processEvents();

  QVERIFY2(!firstSheet->textCursor().hasSelection(), "the first sheet kept its selection");
  QVERIFY2(!secondSheet->textCursor().hasSelection(), "the second sheet kept its selection");
}

// Focus leaving the application entirely is not the editor taking it back, so
// the selection stays where the user left it.
void TestInteractivePreview::testFocusLeavingTheApplicationKeepsTheSelection() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 300);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  setTextAndSettle(editor, QLatin1String(c_table));

  auto sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);

  sheet->setFocus();
  QVERIFY(sheet->hasFocus());
  selectCell(sheet, 1, 1);

  // A separate top-level widget stands in for another window: the focus leaves
  // this editor without reaching its text edit.
  QWidget other;
  auto elsewhere = new QTextEdit(&other);
  auto layout = new QVBoxLayout(&other);
  layout->addWidget(elsewhere);
  other.resize(200, 100);
  other.show();
  QVERIFY(QTest::qWaitForWindowExposed(&other));
  elsewhere->setFocus();
  QCoreApplication::processEvents();

  QVERIFY2(!editor.getTextEdit()->hasFocus(),
           "the editor took the focus, which is a different case");
  QVERIFY2(sheet->textCursor().hasSelection(), "an unrelated focus move dropped the selection");
}

// The sheet stays selectable in viewer mode, so the clear has to reach it
// there too - and collapsing a selection never edits the document.
void TestInteractivePreview::testAReadOnlyEditorClearsTheSelectionToo() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 300);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  setTextAndSettle(editor, QLatin1String(c_table));
  editor.setReadOnly(true);
  QCoreApplication::processEvents();

  auto sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);

  sheet->setFocus();
  QVERIFY(sheet->hasFocus());
  selectCell(sheet, 1, 1);
  const QString before = editor.document()->toPlainText();

  editor.getTextEdit()->setFocus();
  QVERIFY(editor.getTextEdit()->hasFocus());
  QCoreApplication::processEvents();

  QVERIFY2(!sheet->textCursor().hasSelection(), "the viewer sheet kept its selection");
  QCOMPARE(editor.document()->toPlainText(), before);
}

// The hook is public, so a third-party renderer gets it too - and only on the
// transition that means it. Whatever it does from there is application code
// reached from inside the host, so a document mutation requested there has to
// be postponed rather than applied inline.
void TestInteractivePreview::testTheClearSelectionHookIsDispatchedGenerically() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 300);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QLatin1String(c_table));
  QCOMPARE(factory->m_widgets.size(), 1);

  auto widget = factory->m_widgets.first();
  QVERIFY(widget);
  widget->setFocusPolicy(Qt::StrongFocus);
  widget->setFocus();
  QVERIFY2(widget->hasFocus(), "the widget did not take the focus");
  QCoreApplication::processEvents();
  QCOMPARE(widget->m_clearSelectionCount, 0);

  const QString before = editor.document()->toPlainText();
  const QString replacement = QStringLiteral("| h1 | h2 |\n| --- | --- |\n| x | y |");
  widget->m_documentSource = [&editor]() { return editor.document()->toPlainText(); };
  widget->m_requestOnClearSelection = replacement;

  editor.getTextEdit()->setFocus();
  QVERIFY(editor.getTextEdit()->hasFocus());
  QCoreApplication::processEvents();

  QCOMPARE(widget->m_clearSelectionCount, 1);
  QVERIFY2(widget->m_documentDuringClearSelection == before,
           "the replacement was applied while the callback was still on the stack");

  // The host does not replay a third-party request verbatim: it reports
  // Deferred and leaves the retry to the requester.
  QTRY_VERIFY(widget->m_resultCount > 0);
  QCOMPARE(widget->m_lastResult.status(), PreviewReplacementResult::Deferred);
  QCOMPARE(editor.document()->toPlainText(), before);

  // A focus move which is not the editor taking it back dispatches nothing.
  const int dispatched = widget->m_clearSelectionCount;
  widget->setFocus();
  QVERIFY(widget->hasFocus());
  QCoreApplication::processEvents();
  QCOMPARE(widget->m_clearSelectionCount, dispatched);
}

// ---------------------------------------------------------------------------
// A document mutation requested from inside a layout pass or a geometry
// application
// ---------------------------------------------------------------------------

namespace {
// Every outcome one context reported, together with the document as it stood
// at that very moment. A postponed request must leave the document untouched,
// which is only observable from inside the completion.
class ReplacementRecorder : public QObject {
public:
  ReplacementRecorder(PreviewWidgetContext *p_context, VMarkdownEditor &p_editor,
                      QObject *p_parent = nullptr)
      : QObject(p_parent), m_editor(&p_editor) {
    connect(p_context, &PreviewWidgetContext::replacementFinished, this,
            [this](const PreviewReplacementResult &p_result) {
              m_statuses.append(p_result.status());
              m_documents.append(m_editor->document()->toPlainText());
              m_foldRefreshes.append(foldRefreshes(*m_editor));
            });
  }

  int count(PreviewReplacementResult::Status p_status) const {
    int n = 0;
    for (auto status : m_statuses) {
      if (status == p_status) {
        ++n;
      }
    }

    return n;
  }

  int indexOf(PreviewReplacementResult::Status p_status) const {
    return static_cast<int>(m_statuses.indexOf(p_status));
  }

  QVector<PreviewReplacementResult::Status> m_statuses;

  QStringList m_documents;

  // The fold refresh counter as it stood when each outcome was delivered, so a
  // test can assert that no lower-priority owed work ran in between.
  QVector<int> m_foldRefreshes;

private:
  VMarkdownEditor *m_editor = nullptr;
};
} // namespace

// The reported crash: the host reaches widget code from inside its own
// geometry application, that widget writes its pending edit back, and the
// editor's document is mutated from a stack Qt does not support mutating it
// from. The request must be answered Deferred, leave everything untouched, and
// land exactly once afterwards.
void TestInteractivePreview::testDeferredCommitDuringLayoutDrivenHide() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 300);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  setTextAndSettle(editor, tableAboveFiller());

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  QVERIFY(widget->previewContext());
  QPointer<QTextEdit> sheet = sheetView(widget);
  QVERIFY(sheet);

  ReplacementRecorder recorder(widget->previewContext(), editor);

  parkCaretOffScreenAtTop(editor);
  sheet->setFocus();
  QVERIFY2(sheet->hasFocus(), "the sheet did not take the focus");

  const QString before = editor.document()->toPlainText();
  editCell(sheet, 1, 1, QStringLiteral("changed"));
  QVERIFY2(!editor.document()->toPlainText().contains(QStringLiteral("changed")),
           "the edit was written back before the debounce elapsed");

  WarningRecorder warnings;

  // geometryContextChanged is emitted synchronously from inside the host's
  // geometry application, which is the very stack the hide of a focused sheet
  // runs on. Losing the focus there is what made the sheet write back mid-pass
  // in the crash trace.
  bool flushed = false;
  QObject sink;
  QObject::connect(widget->previewContext(), &PreviewWidgetContext::geometryContextChanged, &sink,
                   [&]() {
                     if (flushed || !sheet) {
                       return;
                     }

                     flushed = true;
                     QFocusEvent out(QEvent::FocusOut);
                     QCoreApplication::sendEvent(sheet, &out);
                   });

  // Any resize republishes and therefore hands every widget a new geometry
  // context.
  editor.resize(520, 300);
  QTRY_VERIFY2(flushed, "the geometry application never reached the widget");

  QVERIFY2(!recorder.m_statuses.isEmpty(), "the focus loss did not make the sheet write back");
  QCOMPARE(recorder.m_statuses.first(), PreviewReplacementResult::Deferred);
  // Nothing was applied: the document is byte-identical to what it was.
  QCOMPARE(recorder.m_documents.first(), before);
  QCOMPARE(editor.document()->toPlainText(), before);

  // And the write-back lands once the geometry application has unwound.
  QTRY_VERIFY_WITH_TIMEOUT(editor.document()->toPlainText().contains(QStringLiteral("changed")),
                           3000);
  QCOMPARE(recorder.count(PreviewReplacementResult::Accepted), 1);

  // The retry ranks above every other owed item, so nothing lower-priority ran
  // between the two outcomes. The fold refresh is the last step of a drain and
  // therefore the cheapest observable one.
  const int deferredAt = recorder.indexOf(PreviewReplacementResult::Deferred);
  const int acceptedAt = recorder.indexOf(PreviewReplacementResult::Accepted);
  QVERIFY(deferredAt >= 0 && acceptedAt > deferredAt);
  QCOMPARE(recorder.m_foldRefreshes.at(acceptedAt), recorder.m_foldRefreshes.at(deferredAt));

  // The sheet kept its authority: a rejected commit would have made it
  // read-only until the next snapshot, and would have restored the old value.
  QCOMPARE(recorder.count(PreviewReplacementResult::UnknownIdentity), 0);
  QCOMPARE(recorder.count(PreviewReplacementResult::InvalidRange), 0);
  QVERIFY2(!warnings.contains(QStringLiteral("reFormatBlock")),
           qPrintable(warnings.m_messages.join(QLatin1Char('\n'))));
  QVERIFY2(!warnings.contains(QStringLiteral("hasOffset")),
           qPrintable(warnings.m_messages.join(QLatin1Char('\n'))));
}

// The same rule for application code: a custom widget asking for a replacement
// from geometryContextChanged is inside the host's geometry application, so it
// is postponed - and the widget owns the retry.
void TestInteractivePreview::testCustomWidgetReplacementDuringGeometryContextIsDeferred() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 300);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QLatin1String(c_table));

  QCOMPARE(factory->m_widgets.size(), 1);
  auto widget = factory->m_widgets.first();
  QVERIFY(widget->previewContext());
  QVERIFY(widget->m_geometryContextCount > 0);

  const QString replacement = QStringLiteral("| h1 | h2 |\n| --- | --- |\n| z | b |");
  const QString before = editor.document()->toPlainText();
  const int resultsBefore = widget->m_resultCount;

  // Force a fresh geometry context and request the rewrite from inside it.
  widget->m_requestOnGeometryContext = replacement;
  editor.resize(500, 300);
  QTRY_VERIFY(widget->m_resultCount > resultsBefore);

  QCOMPARE(widget->m_results.last(), PreviewReplacementResult::Deferred);
  QVERIFY(!widget->m_lastResult.isAccepted());
  // Nothing moved: not the document, and not the host's binding.
  QCOMPARE(editor.document()->toPlainText(), before);
  QCOMPARE(widget->previewContext()->preview()->sourceMarkdown(),
           widget->m_preview->sourceMarkdown());

  // The host does not replay a third-party request; the widget's own retry
  // does, and it is accepted.
  QCoreApplication::processEvents();
  widget->previewContext()->requestSourceReplacement(replacement);
  QCOMPARE(widget->m_results.last(), PreviewReplacementResult::Accepted);
  QVERIFY(editor.document()->toPlainText().contains(QStringLiteral("| z | b |")));
}

// A reconcile and a rebuild requested while the host is blocked must be
// postponed rather than executed, and the edit which is still owed must
// survive both.
void TestInteractivePreview::testRemovalAndRebuildDuringADeferredFlushKeepTheEdit() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 300);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  setTextAndSettle(editor, tableAboveFiller());

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  QVERIFY(widget->previewContext());
  QPointer<QTextEdit> sheet = sheetView(widget);
  QVERIFY(sheet);

  parkCaretOffScreenAtTop(editor);
  sheet->setFocus();
  QVERIFY(sheet->hasFocus());
  editCell(sheet, 1, 1, QStringLiteral("changed"));

  int widgetsDuringBlock = -1;
  int widgetsAfterGeneration = -1;
  PreviewWidget *sameWidget = nullptr;
  bool droveThePasses = false;

  QObject sink;
  // Make the sheet write back from inside the host's geometry application, the
  // same stack the hide of a focused sheet runs on.
  bool flushed = false;
  QObject::connect(widget->previewContext(), &PreviewWidgetContext::geometryContextChanged, &sink,
                   [&]() {
                     if (flushed || !sheet) {
                       return;
                     }

                     flushed = true;
                     QFocusEvent out(QEvent::FocusOut);
                     QCoreApplication::sendEvent(sheet, &out);
                   });

  QObject::connect(widget->previewContext(), &PreviewWidgetContext::replacementFinished, &sink,
                   [&](const PreviewReplacementResult &p_result) {
                     if (droveThePasses ||
                         p_result.status() != PreviewReplacementResult::Deferred) {
                       return;
                     }

                     droveThePasses = true;
                     // The host is blocked right here. A rebuild requested now
                     // must not start: it would flush this very sheet from a
                     // stack which cannot apply the edit.
                     auto other = new RecordingPreviewFactory({PreviewElementType::Image});
                     QVERIFY(editor.registerPreviewWidgetFactory(other, 1));
                     widgetsDuringBlock = previewWidgets(editor).size();
                     sameWidget = singlePreviewWidget(editor);

                     // And a parse generation delivered here must be stashed,
                     // not applied.
                     editor.getHighlighter()->updateHighlight();
                     widgetsAfterGeneration = previewWidgets(editor).size();
                   });

  editor.resize(520, 300);
  QTRY_VERIFY2(droveThePasses, "the geometry application never produced a postponed write-back");
  // Neither pass ran while blocked, and no duplicate widget was created for
  // the same source.
  QCOMPARE(widgetsDuringBlock, 1);
  QCOMPARE(widgetsAfterGeneration, 1);
  QCOMPARE(sameWidget, widget);

  // The edit survives both passes.
  QTRY_VERIFY_WITH_TIMEOUT(editor.document()->toPlainText().contains(QStringLiteral("changed")),
                           3000);
  settle(editor);
  QCOMPARE(previewWidgets(editor).size(), 1);
}

// The sheet's other commit triggers must not issue a second request while one
// is on the wire: it would target an anchor the outer edit has collapsed. And
// a reconcile delivered from a nested event loop opened in that window must be
// postponed, not run against a sheet whose commit is still in flight.
void TestInteractivePreview::testConcurrentFlushTriggersSendOneRequest() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 400);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  setTextAndSettle(editor, QLatin1String(c_table));

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  QVERIFY(widget->previewContext());
  QPointer<QTextEdit> sheet = sheetView(widget);
  QVERIFY(sheet);

  editor.activateWindow();
  QApplication::setActiveWindow(&editor);
  sheet->setFocus();
  QTRY_VERIFY(sheet->hasFocus());

  ReplacementRecorder recorder(widget->previewContext(), editor);
  WarningRecorder warnings;

  editCell(sheet, 1, 1, QStringLiteral("changed"));

  bool reentered = false;
  QObject sink;
  QObject::connect(editor.document(), &QTextDocument::contentsChange, &sink, [&](int, int, int) {
    if (reentered || !sheet) {
      return;
    }

    reentered = true;

    // A commit is on the wire right now. Both a focus-out and a cell-left
    // land here in the real crash trace, and neither may issue a second
    // request against an anchor this very edit has collapsed.
    QFocusEvent out(QEvent::FocusOut);
    QCoreApplication::sendEvent(sheet, &out);
    QCoreApplication::sendEvent(sheet, &out);

    // A newer edit made in the same window is owed a write-back of its own.
    editCell(sheet, 1, 0, QStringLiteral("later"));
  });

  // Let the debounce fire.
  QTRY_VERIFY_WITH_TIMEOUT(editor.document()->toPlainText().contains(QStringLiteral("changed")),
                           c_commitDebounceMs + 200);
  QVERIFY2(reentered, "the commit never reached the document");

  // Exactly one request was issued for the in-flight generation, and it was
  // accepted.
  QCOMPARE(recorder.m_statuses.size(), 1);
  QCOMPARE(recorder.m_statuses.first(), PreviewReplacementResult::Accepted);

  // The newer generation was re-armed and lands too, without ever being
  // rejected as a stale or unknown request.
  QTRY_VERIFY_WITH_TIMEOUT(editor.document()->toPlainText().contains(QStringLiteral("later")),
                           c_commitDebounceMs + 200);
  QCOMPARE(recorder.count(PreviewReplacementResult::UnknownIdentity), 0);
  QCOMPARE(recorder.count(PreviewReplacementResult::StaleSnapshot), 0);
  QVERIFY2(!warnings.contains(QStringLiteral("UnknownIdentity")),
           qPrintable(warnings.m_messages.join(QLatin1Char('\n'))));
}

// A widget which opens a modal dialog from its own completion runs a nested
// event loop while the replacement transaction is still on the stack - and
// while the built-in sheet's commit would still be "in flight". A rebuild
// delivered there would reach a mandatory flush which can only decline, so it
// has to be postponed.
void TestInteractivePreview::testReconcileDuringAReplacementCompletionIsPostponed() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QLatin1String(c_table));

  QCOMPARE(factory->m_widgets.size(), 1);
  auto widget = factory->m_widgets.first();
  QVERIFY(widget->previewContext());

  const int createdBefore = factory->m_createCount;
  int createsDuringSpin = -1;
  PreviewWidget *widgetDuringSpin = nullptr;

  widget->m_spinOnNextReplacementFinished = true;
  widget->m_duringReplacementSpin = [&]() {
    // The transaction is still on the stack here.
    auto other = new RecordingPreviewFactory({PreviewElementType::Image});
    QVERIFY(editor.registerPreviewWidgetFactory(other, 1));

    QEventLoop loop;
    QTimer::singleShot(30, &loop, [&loop]() { loop.quit(); });
    loop.exec();

    createsDuringSpin = factory->m_createCount;
    widgetDuringSpin = singlePreviewWidget(editor);
  };

  WarningRecorder warnings;
  widget->previewContext()->requestSourceReplacement(
      QStringLiteral("| h1 | h2 |\n| --- | --- |\n| z | b |"));

  QCOMPARE(widget->m_results.last(), PreviewReplacementResult::Accepted);
  QVERIFY(editor.document()->toPlainText().contains(QStringLiteral("| z | b |")));

  // The rebuild did not run inside the transaction.
  QCOMPARE(createsDuringSpin, createdBefore);
  QCOMPARE(widgetDuringSpin, static_cast<PreviewWidget *>(widget));

  // And it is not lost either.
  QTest::qWait(50);
  QCoreApplication::processEvents();
  QCOMPARE(factory->m_createCount, createdBefore + 1);
  QCOMPARE(previewWidgets(editor).size(), 1);
  QVERIFY2(!warnings.contains(QStringLiteral("UnknownIdentity")),
           qPrintable(warnings.m_messages.join(QLatin1Char('\n'))));
  QVERIFY(editor.document()->toPlainText().contains(QStringLiteral("| z | b |")));
}

// The owed work is delivered by one drain, after the outermost block exits -
// not by one zero timer per owed item, and never while the block is held.
void TestInteractivePreview::testOwedWorkDrainsOnceUnderANestedEventLoop() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QLatin1String(c_table));
  QCOMPARE(factory->m_widgets.size(), 1);

  auto host = previewHost(editor);
  QVERIFY(host);
  auto drains = [host]() { return host->property("vte_preview_owed_work_drains").toInt(); };

  auto widget = factory->m_widgets.first();
  const int createdBefore = factory->m_createCount;
  int drainsBeforeSpin = -1;
  int drainsDuringSpin = -1;
  widget->m_spinOnNextSetPreview = true;
  widget->m_duringSpin = [&]() { drainsDuringSpin = drains(); };

  // Owed while the callback holds the host blocked: a rebuild, plus whatever
  // the nested loop's own timers ask for.
  auto second = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(second, 1));

  drainsBeforeSpin = drains();
  editor.getHighlighter()->updateHighlight();
  QCOMPARE(widget->m_spinCount, 1);

  // The nested loop ran for tens of milliseconds. A bare zero timer would have
  // been delivered - and re-armed - dozens of times in it.
  QVERIFY(drainsDuringSpin >= 0);
  QCOMPARE(drainsDuringSpin, drainsBeforeSpin);

  // Once the callback returns, everything owed is delivered by a bounded
  // number of drains, and the rebuild runs exactly once.
  QTest::qWait(50);
  QCoreApplication::processEvents();
  QCOMPARE(factory->m_createCount, createdBefore + 1);
  const int delta = drains() - drainsBeforeSpin;
  QVERIFY2(delta >= 1, "the owed work was never delivered");
  QVERIFY2(delta <= 4, qPrintable(QStringLiteral("%1 drains ran for one unblock").arg(delta)));
}

// ---------------------------------------------------------------------------
// The (original syntax -> candidate syntax) transition matrix
// ---------------------------------------------------------------------------

void TestInteractivePreview::testTableSyntaxTransitionMatrix() {
  const QString c_htmlTable = QStringLiteral("<table>\n<tr><td>a</td><td>b</td></tr>\n</table>\n");

  // MARKDOWN -> MARKDOWN: the historical delimiter/prefix logic, unchanged.
  {
    VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
    auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
    QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
    setTextAndSettle(editor, QLatin1String(c_table));
    auto widget = factory->m_widgets.first();

    widget->previewContext()->requestSourceReplacement(
        QStringLiteral("| h1 | h2 |\n| --- | --- |\n| z | b |"));
    QCOMPARE(widget->m_lastResult.status(), PreviewReplacementResult::Accepted);
  }

  // MARKDOWN -> HTML: the first-merge conversion of decision D-h. Accepted
  // because every prefix of the original is empty, which is exactly what D-l
  // guarantees is reachable. Without this case the conversion phases 2 and 3
  // depend on could never be accepted at all.
  {
    VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
    auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
    QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
    setTextAndSettle(editor, QLatin1String(c_table));
    auto widget = factory->m_widgets.first();

    widget->previewContext()->requestSourceReplacement(
        QStringLiteral("<table>\n<tr><td colspan=\"2\">a b</td></tr>\n</table>"));
    QCOMPARE(widget->m_lastResult.status(), PreviewReplacementResult::Accepted);
    QVERIFY(editor.document()->toPlainText().contains(QStringLiteral("colspan=\"2\"")));
  }

  // MARKDOWN -> HTML under a container prefix: refused. Decision D-a means the
  // converted table would not preview at all.
  {
    VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
    auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
    QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
    setTextAndSettle(editor, QStringLiteral("> | a | b |\n> | --- | --- |\n> | c | d |\n"));
    auto widget = factory->m_widgets.first();

    const QString before = editor.document()->toPlainText();
    widget->previewContext()->requestSourceReplacement(
        QStringLiteral("<table>\n<tr><td>a</td></tr>\n</table>"));
    QVERIFY(!widget->m_lastResult.isAccepted());
    QCOMPARE(editor.document()->toPlainText(), before);
  }

  // HTML -> HTML, including the ONE-ROW table the Markdown check rejects
  // outright, and HTML -> MARKDOWN, refused defensively under sticky-HTML D-e.
  {
    VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
    auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
    QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
    setTextAndSettle(editor, c_htmlTable);

    QCOMPARE(factory->m_widgets.size(), 1);
    auto widget = factory->m_widgets.first();
    auto table = widget->m_preview.staticCast<const TablePreview>();
    QCOMPARE(table->syntax(), PreviewTableSyntax::Html);
    QCOMPARE(table->gridRowCount(), 1);
    QCOMPARE(table->gridColumnCount(), 2);
    QVERIFY(!table->hasHeaderRow());

    widget->previewContext()->requestSourceReplacement(
        QStringLiteral("<table>\n<tr><td>z</td><td>b</td></tr>\n</table>"));
    QCOMPARE(widget->m_lastResult.status(), PreviewReplacementResult::Accepted);
    QVERIFY(editor.document()->toPlainText().contains(QStringLiteral("<td>z</td>")));

    const QString before = editor.document()->toPlainText();
    widget->previewContext()->requestSourceReplacement(
        QStringLiteral("| a | b |\n| --- | --- |\n| c | d |"));
    QVERIFY(!widget->m_lastResult.isAccepted());
    QCOMPARE(editor.document()->toPlainText(), before);
  }
}

void TestInteractivePreview::testHtmlTableSourceIsFoldedToItsOwnExtent() {
  // Two symptoms, one cause. A `<table>` opens a CommonMark type-6 HTML block,
  // which nothing in the walker used to emit a folding region for:
  //
  // - the source was never auto-folded, because
  //   MarkdownFoldingProvider::applyPreviewAutoFold() iterates FOLDING REGIONS
  //   and matches a preview whose extent equals one exactly, so an element with
  //   no region of its own is never even visited;
  // - and the only fold covering the table was the enclosing heading section,
  //   which runs to the end of the document.
  //
  // The region now comes from the scanner's exact span, so it stops at
  // `</table>` and the sheet stays below the visible opening tag.
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());

  auto factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));

  // Blocks: 0 "## Table", 1 "", 2..6 the table, 7 "", 8 "after", 9 "".
  const QString source = QStringLiteral("## Table\n\n"
                                        "<table>\n"
                                        "<tr><th>a</th></tr>\n"
                                        "<tr><td>b</td></tr>\n"
                                        "<tr><td>c</td></tr>\n"
                                        "</table>\n\n"
                                        "after\n");
  setTextAndSettle(editor, source);

  QCOMPARE(factory->m_widgets.size(), 1);
  QCOMPARE(editor.document()->findBlockByNumber(2).text(), QStringLiteral("<table>"));
  QCOMPARE(editor.document()->findBlockByNumber(6).text(), QStringLiteral("</table>"));

  auto visible = [&editor](int p_block) {
    return editor.document()->findBlockByNumber(p_block).isVisible();
  };

  // Only the opening tag carries visible source; the closing tag is folded
  // away with the body, while the sheet remains below the opening tag.
  QVERIFY2(visible(2), "the table's opening tag must stay visible");
  for (int block = 3; block <= 6; ++block) {
    QVERIFY2(!visible(block),
             qPrintable(QStringLiteral("block %1 must be folded away").arg(block)));
  }

  // And the fold stops at `</table>`: everything after it is untouched. This is
  // the whole point - a fold derived from the HTML block node would reach the
  // end of the document.
  QVERIFY2(visible(7), "the blank line after the table must stay visible");
  QVERIFY2(visible(8), "text after the table must stay visible");
  QVERIFY2(visible(0), "the heading must stay visible");
}

void TestInteractivePreview::testTableInlineDisplayMathEditRoundTrip() {
  auto config = makeConfig();
  config->m_autoFormatTableSourceEnabled = false;
  VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());
  QVector<md::MathBlock> formulas;
  QObject observer;
  connect(editor.getHighlighter(), &MarkdownHighlighter::mathBlocksUpdated, &observer,
          [&](const QVector<md::MathBlock> &p_formulas) { formulas = p_formulas; });
  const QString firstCell = QString::fromUtf8("\xF0\x9F\x9A\x80 $$x$$ then $$x$$");
  const QString secondCell = QStringLiteral("$$x$$");
  const QString source =
      QStringLiteral("| head | other |\n| --- | --- |\n| %1 | %2 |\n").arg(firstCell, secondCell);
  setTextAndSettle(editor, source);
  auto sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);

  // Stand in only for the application renderer. Locations come from the real
  // highlighter generation, never an indexOf-based scan of the table source.
  const QVector<QRgb> colors{qRgb(200, 40, 20), qRgb(30, 180, 40), qRgb(30, 50, 210)};
  auto renderFormulas = [&]() {
    QVector<QSharedPointer<PreviewItem>> items;
    for (int i = 0; i < formulas.size(); ++i) {
      const auto &formula = formulas.at(i);
      const auto block = editor.document()->findBlockByNumber(formula.m_blockNumber);
      auto item = mathPreviewItem(block, formula.m_text,
                                  QStringLiteral("display-cell-%1-%2").arg(i).arg(formula.m_text));
      item->m_startPos = block.position() + formula.m_index;
      item->m_endPos = item->m_startPos + formula.m_length;
      item->m_isBlockwise = formula.m_previewedAsBlock;
      item->m_image.fill(colors.at(i));
      items.append(item);
    }
    editor.getPreviewMgr()->updateMathBlocks(items);
    return items;
  };
  QCOMPARE(formulas.size(), 3);
  const auto originalItems = renderFormulas();
  QTRY_COMPARE(sheetInlineObjectCount(sheet), 3);
  auto first = sheetInlineCell(sheet, 1, 0);
  auto second = sheetInlineCell(sheet, 1, 1);
  QCOMPARE(first.m_source, firstCell);
  QCOMPARE(second.m_source, secondCell);
  QCOMPARE(first.m_objects.size(), 2);
  QCOMPARE(second.m_objects.size(), 1);
  QCOMPARE(first.m_objects.at(0).m_sourceOffset, firstCell.indexOf(QStringLiteral("$$x$$")) + 5);
  QCOMPARE(first.m_objects.at(1).m_sourceOffset, firstCell.size());
  QCOMPARE(second.m_objects.first().m_sourceOffset, secondCell.size());
  QCOMPARE(first.m_objects.at(0).m_image.toImage().pixel(0, 0), colors.at(0));
  QCOMPARE(first.m_objects.at(1).m_image.toImage().pixel(0, 0), colors.at(1));
  QCOMPARE(second.m_objects.first().m_image.toImage().pixel(0, 0), colors.at(2));
  selectCellContents(sheet, 1, 0);
  sheet->copy();
  QCOMPARE(QApplication::clipboard()->text(), firstCell);
  QCOMPARE(editor.document()->toPlainText(), source);

  // Change only the delimiter mode of the first occurrence. Its decoration
  // must retire while the identical formulas later in this row stay bound.
  sheet->setFocus();
  auto cursor = sheetTable(sheet)->cellAt(1, 0).firstCursorPosition();
  const int offset = firstCell.indexOf(QStringLiteral("$$x$$"));
  cursor.setPosition(cursor.position() + offset);
  cursor.setPosition(cursor.position() + 5, QTextCursor::KeepAnchor);
  cursor.insertText(QStringLiteral("$x$"));
  QString changedCell = firstCell;
  changedCell.replace(offset, 5, QStringLiteral("$x$"));
  QCOMPARE(sheetInlineCell(sheet, 1, 0).m_source, changedCell);
  QCOMPARE(sheetInlineCell(sheet, 1, 0).m_objects.size(), 1);
  QCOMPARE(sheetInlineCell(sheet, 1, 0).m_objects.first().m_sourceOffset, changedCell.size());
  QCOMPARE(sheetInlineCell(sheet, 1, 1).m_objects.size(), 1);
  editor.getPreviewMgr()->updateMathBlocks(originalItems);
  QTest::qWait(60);
  QCOMPARE(sheetInlineCell(sheet, 1, 0).m_objects.size(), 1);
  QCOMPARE(sheetInlineCell(sheet, 1, 0).m_objects.first().m_image.toImage().pixel(0, 0),
           colors.at(1));
  QCOMPARE(editor.document()->toPlainText(), source);

  flushSheet(sheet);
  settle(editor);
  sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);
  const QString committed = editor.document()->toPlainText();
  QVERIFY(committed.contains(changedCell));
  QVERIFY(!committed.contains(QChar::ObjectReplacementCharacter));
  QCOMPARE(formulas.size(), 3);
  QCOMPARE(formulas.first().m_text, QStringLiteral("$x$"));
  renderFormulas();
  QTRY_COMPARE(sheetInlineObjectCount(sheet), 3);
  first = sheetInlineCell(sheet, 1, 0);
  QCOMPARE(first.m_source, changedCell);
  QCOMPARE(first.m_objects.size(), 2);
  QCOMPARE(first.m_objects.first().m_sourceOffset, offset + 3);
  QCOMPARE(first.m_objects.last().m_sourceOffset, changedCell.size());

  editor.document()->undo();
  settle(editor);
  QCOMPARE(editor.document()->toPlainText(), source);
  sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);
  QCOMPARE(formulas.size(), 3);
  QCOMPARE(formulas.first().m_text, QStringLiteral("$$x$$"));
  renderFormulas();
  QTRY_COMPARE(sheetInlineObjectCount(sheet), 3);
  first = sheetInlineCell(sheet, 1, 0);
  second = sheetInlineCell(sheet, 1, 1);
  QCOMPARE(first.m_source, firstCell);
  QCOMPARE(second.m_source, secondCell);
  QCOMPARE(first.m_objects.size(), 2);
  QCOMPARE(first.m_objects.first().m_sourceOffset, offset + 5);
  QCOMPARE(first.m_objects.last().m_sourceOffset, firstCell.size());
  QCOMPARE(second.m_objects.size(), 1);
  QCOMPARE(second.m_objects.first().m_sourceOffset, secondCell.size());
  selectCellContents(sheet, 1, 0);
  sheet->copy();
  QCOMPARE(QApplication::clipboard()->text(), firstCell);
}

void TestInteractivePreview::testTableInlinePreviewObjectsAndGeometry() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  auto manager = editor.getPreviewMgr();
  manager->seedImageData(QStringLiteral("asset.png"),
                         previewImageBytes(QSize(96, 48), qRgb(220, 40, 20)));
  const QString cellSource = QStringLiteral("A ![x](asset.png) B $x^2$ C");
  const QString source =
      QStringLiteral("| head | other |\n| --- | --- |\n| %1 | tail |\n").arg(cellSource);
  setTextAndSettle(editor, source);
  auto sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);
  auto math = mathPreviewItem(editor.document()->findBlockByNumber(2), QStringLiteral("$x^2$"),
                              QStringLiteral("table-geometry"));
  manager->updateMathBlocks({math});
  QTRY_COMPARE(sheetInlineObjectCount(sheet), 2);

  const auto initial = sheetInlineCell(sheet, 1, 0);
  QCOMPARE(initial.m_source, cellSource);
  QCOMPARE(initial.m_objects.size(), 2);
  QCOMPARE(initial.m_objects.at(0).m_sourceOffset, cellSource.indexOf(QStringLiteral(" B ")));
  QCOMPARE(initial.m_objects.at(1).m_sourceOffset, cellSource.indexOf(QStringLiteral(" C")));
  for (const auto &object : initial.m_objects) {
    QVERIFY(object.m_format.isImageFormat());
    QVERIFY(!object.m_image.isNull());
  }
  const auto imageFormat = initial.m_objects.at(0).m_format.toImageFormat();
  QCOMPARE(imageFormat.width(), qreal(96));
  QCOMPARE(imageFormat.height(), qreal(48));
  const auto mathFormat = initial.m_objects.at(1).m_format.toImageFormat();
  QCOMPARE(mathFormat.width(), qreal(32));
  QCOMPARE(mathFormat.height(), qreal(16));
  QCOMPARE(initial.m_objects.at(1).m_image.devicePixelRatio(), qreal(2));
  QTRY_VERIFY(rowHeights(sheet).at(1) >= imageFormat.height());
  QTRY_COMPARE(sheet->verticalScrollBar()->maximum(), 0);
  const qreal initialRowHeight = rowHeights(sheet).at(1);

  // The producer owns range-to-raster provenance. A new resource name supplies
  // another raster density for the SAME explicit logical dimensions.
  math->m_name = QStringLiteral("table-geometry-dpr4");
  math->m_image = QPixmap(128, 64);
  math->m_image.fill(Qt::green);
  math->m_image.setDevicePixelRatio(4);
  manager->updateMathBlocks({math});
  QTRY_COMPARE(sheetInlineCell(sheet, 1, 0).m_objects.at(1).m_image.devicePixelRatio(), qreal(4));
  QCOMPARE(sheetInlineCell(sheet, 1, 0).m_objects.at(1).m_format.toImageFormat().width(),
           mathFormat.width());
  QCOMPARE(sheetInlineCell(sheet, 1, 0).m_objects.at(1).m_format.toImageFormat().height(),
           mathFormat.height());
  QCOMPARE(rowHeights(sheet).at(1), initialRowHeight);

  auto widget = singlePreviewWidget(editor);
  auto host = previewHost(editor);
  QVERIFY(widget);
  QVERIFY(host);
  const int signal = sheet->metaObject()->indexOfSignal("preferredGeometryChanged()");
  QVERIFY(signal >= 0);
  QSignalSpy geometry(sheet, sheet->metaObject()->method(signal));
  const int measured = host->property("vte_preview_measurements").toInt();
  const int oldHeight = widget->height();
  math->m_name = QStringLiteral("table-geometry-wide");
  math->m_logicalSize = QSize(640, 320);
  manager->updateMathBlocks({math});
  QTRY_VERIFY(sheetInlineCell(sheet, 1, 0).m_objects.at(1).m_format.toImageFormat().width() > 32);
  const auto fitted = sheetInlineCell(sheet, 1, 0).m_objects.at(1).m_format.toImageFormat();
  QVERIFY(fitted.width() < 640);
  QVERIFY(fitted.width() <= sheet->document()->textWidth() / 2);
  QVERIFY(qAbs(fitted.width() / fitted.height() - 2) < 0.01);
  QTRY_VERIFY(geometry.count() > 0);
  QTRY_VERIFY(host->property("vte_preview_measurements").toInt() > measured);
  QTRY_VERIFY(widget->height() > oldHeight);
  QTRY_COMPARE(widget->height(), qRound(widget->previewContext()->assignedPreviewRect().height()));
  QTRY_VERIFY(sheet->viewport()->height() >=
              sheet->document()->documentLayout()->documentSize().height());
  editor.resize(900, 600);
  QTRY_VERIFY(sheetInlineCell(sheet, 1, 0).m_objects.at(1).m_format.toImageFormat().width() >
              fitted.width());
  const auto widened = sheetInlineCell(sheet, 1, 0).m_objects.at(1).m_format.toImageFormat();
  QVERIFY(widened.width() <= 640);
  QVERIFY(widened.width() <= sheet->document()->textWidth() / 2);
  QVERIFY(qAbs(widened.width() / widened.height() - 2) < 0.01);
  QCOMPARE(editor.document()->toPlainText(), source);
}

void TestInteractivePreview::testTableInlinePreviewSourceRoundTrip() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  auto manager = editor.getPreviewMgr();
  manager->seedImageData(QStringLiteral("asset.png"),
                         previewImageBytes(QSize(24, 12), qRgb(200, 20, 30)));
  const QString cellSource =
      QStringLiteral("A ![x](asset.png) B $x^2$ C ") + QChar(QChar::ObjectReplacementCharacter);
  const QString source =
      QStringLiteral("| head | other |\n| --- | --- |\n| %1 | tail |\n").arg(cellSource);
  setTextAndSettle(editor, source);
  auto sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);
  auto math = mathPreviewItem(editor.document()->findBlockByNumber(2), QStringLiteral("$x^2$"),
                              QStringLiteral("table-source"));
  manager->updateMathBlocks({math});
  QTRY_COMPARE(sheetInlineObjectCount(sheet), 2);
  QCOMPARE(sheetInlineCell(sheet, 1, 0).m_source, cellSource);
  selectCellContents(sheet, 1, 0);
  // Native clipboard ownership can be transiently busy. Retry the real, read-only
  // copy operation; a persistent failure must still fail the exact payload assertion.
  const auto copyText = [sheet]() {
    sheet->copy();
    return QApplication::clipboard()->text();
  };
  QTRY_COMPARE(copyText(), cellSource);
  QVERIFY(!QApplication::clipboard()->mimeData()->hasImage());
  QVERIFY(!QApplication::clipboard()->mimeData()->hasHtml());

  auto table = sheetTable(sheet);
  auto selection = table->cellAt(0, 0).firstCursorPosition();
  selection.setPosition(table->cellAt(1, 1).lastCursorPosition().position(),
                        QTextCursor::KeepAnchor);
  sheet->setTextCursor(selection);
  QVERIFY(sheet->textCursor().hasComplexSelection());
  QTRY_COMPARE(copyText(), QStringLiteral("head\tother\n%1\ttail").arg(cellSource));
  const auto retryClipboard = [](const auto &p_read, const auto &p_predicate) {
    // Native clipboard ownership can be transiently busy, and triggerTableAction()
    // runs a nested QMenu::exec() event loop that breaks QTRY_* timeout accounting.
    QString result;
    for (int attempt = 0; attempt < 20; ++attempt) {
      result = p_read();
      if (p_predicate(result)) {
        return result;
      }
      QTest::qWait(50);
    }
    return result;
  };
  const QString markdown = retryClipboard(
      [sheet]() {
        if (!triggerTableAction(sheet, 1, 0, "CopyAsMarkdown")) {
          return QString();
        }
        return QApplication::clipboard()->text();
      },
      [&cellSource](const QString &p_text) { return p_text.contains(cellSource); });
  QVERIFY(markdown.contains(cellSource));
  QCOMPARE(markdown.count(QChar::ObjectReplacementCharacter), 1);
  QVERIFY(!markdown.contains(QStringLiteral("vte-table-preview:")));
  const QString html = retryClipboard(
      [sheet]() {
        if (!triggerTableAction(sheet, 1, 0, "CopyAsHtml")) {
          return QString();
        }
        return QApplication::clipboard()->mimeData()->html();
      },
      [](const QString &p_html) { return p_html.contains(QStringLiteral("src=\"asset.png\"")); });
  QVERIFY(html.contains(QStringLiteral("src=\"asset.png\"")));
  QVERIFY(html.contains(QStringLiteral("x^2")));
  QVERIFY(!html.contains(QStringLiteral("vte-table-preview:")));
  flushSheet(sheet);
  QCOMPARE(editor.document()->toPlainText(), source);

  editor.activateWindow();
  sheet->setFocus();
  QTRY_VERIFY(sheet->hasFocus());
  selectCellContents(sheet, 1, 0);
  QVERIFY(editor.handleTypeAction(TypeAction::TypeCode));
  QCOMPARE(sheetInlineObjectCount(sheet), 0);
  QVERIFY(!sheet->textCursor().hasSelection());
  selectCellContents(sheet, 1, 0);
  QVERIFY(editor.handleTypeAction(TypeAction::TypeCode));
  QCOMPARE(sheetInlineCell(sheet, 1, 0).m_source, cellSource);
  flushSheet(sheet);
  QCOMPARE(editor.document()->toPlainText(), source);

  putCaretIn(sheet, 1, 0);
  QTest::keyClicks(sheet, QStringLiteral(" changed"));
  const QString changedCell = cellSource + QStringLiteral(" changed");
  QCOMPARE(sheetInlineCell(sheet, 1, 0).m_source, changedCell);
  flushSheet(sheet);
  settle(editor);
  QString changedSource = source;
  changedSource.replace(cellSource, changedCell);
  QCOMPARE(editor.document()->toPlainText(), changedSource);
  QCOMPARE(editor.document()->toPlainText().count(QChar::ObjectReplacementCharacter), 1);
  editor.document()->undo();
  settle(editor);
  QCOMPARE(editor.document()->toPlainText(), source);
  QCOMPARE(sheetInlineCell(sheetView(singlePreviewWidget(editor)), 1, 0).m_source, cellSource);
  editor.document()->redo();
  settle(editor);
  QCOMPARE(editor.document()->toPlainText(), changedSource);
  QCOMPARE(sheetInlineCell(sheetView(singlePreviewWidget(editor)), 1, 0).m_source, changedCell);
}

void TestInteractivePreview::testTableInlinePreviewPresentationHasNoFeedback() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  auto manager = editor.getPreviewMgr();
  const auto bytes = previewImageBytes(QSize(24, 12), qRgb(200, 20, 30));
  manager->seedImageData(QStringLiteral("feedback.png"), bytes);
  const QString source = QStringLiteral("| head | other |\n| --- | --- |\n"
                                        "| ![x](feedback.png) $x$ | tail |\n\n");
  setTextAndSettle(editor, source);
  QTextCursor cursor(editor.document());
  cursor.movePosition(QTextCursor::End);
  cursor.insertText(QStringLiteral("source undo sentinel"));
  settle(editor);
  const QString before = editor.document()->toPlainText();
  const int undoSteps = editor.document()->availableUndoSteps();
  QVERIFY(undoSteps > 0);
  auto widget = singlePreviewWidget(editor);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);
  QSignalSpy commits(widget->previewContext(), &PreviewWidgetContext::replacementFinished);
  auto math = mathPreviewItem(editor.document()->findBlockByNumber(2), QStringLiteral("$x$"),
                              QStringLiteral("table-feedback"));
  math->m_image.fill(Qt::transparent);
  math->m_backgroundColor = qRgb(230, 220, 210);
  manager->updateMathBlocks({math});
  QTRY_COMPARE(sheetInlineObjectCount(sheet), 2);
  QTRY_COMPARE(sheetInlineCell(sheet, 1, 0).m_objects.at(1).m_image.toImage().pixel(0, 0),
               math->m_backgroundColor);
  sheet->setFocus();
  putCaretIn(sheet, 1, 1);
  const int caret = sheet->textCursor().position();

  math->m_backgroundColor = qRgb(10, 30, 90);
  math->m_logicalSize = QSize(120, 60);
  manager->updateMathBlocks({math});
  QTRY_COMPARE(sheetInlineCell(sheet, 1, 0).m_objects.at(1).m_image.toImage().pixel(0, 0),
               math->m_backgroundColor);
  manager->updateMathBlocks({math}); // Timestamp-only complete publication.
  manager->updateImageLinks(editor.getHighlighter()->getImageLinks());
  QCoreApplication::processEvents();
  QCOMPARE(sheet->textCursor().position(), caret);
  QCOMPARE(sheet->textCursor().currentTable()->cellAt(sheet->textCursor()).column(), 1);

  manager->setPreviewEnabled(PreviewData::ImageLink, false);
  manager->updateMathBlocks({math});
  QTRY_COMPARE(sheetInlineObjectCount(sheet), 1);
  QCOMPARE(sheetInlineCell(sheet, 1, 0).m_objects.first().m_sourceOffset,
           sheetInlineCell(sheet, 1, 0).m_source.size());
  manager->seedImageData(QStringLiteral("feedback.png"), bytes);
  manager->setPreviewEnabled(PreviewData::ImageLink, true);
  manager->updateImageLinks(editor.getHighlighter()->getImageLinks());
  manager->updateMathBlocks({math});
  QTRY_COMPARE(sheetInlineObjectCount(sheet), 2);
  flushSheet(sheet);
  QCOMPARE(commits.count(), 0);
  QCOMPARE(editor.document()->toPlainText(), before);
  QCOMPARE(editor.document()->availableUndoSteps(), undoSteps);
  sheet->setFocus();
  QTRY_VERIFY(sheet->hasFocus());
  QTest::keyClick(sheet, Qt::Key_Z, Qt::ControlModifier);
  QCOMPARE(editor.document()->toPlainText(), source);
}

void TestInteractivePreview::testTableInlinePreviewKeepsEmptyUndoHistory() {
  const QString source = QStringLiteral("| head | other |\n| --- | --- |\n"
                                        "| ![x](feedback-empty.png) $x$ | tail |\n\n");
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  auto manager = editor.getPreviewMgr();
  manager->setPreviewEnabled(false);
  setTextAndSettle(editor, source);
  auto widget = singlePreviewWidget(editor);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);
  QCOMPARE(sheetInlineObjectCount(sheet), 0);
  // setText() records source block formatting. Establish an empty source
  // history before publishing any resources, and require it to stay empty.
  editor.document()->clearUndoRedoStacks();
  QVERIFY(!editor.document()->isUndoAvailable());
  QSignalSpy undoCommands(editor.document(), &QTextDocument::undoCommandAdded);
  QSignalSpy commits(widget->previewContext(), &PreviewWidgetContext::replacementFinished);
  manager->seedImageData(QStringLiteral("feedback-empty.png"),
                         previewImageBytes(QSize(24, 12), qRgb(200, 20, 30)));
  manager->setPreviewEnabled(true);
  QTRY_COMPARE(sheetInlineObjectCount(sheet), 1);
  auto math = mathPreviewItem(editor.document()->findBlockByNumber(2), QStringLiteral("$x$"),
                              QStringLiteral("table-empty-undo"));
  manager->updateMathBlocks({math});
  QTRY_COMPARE(sheetInlineObjectCount(sheet), 2);
  math->m_logicalSize = QSize(120, 60);
  math->m_backgroundColor = qRgb(30, 40, 50);
  manager->updateMathBlocks({math});
  QTRY_COMPARE(sheetInlineCell(sheet, 1, 0).m_objects.at(1).m_format.toImageFormat().height(),
               qreal(60));
  manager->updateMathBlocks({math});
  manager->updateImageLinks(editor.getHighlighter()->getImageLinks());
  settle(editor);
  flushSheet(sheet);
  QCOMPARE(editor.document()->toPlainText(), source);
  QCOMPARE(editor.document()->availableUndoSteps(), 0);
  QVERIFY(!editor.document()->isUndoAvailable());
  QCOMPARE(undoCommands.count(), 0);
  QCOMPARE(commits.count(), 0);
  manager->clearPreview();
  QTRY_COMPARE(sheetInlineObjectCount(sheet), 0);
  QCOMPARE(editor.document()->availableUndoSteps(), 0);
  QVERIFY(!editor.document()->isUndoAvailable());
  QCOMPARE(undoCommands.count(), 0);
}

void TestInteractivePreview::testTableInlinePreviewSourceTypeFlags() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  auto manager = editor.getPreviewMgr();
  const auto bytes = previewImageBytes(QSize(24, 12), qRgb(200, 20, 30));
  manager->seedImageData(QStringLiteral("feedback.png"), bytes);
  const QString source =
      QStringLiteral("| h | other |\n| --- | --- |\n| ![x](feedback.png) $x$ | tail |\n");
  setTextAndSettle(editor, source);
  auto sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);
  auto math = mathPreviewItem(editor.document()->findBlockByNumber(2), QStringLiteral("$x$"),
                              QStringLiteral("table-type-flags"));
  manager->updateMathBlocks({math});
  QTRY_COMPARE(sheetInlineObjectCount(sheet), 2);
  auto imageOnly = makeConfig();
  imageOnly->m_inplacePreviewSources &= ~MarkdownEditorConfig::Math;
  manager->seedImageData(QStringLiteral("feedback.png"), bytes);
  editor.setConfig(imageOnly);
  settle(editor);
  sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);
  manager->updateMathBlocks({math});
  QTRY_COMPARE(sheetInlineObjectCount(sheet), 1);
  manager->seedImageData(QStringLiteral("feedback.png"), bytes);
  editor.setConfig(makeConfig());
  settle(editor);
  sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);
  manager->updateMathBlocks({math});
  QTRY_COMPARE(sheetInlineObjectCount(sheet), 2);
  // setConfig also reapplies source block formatting. Test its type mask here;
  // source undo isolation is tested through the preview-only API separately.
  QCOMPARE(editor.document()->toPlainText(), source);
}

void TestInteractivePreview::testTableInlinePreviewRowMapping_data() {
  QTest::addColumn<QString>("headerPrefix");
  QTest::addColumn<QString>("rowPrefix");
  QTest::newRow("plain") << QString() << QString();
  QTest::newRow("quote") << QStringLiteral("> ") << QStringLiteral("> ");
  QTest::newRow("list") << QStringLiteral("- ") << QStringLiteral("  ");
}

void TestInteractivePreview::testTableInlinePreviewRowMapping() {
  QFETCH(QString, headerPrefix);
  QFETCH(QString, rowPrefix);
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  auto manager = editor.getPreviewMgr();
  manager->seedImageData(QStringLiteral("mapping.png"),
                         previewImageBytes(QSize(24, 12), qRgb(130, 30, 200)));
  const QString image = QStringLiteral("![same](mapping.png)");
  const QString astral = QString::fromUtf8("\xF0\x9F\x9A\x80");
  const QVector<QVector<QString>> cells{
      {image + QStringLiteral(" $h$"), image},
      {astral + QStringLiteral(" pre\\| ") + image, image + QStringLiteral(" $b$")}};
  const QString source = headerPrefix +
                         QStringLiteral("| %1 | %2 |\n").arg(cells.at(0).at(0), cells.at(0).at(1)) +
                         rowPrefix + QStringLiteral("| --- | --- |\n") + rowPrefix +
                         QStringLiteral("| %1 | %2 |\n").arg(cells.at(1).at(0), cells.at(1).at(1));
  setTextAndSettle(editor, source);
  auto sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);
  auto header = mathPreviewItem(editor.document()->firstBlock(), QStringLiteral("$h$"),
                                QStringLiteral("mapping-header"));
  auto body = mathPreviewItem(editor.document()->findBlockByNumber(2), QStringLiteral("$b$"),
                              QStringLiteral("mapping-body"));
  manager->updateMathBlocks({header, body});
  QTRY_COMPARE(sheetInlineObjectCount(sheet), 6);
  QCOMPARE(sheetTable(sheet)->rows(), 2);
  QCOMPARE(sheetTable(sheet)->columns(), 2);
  for (int row = 0; row < 2; ++row) {
    for (int column = 0; column < 2; ++column) {
      const auto actual = sheetInlineCell(sheet, row, column);
      const QString expected = cells.at(row).at(column);
      QCOMPARE(actual.m_source, expected);
      QCOMPARE(actual.m_objects.size(), row == column ? 2 : 1);
      QCOMPARE(actual.m_objects.first().m_sourceOffset, expected.indexOf(image) + image.size());
      QCOMPARE(actual.m_objects.first().m_image.toImage().pixel(0, 0), qRgb(130, 30, 200));
      if (row == column) {
        QCOMPARE(actual.m_objects.last().m_sourceOffset, expected.size());
      }
    }
  }
  QCOMPARE(editor.document()->toPlainText(), source);
}

void TestInteractivePreview::testTableInlinePreviewCanonicalEcho_data() {
  QTest::addColumn<QString>("liveCell");
  QTest::addColumn<QString>("publishedCell");
  QTest::newRow("bare-pipe-before-image") << QStringLiteral("left| ![x](canonical.png) $x$")
                                          << QStringLiteral("left\\| ![x](canonical.png) $x$");
  QTest::newRow("bare-pipe-in-alt") << QStringLiteral("![a|b](canonical.png) $x$")
                                    << QStringLiteral("![a\\|b](canonical.png) $x$");
  QTest::newRow("leading-and-trailing-whitespace")
      << QStringLiteral("  ![x](canonical.png) $x$  ") << QStringLiteral("![x](canonical.png) $x$");
  const QString astral = QString::fromUtf8("\xF0\x9F\x9A\x80");
  QTest::newRow("combined-utf16-escaping-and-trimming")
      << QStringLiteral("  ") + astral + QStringLiteral(" pre| ![a|b](canonical.png) $x$  ")
      << astral + QStringLiteral(" pre\\| ![a\\|b](canonical.png) $x$");
}

void TestInteractivePreview::testTableInlinePreviewCanonicalEcho() {
  QFETCH(QString, liveCell);
  QFETCH(QString, publishedCell);
  auto config = makeConfig();
  config->m_autoFormatTableSourceEnabled = false;
  VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_table));
  QPointer<QTextEdit> sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);
  sheet->setFocus();
  editCell(sheet, 1, 0, liveCell);
  auto manager = editor.getPreviewMgr();
  manager->seedImageData(QStringLiteral("canonical.png"),
                         previewImageBytes(QSize(24, 12), qRgb(50, 160, 20)));
  flushSheet(sheet);
  QVERIFY(editor.document()->toPlainText().contains(publishedCell));
  settle(editor);
  QVERIFY(sheet);
  QCOMPARE(sheetView(singlePreviewWidget(editor)), sheet.data());
  QCOMPARE(sheetInlineCell(sheet, 1, 0).m_source, liveCell);
  auto math = mathPreviewItem(editor.document()->findBlockByNumber(2), QStringLiteral("$x$"),
                              QStringLiteral("canonical-math"));
  manager->updateMathBlocks({math});
  QTRY_COMPARE(sheetInlineObjectCount(sheet), 2);
  const auto actual = sheetInlineCell(sheet, 1, 0);
  QCOMPARE(actual.m_source, liveCell);
  QCOMPARE(actual.m_objects.at(0).m_sourceOffset,
           liveCell.indexOf(QStringLiteral("canonical.png)")) +
               QStringLiteral("canonical.png)").size());
  QCOMPARE(actual.m_objects.at(1).m_sourceOffset, liveCell.indexOf(QStringLiteral("$x$")) + 3);
  selectCellContents(sheet, 1, 0);
  sheet->copy();
  QCOMPARE(QApplication::clipboard()->text(), liveCell);
}

void TestInteractivePreview::testTableInlinePreviewRejectsUnboundSpans_data() {
  QTest::addColumn<int>("kind");
  QTest::newRow("code-wrapped-math") << 0;
  QTest::newRow("cross-cell-math") << 1;
  QTest::newRow("partial-math-span") << 2;
  QTest::newRow("code-block-source") << 3;
  QTest::newRow("math-raster-over-image-source") << 4;
}

void TestInteractivePreview::testTableInlinePreviewRejectsUnboundSpans() {
  QFETCH(int, kind);
  auto config = makeConfig();
  config->m_inplacePreviewSources &= ~MarkdownEditorConfig::ImageLink;
  VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());
  const QString cell = kind == 0   ? QStringLiteral("`$x$`")
                       : kind == 4 ? QStringLiteral("![x](unbound.png)")
                                   : QStringLiteral("$x$");
  const QString source =
      QStringLiteral("| head | other |\n| --- | --- |\n| %1 | $y$ |\n").arg(cell);
  setTextAndSettle(editor, source);
  auto sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);
  const auto block = editor.document()->findBlockByNumber(2);
  const QString element = kind == 4 ? cell : QStringLiteral("$x$");
  auto math = mathPreviewItem(block, element, QStringLiteral("unbound-math"));
  if (kind == 1) {
    math->m_endPos = block.position() + block.text().indexOf(QStringLiteral("$y$")) + 3;
  } else if (kind == 2) {
    ++math->m_startPos;
  }
  if (kind == 3) {
    editor.getPreviewMgr()->updateCodeBlocks({math});
  } else {
    editor.getPreviewMgr()->updateMathBlocks({math});
  }
  QTest::qWait(60);
  QCOMPARE(sheetInlineObjectCount(sheet), 0);
  QCOMPARE(sheetInlineCell(sheet, 1, 0).m_source, cell);
  QCOMPARE(editor.document()->toPlainText(), source);
}

void TestInteractivePreview::testTableInlinePreviewRejectsStalePublication() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  const QString source = QStringLiteral("| head | other |\n| --- | --- |\n| $a$ | tail |\n");
  setTextAndSettle(editor, source);
  QPointer<QTextEdit> sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);
  auto item = mathPreviewItem(editor.document()->findBlockByNumber(2), QStringLiteral("$a$"),
                              QStringLiteral("stale-before-queue"));
  bool sawStaleObject = false;
  QObject observer;
  connect(sheet->document(), &QTextDocument::contentsChanged, &observer, [&]() {
    if (sheet && sheetInlineObjectCount(sheet) != 0) {
      sawStaleObject = true;
    }
  });
  editor.getPreviewMgr()->updateMathBlocks({item});
  // No event-loop turn between synchronous publication capture and the edit.
  auto cursor = editor.document()->find(QStringLiteral("$a$"));
  QVERIFY(!cursor.isNull());
  cursor.insertText(QStringLiteral("prefix $b$"));
  settle(editor);
  auto current = sheetView(singlePreviewWidget(editor));
  QVERIFY(current);
  QCOMPARE(sheetInlineCell(current, 1, 0).m_source, QStringLiteral("prefix $b$"));
  QCOMPARE(sheetInlineObjectCount(current), 0);
  QVERIFY(!sawStaleObject);
  auto fresh = mathPreviewItem(editor.document()->findBlockByNumber(2), QStringLiteral("$b$"),
                               QStringLiteral("fresh-after-queue"));
  editor.getPreviewMgr()->updateMathBlocks({fresh});
  QTRY_COMPARE(sheetInlineObjectCount(current), 1);
  QCOMPARE(sheetInlineCell(current, 1, 0).m_objects.first().m_sourceOffset,
           QStringLiteral("prefix $b$").size());
}

void TestInteractivePreview::testTableInlinePreviewDirtyCellBeforeResult() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_table));
  QPointer<QTextEdit> sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);
  sheet->setFocus();
  editCell(sheet, 1, 0, QStringLiteral("$a$"));
  flushSheet(sheet);
  const QString committedA = editor.document()->toPlainText();
  auto itemA = mathPreviewItem(editor.document()->findBlockByNumber(2), QStringLiteral("$a$"),
                               QStringLiteral("dirty-result-a"));
  editCell(sheet, 1, 0, QStringLiteral("$b$"));
  editor.getPreviewMgr()->updateMathBlocks({itemA});
  settle(editor);
  QVERIFY(sheet);
  QCOMPARE(sheetInlineCell(sheet, 1, 0).m_source, QStringLiteral("$b$"));
  QCOMPARE(sheetInlineObjectCount(sheet), 0);
  QCOMPARE(editor.document()->toPlainText(), committedA);

  flushSheet(sheet);
  settle(editor);
  auto itemB = mathPreviewItem(editor.document()->findBlockByNumber(2), QStringLiteral("$b$"),
                               QStringLiteral("dirty-result-b"));
  editor.getPreviewMgr()->updateMathBlocks({itemB});
  QTRY_COMPARE(sheetInlineObjectCount(sheet), 1);
  // An unrelated dirty edit shifts the existing bound construct. Republishing
  // the still-current source row must preserve it, not apply that row's offsets.
  auto cursor = sheetTable(sheet)->cellAt(1, 0).firstCursorPosition();
  cursor.insertText(QStringLiteral("lead "));
  QCOMPARE(sheetInlineCell(sheet, 1, 0).m_source, QStringLiteral("lead $b$"));
  QCOMPARE(sheetInlineObjectCount(sheet), 1);
  QCOMPARE(sheetInlineCell(sheet, 1, 0).m_objects.first().m_sourceOffset, 8);
  editor.getPreviewMgr()->updateMathBlocks({itemB});
  QTest::qWait(60);
  QCOMPARE(sheetInlineObjectCount(sheet), 1);
  QCOMPARE(sheetInlineCell(sheet, 1, 0).m_objects.first().m_sourceOffset, 8);
}

void TestInteractivePreview::testTableInlinePreviewUsesRebasedLiveAnchor() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  const QString source =
      QStringLiteral("intro\n\n| head | other |\n| --- | --- |\n| $x$ | tail |\n");
  setTextAndSettle(editor, source);
  auto sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);
  const auto block = editor.document()->findBlockByNumber(4);
  auto math = mathPreviewItem(block, QStringLiteral("$x$"), QStringLiteral("rebased-inline"));
  editor.getPreviewMgr()->updateMathBlocks({math});
  // The block handle and text remain current; only every absolute source
  // position moves before the queued host application can run.
  QTextCursor cursor(editor.document());
  cursor.insertText(QStringLiteral("new paragraph\n\n"));
  QCOMPARE(block.blockNumber(), 6);
  QCOMPARE(block.text(), QStringLiteral("| $x$ | tail |"));
  settle(editor);
  sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);
  QTRY_COMPARE(sheetInlineObjectCount(sheet), 1);
  QCOMPARE(sheetInlineCell(sheet, 1, 0).m_source, QStringLiteral("$x$"));
  QCOMPARE(sheetInlineCell(sheet, 1, 0).m_objects.first().m_sourceOffset, 3);
  QCOMPARE(editor.document()->toPlainText(), QStringLiteral("new paragraph\n\n") + source);
}

void TestInteractivePreview::testTableInlinePreviewClearBeforeFreshPublication_data() {
  QTest::addColumn<int>("operation");
  QTest::newRow("empty-publication") << 0;
  QTest::newRow("disable-image") << 1;
  QTest::newRow("reader-policy-change") << 2;
}

void TestInteractivePreview::testTableInlinePreviewClearBeforeFreshPublication() {
  QFETCH(int, operation);
  QByteArray bytes = previewImageBytes(QSize(24, 12), qRgb(200, 20, 30));
  bool allowOld = true;
  const PreviewMgr::ResourceReader reader = [&](const QString &p_destination, QByteArray &p_data) {
    if (!allowOld && p_destination == QStringLiteral("old.png")) {
      return false;
    }
    p_data = bytes;
    return true;
  };
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  auto manager = editor.getPreviewMgr();
  manager->setResourceReader(reader, true);
  const QString source = QStringLiteral("| head | other |\n| --- | --- |\n"
                                        "| ![old](old.png) | ![fresh](fresh.png) |\n");
  setTextAndSettle(editor, source);
  auto sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);
  QTRY_COMPARE(sheetInlineObjectCount(sheet), 2);
  const auto links = editor.getHighlighter()->getImageLinks();
  QCOMPARE(links.size(), 2);

  // This still-valid local binding normally survives stale source offsets.
  // Revocation must retire its copied pixels even while the cell is dirty.
  auto cursor = sheetTable(sheet)->cellAt(1, 0).firstCursorPosition();
  cursor.insertText(QStringLiteral("lead "));
  QCOMPARE(sheetInlineCell(sheet, 1, 0).m_source, QStringLiteral("lead ![old](old.png)"));
  QCOMPARE(sheetInlineObjectCount(sheet), 2);
  allowOld = false;
  bytes = previewImageBytes(QSize(24, 12), qRgb(20, 200, 30));
  if (operation == 0) {
    manager->updateImageLinks({});
  } else if (operation == 1) {
    manager->setPreviewEnabled(PreviewData::ImageLink, false);
    manager->setPreviewEnabled(PreviewData::ImageLink, true);
  } else {
    manager->setResourceReader(reader, true);
  }
  // Deliberately publish before returning to the event loop. The new nonempty
  // publication must not overwrite the clear owed to the dirty first cell.
  manager->updateImageLinks({links.last()});
  QCoreApplication::processEvents();
  QCOMPARE(sheetInlineCell(sheet, 1, 0).m_objects.size(), 0);
  const auto fresh = sheetInlineCell(sheet, 1, 1);
  QCOMPARE(fresh.m_objects.size(), 1);
  QCOMPARE(fresh.m_objects.first().m_image.toImage().pixelColor(0, 0), QColor(20, 200, 30));
  QCOMPARE(editor.document()->toPlainText(), source);
  QCOMPARE(sheetInlineCell(sheet, 1, 0).m_source, QStringLiteral("lead ![old](old.png)"));

  // Revoking the reader remains deny-all; neither a captured sheet resource
  // nor another publication may bypass the outer resource policy.
  manager->setResourceReader({}, true);
  manager->updateImageLinks(links);
  QCoreApplication::processEvents();
  QCOMPARE(sheetInlineObjectCount(sheet), 0);
  QCOMPARE(editor.document()->toPlainText(), source);
}

void TestInteractivePreview::testTableInlinePreviewRetirementAndRemoval() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  auto manager = editor.getPreviewMgr();
  const auto bytes = previewImageBytes(QSize(24, 12), qRgb(100, 180, 20));
  manager->seedImageData(QStringLiteral("lifecycle.png"), bytes);
  const QString source = QStringLiteral("| head | other |\n| --- | --- |\n"
                                        "| ![x](lifecycle.png) $x$ | tail |\n");
  setTextAndSettle(editor, source);
  QPointer<QTextEdit> sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);
  auto math = mathPreviewItem(editor.document()->findBlockByNumber(2), QStringLiteral("$x$"),
                              QStringLiteral("lifecycle-math"));
  manager->updateMathBlocks({math});
  QTRY_COMPARE(sheetInlineObjectCount(sheet), 2);
  const QUrl retired(sheetInlineCell(sheet, 1, 0).m_objects.last().m_format.toImageFormat().name());
  manager->updateMathBlocks({});
  QTRY_COMPARE(sheetInlineObjectCount(sheet), 1);
  QVERIFY(!sheet->document()->resource(QTextDocument::ImageResource, retired).isValid());
  QCOMPARE(sheetInlineCell(sheet, 1, 0).m_objects.first().m_sourceOffset,
           QStringLiteral("![x](lifecycle.png)").size());
  manager->updateMathBlocks({math});
  QTRY_COMPARE(sheetInlineObjectCount(sheet), 2);

  editor.setInplacePreviewEnabled(false);
  QTRY_VERIFY(sheet.isNull());
  QVERIFY(previewWidgets(editor).isEmpty());
  QCOMPARE(editor.document()->toPlainText(), source);
  manager->seedImageData(QStringLiteral("lifecycle.png"), bytes);
  editor.setInplacePreviewEnabled(true);
  settle(editor);
  sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);
  manager->updateMathBlocks({math});
  QTRY_COMPARE(sheetInlineObjectCount(sheet), 2);

  // Removal while an application pass is still queued must not resurrect the
  // old widget or leave its cached formula attached to a later table.
  manager->updateMathBlocks({math});
  auto cursor = QTextCursor(editor.document());
  cursor.select(QTextCursor::Document);
  cursor.insertText(QStringLiteral("table removed\n"));
  settle(editor);
  QTRY_VERIFY(sheet.isNull());
  QVERIFY(previewWidgets(editor).isEmpty());
  QCOMPARE(editor.document()->toPlainText(), QStringLiteral("table removed\n"));
  const QString replacement = QStringLiteral("| head | other |\n| --- | --- |\n| $z$ | tail |\n");
  setTextAndSettle(editor, replacement);
  sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);
  QCOMPARE(sheetInlineObjectCount(sheet), 0);
  QCOMPARE(sheetInlineCell(sheet, 1, 0).m_source, QStringLiteral("$z$"));
  auto current = mathPreviewItem(editor.document()->findBlockByNumber(2), QStringLiteral("$z$"),
                                 QStringLiteral("lifecycle-replacement"));
  manager->updateMathBlocks({current});
  QTRY_COMPARE(sheetInlineObjectCount(sheet), 1);
}

void TestInteractivePreview::testTableInlinePreviewOffscreenRealization() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 300);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  auto manager = editor.getPreviewMgr();
  manager->seedImageData(QStringLiteral("offscreen.png"),
                         previewImageBytes(QSize(24, 12), qRgb(20, 180, 190)));
  QString source;
  for (int i = 0; i < 100; ++i) {
    source += QStringLiteral("leading paragraph %1\n\n").arg(i);
  }
  source += QStringLiteral("| head | other |\n| --- | --- |\n"
                           "| ![x](offscreen.png) $x$ | tail |\n\n");
  for (int i = 0; i < 100; ++i) {
    source += QStringLiteral("trailing paragraph %1\n\n").arg(i);
  }
  setTextAndSettle(editor, source);
  QVERIFY(previewWidgets(editor).isEmpty());
  const auto formula = editor.document()->find(QStringLiteral("$x$"));
  QVERIFY(!formula.isNull());
  auto math =
      mathPreviewItem(formula.block(), QStringLiteral("$x$"), QStringLiteral("offscreen-math"));
  manager->updateMathBlocks({math});
  QTest::qWait(60);
  QVERIFY(previewWidgets(editor).isEmpty());
  QSignalSpy mathRequests(manager, &PreviewMgr::requestUpdateMathBlocks);
  auto widget = scrollUntilPreviewRealized(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);
  QTRY_COMPARE(sheetInlineObjectCount(sheet), 2);
  QCOMPARE(sheetInlineCell(sheet, 1, 0).m_source, QStringLiteral("![x](offscreen.png) $x$"));
  QCOMPARE(mathRequests.count(), 0);
  QCOMPARE(editor.document()->toPlainText(), source);
}

void TestInteractivePreview::testHtmlTableInlinePreviewsRemainSourceOnly() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  auto manager = editor.getPreviewMgr();
  manager->seedImageData(QStringLiteral("html-inline.png"),
                         previewImageBytes(QSize(24, 12), qRgb(20, 180, 190)));
  const QString cellSource = QStringLiteral("![x](html-inline.png) $x$");
  const QString source = QStringLiteral("<table>\n"
                                        "<tr><td colspan=\"2\"><!--vte-md:%1-->"
                                        "<img src=\"html-inline.png\"> $x$</td></tr>\n"
                                        "<tr><td>left</td><td>right</td></tr>\n"
                                        "</table>\n")
                             .arg(escapePayload(cellSource));
  setTextAndSettle(editor, source);
  auto sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);
  QVERIFY(!sheet->isReadOnly());
  QCOMPARE(sheetTable(sheet)->cellAt(0, 0).columnSpan(), 2);
  QCOMPARE(sheetInlineCell(sheet, 0, 0).m_source, cellSource);
  auto math = mathPreviewItem(editor.document()->findBlockByNumber(1), QStringLiteral("$x$"),
                              QStringLiteral("html-inline-math"));
  manager->updateMathBlocks({math});
  QTest::qWait(60);
  QCOMPARE(sheetInlineObjectCount(sheet), 0);
  flushSheet(sheet);
  QCOMPARE(editor.document()->toPlainText(), source);
  editCell(sheet, 1, 0, QStringLiteral("edited"));
  flushSheet(sheet);
  settle(editor);
  sheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(sheet);
  QCOMPARE(sheetInlineObjectCount(sheet), 0);
  QCOMPARE(sheetTable(sheet)->cellAt(0, 0).columnSpan(), 2);
  QCOMPARE(sheetInlineCell(sheet, 0, 0).m_source, cellSource);
  QCOMPARE(sheetInlineCell(sheet, 1, 0).m_source, QStringLiteral("edited"));
  QVERIFY(editor.document()->toPlainText().contains(QStringLiteral("colspan=\"2\"")));
}

// Public navigation locations are a snapshot of actual visible widget geometry,
// not of the layout reservations for every table in the document.
void TestInteractivePreview::testPreviewWidgetLocationsFollowGeometry() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 550);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  QString source = QLatin1String(c_table) + QStringLiteral("\n") + QLatin1String(c_table);
  for (int i = 0; i < 100; ++i) {
    source += QStringLiteral("\nfiller paragraph %1\n").arg(i);
  }
  const int offscreenStart = source.size();
  source += QStringLiteral("\n") + QLatin1String(c_table);
  for (int i = 0; i < 100; ++i) {
    source += QStringLiteral("\ntrailing paragraph %1\n").arg(i);
  }
  setTextAndSettle(editor, source);

  auto *viewport = editor.getTextEdit()->viewport();
  auto *vbar = editor.getTextEdit()->verticalScrollBar();
  vbar->setValue(vbar->minimum());
  QTRY_COMPARE(editor.getVisiblePreviewWidgetLocations().size(), 2);
  auto widgets = previewWidgets(editor);
  QCOMPARE(widgets.size(), 2);
  for (auto *widget : widgets) {
    QVERIFY(widget->previewContext()->preview()->startPos() < offscreenStart);
  }
  std::sort(widgets.begin(), widgets.end(), [](PreviewWidget *p_left, PreviewWidget *p_right) {
    return p_left->y() < p_right->y();
  });
  auto *first = widgets.first();
  const quint64 firstId = first->previewContext()->identity();

  const auto compareVisibleGeometry = [&]() {
    QList<PreviewWidget *> visible;
    for (auto *widget : previewWidgets(editor)) {
      if (widget->isVisible() && !widget->geometry().intersected(viewport->rect()).isEmpty()) {
        visible.append(widget);
      }
    }
    std::sort(visible.begin(), visible.end(),
              [viewport](PreviewWidget *p_left, PreviewWidget *p_right) {
                const QRect left = p_left->geometry().intersected(viewport->rect());
                const QRect right = p_right->geometry().intersected(viewport->rect());
                if (left.top() != right.top()) {
                  return left.top() < right.top();
                }
                if (left.left() != right.left()) {
                  return left.left() < right.left();
                }
                return p_left->previewContext()->identity() < p_right->previewContext()->identity();
              });
    const auto locations = editor.getVisiblePreviewWidgetLocations();
    QCOMPARE(locations.size(), visible.size());
    for (int i = 0; i < locations.size(); ++i) {
      QCOMPARE(locations[i].m_identity, visible[i]->previewContext()->identity());
      QCOMPARE(locations[i].m_rect, visible[i]->geometry().intersected(viewport->rect()));
    }
  };
  compareVisibleGeometry();

  vbar->setValue(vbar->value() + first->y() + first->height() / 2);
  QTRY_VERIFY(first->isVisible() && first->y() < 0 && first->geometry().bottom() >= 0);
  auto clipped = editor.getVisiblePreviewWidgetLocations();
  QVERIFY(!clipped.isEmpty());
  QCOMPARE(clipped.first().m_identity, firstId);
  QCOMPARE(clipped.first().m_rect.top(), 0);
  QVERIFY(clipped.first().m_rect.height() < first->height());
  compareVisibleGeometry();

  const int oldWidth = first->width();
  editor.resize(420, 550);
  QTRY_VERIFY(first->width() < oldWidth);
  compareVisibleGeometry();

  vbar->setValue(vbar->maximum());
  QTRY_VERIFY(editor.getVisiblePreviewWidgetLocations().isEmpty());
  QVERIFY(!editor.focusPreviewWidget(firstId));
  QCOMPARE(editor.document()->toPlainText(), source);
}

void TestInteractivePreview::testPreviewWidgetLocationsDoNotRealize() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 300);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  auto *factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  const QString source = tableBetweenFiller();
  setTextAndSettle(editor, source);
  const int initialCreates = factory->m_createCount;
  const int initialWidgets = previewWidgets(editor).size();
  for (int i = 0; i < 3; ++i) {
    QVERIFY(editor.getVisiblePreviewWidgetLocations().isEmpty());
  }
  QCOMPARE(factory->m_createCount, initialCreates);
  QCOMPARE(previewWidgets(editor).size(), initialWidgets);

  auto *vbar = editor.getTextEdit()->verticalScrollBar();
  const int step = qMax(1, editor.getTextEdit()->viewport()->height() / 4);
  for (int value = vbar->minimum(); value <= vbar->maximum(); value += step) {
    vbar->setValue(value);
    QTest::qWait(20);
    if (!editor.getVisiblePreviewWidgetLocations().isEmpty()) {
      break;
    }
  }
  QCOMPARE(editor.getVisiblePreviewWidgetLocations().size(), 1);
  const quint64 id = editor.getVisiblePreviewWidgetLocations().first().m_identity;
  const int creates = factory->m_createCount;
  const auto cursor = editor.getTextEdit()->textCursor();
  const int scroll = vbar->value();
  for (int i = 0; i < 3; ++i) {
    const auto locations = editor.getVisiblePreviewWidgetLocations();
    QCOMPARE(locations.size(), 1);
    QCOMPARE(locations.first().m_identity, id);
  }
  QCOMPARE(factory->m_createCount, creates);
  QCOMPARE(editor.getTextEdit()->textCursor().position(), cursor.position());
  QCOMPARE(vbar->value(), scroll);
  QCOMPARE(editor.document()->toPlainText(), source);
}

void TestInteractivePreview::testPreviewWidgetLocationsRejectHiddenAndDisabled() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  setTextAndSettle(editor, QLatin1String(c_table));
  auto *widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  QTRY_COMPARE(editor.getVisiblePreviewWidgetLocations().size(), 1);
  const quint64 id = widget->previewContext()->identity();

  widget->hide();
  QVERIFY(editor.getVisiblePreviewWidgetLocations().isEmpty());
  QVERIFY(!editor.focusPreviewWidget(id));
  widget->show();
  QCOMPARE(editor.getVisiblePreviewWidgetLocations().size(), 1);

  editor.hide();
  QVERIFY(editor.getVisiblePreviewWidgetLocations().isEmpty());
  QVERIFY(!editor.focusPreviewWidget(id));
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  QTRY_COMPARE(editor.getVisiblePreviewWidgetLocations().size(), 1);

  // These checks precede the queued teardown: an old widget may still exist,
  // but a disabled host/type must already reject its identity.
  editor.setInplacePreviewEnabled(false);
  QVERIFY(editor.getVisiblePreviewWidgetLocations().isEmpty());
  QVERIFY(!editor.focusPreviewWidget(id));
  settle(editor);
  editor.setInplacePreviewEnabled(true);
  settle(editor);
  QTRY_COMPARE(editor.getVisiblePreviewWidgetLocations().size(), 1);
  const quint64 enabledId = editor.getVisiblePreviewWidgetLocations().first().m_identity;
  auto config = makeConfig();
  config->m_inplacePreviewSources &= ~MarkdownEditorConfig::Table;
  editor.setConfig(config);
  QVERIFY(editor.getVisiblePreviewWidgetLocations().isEmpty());
  QVERIFY(!editor.focusPreviewWidget(enabledId));
}

void TestInteractivePreview::testPreviewWidgetFocusPreservesFoldedSourceAndScroll() {
  VMarkdownEditor editor(makeAutoFoldConfig(true), QSharedPointer<TextEditorParameters>::create());
  editor.resize(600, 300);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  setTextAndSettle(editor, tableAboveFiller());
  settleFolding();
  QVERIFY(!blockVisible(editor, 1));
  auto *widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto *sheet = sheetView(widget);
  QVERIFY(sheet);
  auto *textEdit = editor.getTextEdit();
  auto *vbar = textEdit->verticalScrollBar();
  auto *hbar = textEdit->horizontalScrollBar();
  putEditorCaretInBlock(editor, 20);
  vbar->setValue(vbar->value() + widget->y() + widget->height() / 2);
  QTRY_VERIFY(widget->isVisible() && widget->y() < 0);
  QTRY_COMPARE(editor.getVisiblePreviewWidgetLocations().size(), 1);
  const auto location = editor.getVisiblePreviewWidgetLocations().first();
  QCOMPARE(location.m_identity, widget->previewContext()->identity());
  QCOMPARE(location.m_rect, widget->geometry().intersected(textEdit->viewport()->rect()));
  const int vertical = vbar->value();
  const int horizontal = hbar->value();
  const QString source = editor.document()->toPlainText();
  const int sourceStart = widget->previewContext()->preview()->startPos();
  const int sourceEnd = widget->previewContext()->preview()->endPos();
  QSignalSpy vspy(vbar, &QScrollBar::valueChanged);
  QSignalSpy hspy(hbar, &QScrollBar::valueChanged);

  QVERIFY(editor.focusPreviewWidget(location.m_identity));
  QVERIFY(sheet->hasFocus());
  settleCursorLineSync();
  QVERIFY(sheet->hasFocus());
  QCOMPARE(vspy.count(), 0);
  QCOMPARE(hspy.count(), 0);
  QCOMPARE(vbar->value(), vertical);
  QCOMPARE(hbar->value(), horizontal);
  QCOMPARE(editor.document()->toPlainText(), source);
  QVERIFY(!blockVisible(editor, 1));

  QTextCursor remove(editor.document());
  remove.setPosition(sourceStart);
  remove.setPosition(sourceEnd, QTextCursor::KeepAnchor);
  remove.removeSelectedText();
  // Reject the collapsed live anchor even before a new parse drops the item.
  QVERIFY(!editor.focusPreviewWidget(location.m_identity));
  QVERIFY(editor.getVisiblePreviewWidgetLocations().isEmpty());
  settle(editor);
  QVERIFY(previewWidgets(editor).isEmpty());
  QVERIFY(!editor.focusPreviewWidget(location.m_identity));
}

void TestInteractivePreview::testPreviewWidgetFocusUsesProxyAndRevalidates() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  auto *factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QLatin1String(c_table));
  auto *widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto *proxy = new QLineEdit(widget);
  proxy->setGeometry(widget->rect());
  proxy->show();
  widget->setFocusProxy(proxy);
  editor.activateWindow();
  editor.getTextEdit()->setFocus();
  QTRY_VERIFY(editor.getTextEdit()->hasFocus());
  QTRY_COMPARE(editor.getVisiblePreviewWidgetLocations().size(), 1);
  const quint64 id = editor.getVisiblePreviewWidgetLocations().first().m_identity;
  const QString source = editor.document()->toPlainText();
  QVERIFY(editor.focusPreviewWidget(id));
  QCOMPARE(QApplication::focusWidget(), proxy);
  settleCursorLineSync();
  QCOMPARE(editor.document()->toPlainText(), source);

  editor.getTextEdit()->setFocus();
  QTRY_VERIFY(editor.getTextEdit()->hasFocus());
  const QPointer<PreviewWidget> guardedWidget(widget);
  const auto connection = connect(qApp, &QApplication::focusChanged, &editor,
                                  [widget, proxy](QWidget *, QWidget *p_now) {
                                    if (p_now == proxy) {
                                      widget->hide();
                                      widget->deleteLater();
                                    }
                                  });
  QVERIFY(!editor.focusPreviewWidget(id));
  disconnect(connection);
  QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
  QVERIFY(guardedWidget.isNull());
  QVERIFY(!editor.focusPreviewWidget(id));
  QVERIFY(editor.getVisiblePreviewWidgetLocations().isEmpty());
}

void TestInteractivePreview::testPreviewWidgetFocusRejectsBlockedHost() {
  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  auto *factory = new RecordingPreviewFactory({PreviewElementType::Table});
  QVERIFY(editor.registerPreviewWidgetFactory(factory, 5));
  setTextAndSettle(editor, QLatin1String(c_table));
  QCOMPARE(factory->m_widgets.size(), 1);
  auto *widget = factory->m_widgets.first();
  auto *proxy = new QLineEdit(widget);
  proxy->setGeometry(widget->rect());
  proxy->show();
  widget->setFocusProxy(proxy);
  editor.activateWindow();
  editor.getTextEdit()->setFocus();
  QTRY_VERIFY(editor.getTextEdit()->hasFocus());
  const quint64 id = widget->previewContext()->identity();
  bool invoked = false;
  bool focusedWhileBlocked = true;
  bool emptyWhileBlocked = false;
  widget->m_duringSpin = [&]() {
    invoked = true;
    focusedWhileBlocked = editor.focusPreviewWidget(id);
    emptyWhileBlocked = editor.getVisiblePreviewWidgetLocations().isEmpty();
  };
  widget->m_spinOnNextSetPreview = true;
  settle(editor);
  QVERIFY(invoked);
  QVERIFY(!focusedWhileBlocked);
  QVERIFY(emptyWhileBlocked);
  QVERIFY(editor.getTextEdit()->hasFocus());
  QVERIFY(editor.focusPreviewWidget(id));
  QVERIFY(proxy->hasFocus());
}

void TestInteractivePreview::testDeleteTableActionRemovesPipeTableAndIsUndoable() {
  struct Case {
    const char *m_name;
    QString m_source;
    QString m_expectedAfterDelete;
  };
  const QVector<Case> cases = {
      {"middle", QStringLiteral("before\n\n| A | B |\n| --- | --- |\n| 1 | 2 |\n\nafter"),
       QStringLiteral("before\n\n\nafter")},
      {"top", QStringLiteral("| A | B |\n| --- | --- |\n| 1 | 2 |\nafter"),
       QStringLiteral("after")},
      {"end", QStringLiteral("before\n| A | B |\n| --- | --- |\n| 1 | 2 |"),
       QStringLiteral("before")},
      {"sole", QStringLiteral("| A | B |\n| --- | --- |\n| 1 | 2 |"), QString()},
  };

  for (const auto &c : cases) {
    VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
    editor.resize(640, 480);
    editor.show();
    setTextAndSettle(editor, c.m_source);

    auto widget = singlePreviewWidget(editor);
    QVERIFY2(widget, c.m_name);
    auto sheet = sheetView(widget);
    QVERIFY2(sheet, c.m_name);

    editor.activateWindow();
    sheet->setFocus();
    QTRY_VERIFY2(sheet->hasFocus(), c.m_name);

    QVERIFY2(triggerTableAction(sheet, 1, 0, "DeleteTable"), c.m_name);
    settle(editor);

    QCOMPARE(editor.document()->toPlainText(), c.m_expectedAfterDelete);
    QVERIFY2(previewWidgets(editor).isEmpty(), c.m_name);
    QTRY_VERIFY2(editor.getTextEdit()->hasFocus(), c.m_name);

    // Undo restores both the table source and its preview widget.
    editor.document()->undo();
    settle(editor);
    QCOMPARE(editor.document()->toPlainText(), c.m_source);
    QVERIFY2(singlePreviewWidget(editor) != nullptr, c.m_name);
  }
}

void TestInteractivePreview::testDeleteTableActionRemovesHtmlTableWithWhitespaceAndIsUndoable() {
  const QString source = QStringLiteral(
      "before\n\n  <table><tr><th>A</th><th>B</th></tr><tr><td>1</td><td>2</td></tr></table>   "
      "\n\nafter");
  const QString expectedAfterDelete = QStringLiteral("before\n\n\nafter");

  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(640, 480);
  editor.show();
  setTextAndSettle(editor, source);

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);

  QVERIFY(triggerTableAction(sheet, 1, 0, "DeleteTable"));
  settle(editor);

  QCOMPARE(editor.document()->toPlainText(), expectedAfterDelete);
  QVERIFY(previewWidgets(editor).isEmpty());

  editor.document()->undo();
  settle(editor);
  QCOMPARE(editor.document()->toPlainText(), source);
  QVERIFY(singlePreviewWidget(editor) != nullptr);
}

void TestInteractivePreview::testDeleteTableWithPendingEditUsesSingleUndoStep() {
  const QString source = QStringLiteral("before\n| A | B |\n| --- | --- |\n| 1 | 2 |\nafter");

  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(640, 480);
  editor.show();
  setTextAndSettle(editor, source);

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);

  editor.activateWindow();
  sheet->setFocus();
  QTRY_VERIFY(sheet->hasFocus());

  // Type an uncommitted edit into cell (1, 0).
  putCaretIn(sheet, 1, 0);
  QTest::keyClicks(sheet, QStringLiteral("dirty"));
  QCOMPARE(editor.document()->toPlainText(), source);

  // Open the real context menu on a DIFFERENT cell, hold it open past the 1000ms
  // commit debounce, and trigger Delete Table. Neither focus-out, cell-leave,
  // nor the debounce timer may flush an intermediate edit onto the undo stack.
  QVERIFY(triggerTableAction(sheet, 1, 1, "DeleteTable", 1200));
  settle(editor);

  QCOMPARE(editor.document()->toPlainText(), QStringLiteral("before\nafter"));
  QVERIFY(previewWidgets(editor).isEmpty());

  // A SINGLE undo must restore the original pre-edit table source.
  editor.document()->undo();
  settle(editor);
  QCOMPARE(editor.document()->toPlainText(), source);
  QVERIFY(singlePreviewWidget(editor) != nullptr);

  // Dismissing the menu without deleting preserves normal commit behavior.
  auto restoredSheet = sheetView(singlePreviewWidget(editor));
  QVERIFY(restoredSheet);
  restoredSheet->setFocus();
  QTRY_VERIFY(restoredSheet->hasFocus());
  putCaretIn(restoredSheet, 1, 0);
  QTest::keyClicks(restoredSheet, QStringLiteral("kept"));
  // Right-click another cell and dismiss without triggering any action.
  QVERIFY(!triggerTableAction(restoredSheet, 1, 1, nullptr));
  settle(editor);
  QVERIFY(editor.document()->toPlainText().contains(QStringLiteral("1kept")));
}

void TestInteractivePreview::testDeleteTableActionIsDisabledWhenReadOnly() {
  const QString source = QStringLiteral("| A | B |\n| --- | --- |\n| 1 | 2 |");

  VMarkdownEditor editor(makeConfig(), QSharedPointer<TextEditorParameters>::create());
  editor.resize(640, 480);
  editor.show();
  setTextAndSettle(editor, source);
  editor.setReadOnly(true);
  settle(editor);

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);

  QVERIFY(!triggerTableAction(sheet, 1, 0, "DeleteTable"));
  settle(editor);
  QCOMPARE(editor.document()->toPlainText(), source);
  QVERIFY(singlePreviewWidget(editor) != nullptr);
}

void TestInteractivePreview::testTableCellLinkInsertionMimeRelayCtrlClickAndAutoBrackets() {
  const QString source =
      QStringLiteral("| A | B |\n| --- | --- |\n| hello | [doc](https://example.com) |");

  auto cfg = makeConfig();
  VMarkdownEditor editor(cfg, QSharedPointer<TextEditorParameters>::create());
  editor.resize(640, 480);
  editor.show();
  QVERIFY(QTest::qWaitForWindowActive(&editor));
  setTextAndSettle(editor, source);

  auto widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto sheet = sheetView(widget);
  QVERIFY(sheet);
  auto *vteSheet = qobject_cast<VTextEdit *>(sheet);
  QVERIFY(vteSheet);

  // 1. Auto-brackets syncs from outer VTextEdit onto already-mounted sheet.
  editor.getTextEdit()->setAutoBracketsEnabled(true);
  editor.setConfig(cfg);
  QVERIFY(vteSheet->isAutoBracketsEnabled());
  editor.getTextEdit()->setAutoBracketsEnabled(false);
  editor.setConfig(cfg);
  QVERIFY(!vteSheet->isAutoBracketsEnabled());

  // 2. TypeLink without payload returns false so LinkInsertDialog can open;
  // beginTableCellInsertion captures the selected text and completes even after focus moves.
  sheet->setFocus();
  QTRY_VERIFY(sheet->hasFocus());
  putCaretIn(sheet, 1, 0);
  {
    auto c = sheet->textCursor();
    c.movePosition(QTextCursor::StartOfBlock);
    c.movePosition(QTextCursor::EndOfBlock, QTextCursor::KeepAnchor);
    sheet->setTextCursor(c);
  }
  QVERIFY(!editor.handleTypeAction(TypeAction::TypeLink));
  QString selected;
  const quint64 linkReq = editor.beginTableCellInsertion(&selected);
  QVERIFY(linkReq != 0);
  QCOMPARE(selected, QStringLiteral("hello"));
  // Move focus away (simulating modal LinkInsertDialog).
  editor.getTextEdit()->setFocus();
  QTRY_VERIFY(editor.getTextEdit()->hasFocus());
  QVERIFY(editor.completeTableCellInsertion(linkReq, QStringLiteral("[hello](https://vnote.org)")));
  // One-shot token rejects replay.
  QVERIFY(
      !editor.completeTableCellInsertion(linkReq, QStringLiteral("[again](https://vnote.org)")));
  QTRY_VERIFY(
      editor.document()->toPlainText().contains(QStringLiteral("[hello](https://vnote.org)")));

  // 3. Resource MIME relay works even when the sheet is NOT focused (e.g. unfocused drop).
  editor.getTextEdit()->setFocus();
  QTRY_VERIFY(editor.getTextEdit()->hasFocus());
  QMimeData imageMime;
  imageMime.setData(QStringLiteral("image/png"), QByteArray("PNGDATA"));
  bool sawCanInsert = false;
  bool sawInsertWithActiveTarget = false;
  connect(editor.getTextEdit(), &VTextEdit::canInsertFromMimeDataRequested, &editor,
          [&sawCanInsert](const QMimeData *, bool *p_handled, bool *p_allowed) {
            sawCanInsert = true;
            *p_handled = true;
            *p_allowed = true;
          });
  connect(editor.getTextEdit(), &VTextEdit::insertFromMimeDataRequested, &editor,
          [&](const QMimeData *, bool *p_handled) {
            sawInsertWithActiveTarget = editor.hasActiveTableMimeTarget();
            const quint64 dropReq = editor.beginTableCellInsertion();
            QVERIFY(dropReq != 0);
            QVERIFY(editor.completeImageInsertion(dropReq, QStringLiteral("![img](pic.png)")));
            *p_handled = true;
          });
  QPointF dropPos = sheet->cursorRect(sheet->textCursor()).center();
  QDragEnterEvent enterEv(dropPos.toPoint(), Qt::CopyAction, &imageMime, Qt::LeftButton,
                          Qt::NoModifier);
  QCoreApplication::sendEvent(sheet->viewport(), &enterEv);
  QVERIFY(enterEv.isAccepted());
  QVERIFY(sawCanInsert);
  QDropEvent dropEv(dropPos, Qt::CopyAction, &imageMime, Qt::LeftButton, Qt::NoModifier);
  QCoreApplication::sendEvent(sheet->viewport(), &dropEv);
  QVERIFY(sawInsertWithActiveTarget);
  QTRY_VERIFY(editor.document()->toPlainText().contains(QStringLiteral("![img](pic.png)")));

  // 4. Ctrl+Click activates Markdown link in cell; Ctrl+drag does NOT activate.
  QSignalSpy linkSpy(&editor, &VMarkdownEditor::tableLinkActivated);
  putCaretIn(sheet, 1, 1);
  auto linkCursor = sheet->textCursor();
  linkCursor.movePosition(QTextCursor::StartOfBlock);
  linkCursor.setPosition(linkCursor.position() + 2);
  const QPoint linkPos = sheet->cursorRect(linkCursor).center();
  // Ctrl+drag away past startDragDistance and back -> must NOT activate.
  const QPoint dragPos = linkPos + QPoint(QApplication::startDragDistance() + 12, 0);
  QTest::mousePress(sheet->viewport(), Qt::LeftButton, Qt::ControlModifier, linkPos);
  QTest::mouseMove(sheet->viewport(), dragPos);
  QTest::mouseMove(sheet->viewport(), linkPos);
  QTest::mouseRelease(sheet->viewport(), Qt::LeftButton, Qt::ControlModifier, linkPos);
  QCOMPARE(linkSpy.count(), 0);
  // Genuine Ctrl+Click -> emits tableLinkActivated.
  QTest::mouseClick(sheet->viewport(), Qt::LeftButton, Qt::ControlModifier, linkPos);
  QCOMPARE(linkSpy.count(), 1);
  QCOMPARE(linkSpy.first().first().toString(), QStringLiteral("https://example.com"));
}

void TestInteractivePreview::testTallTableTypingDoesNotScrollToFirstBlock() {
  const auto runCase = [](bool p_autoFold, bool p_scrollToTail, bool p_alignSource) {
    auto config = makeConfig();
    config->m_autoFoldPreviewedBlocksEnabled = p_autoFold;
    config->m_autoFormatTableSourceEnabled = p_alignSource;
    VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());
    editor.resize(600, 300);
    editor.show();
    QVERIFY(QTest::qWaitForWindowExposed(&editor));
    editor.activateWindow();
    QApplication::setActiveWindow(&editor);

    QString text = QStringLiteral("Intro\n\n| Col1 | Col2 |\n| --- | --- |\n");
    for (int i = 0; i < 60; ++i) {
      text += QStringLiteral("| Row %1 | Val %1 |\n").arg(i);
    }
    text += QStringLiteral("\nAfter\n");
    setTextAndSettle(editor, text);

    auto *vbar = editor.getTextEdit()->verticalScrollBar();
    QVERIFY(vbar->maximum() > 400);
    if (!p_autoFold) {
      // When unfolded, the preview sits below the 62 source lines, so scroll it into view first.
      vbar->setValue(vbar->maximum());
      QCoreApplication::processEvents();
    }
    auto *widget = singlePreviewWidget(editor);
    QVERIFY(widget);
    auto *sheet = sheetView(widget);
    QVERIFY(sheet);

    // Test both an interior scroll position and scrolling all the way into
    // ScrollBar's extra bottom tail space.
    const int tableTop = qRound(widget->previewContext()->assignedPreviewRect().top());
    const int scrolled = p_scrollToTail ? vbar->maximum() : qMin(vbar->maximum(), tableTop + 500);
    vbar->setValue(scrolled);
    QCoreApplication::processEvents();
    QCOMPARE(vbar->value(), scrolled);

    // Focus the sheet and wait for cursor-line synchronization onto the table header.
    sheet->setFocus();
    QTRY_VERIFY(sheet->hasFocus());
    QTRY_COMPARE(editor.getTextEdit()->textCursor().blockNumber(), 2);
    QCOMPARE(vbar->value(), scrolled);

    QSignalSpy vSpy(vbar, &QScrollBar::valueChanged);

    // Type into a lower cell (growing the table's serialized length; with
    // aligned source this also rewrites the folded header line).
    const QString headerBefore = editor.document()->findBlockByNumber(2).text();
    putCaretIn(sheet, 40, 1);
    QTest::keyClicks(sheet, QStringLiteral("EditedLongerTextToGrowSourceRange"));
    flushSheet(sheet);
    if (p_alignSource) {
      QVERIFY(editor.document()->findBlockByNumber(2).text() != headerBefore);
      QVERIFY(!editor.document()->findBlockByNumber(3).isVisible());
      QVERIFY(editor.document()->toPlainText().contains(
          QStringLiteral("Val 39EditedLongerTextToGrowSourceRange")));
    } else {
      QVERIFY(editor.document()->toPlainText().contains(
          QStringLiteral("| Row 39 | Val 39EditedLongerTextToGrowSourceRange |")));
    }
    QCOMPARE(vbar->value(), scrolled);
    QCOMPARE(vSpy.count(), 0);
    settle(editor);
    QCOMPARE(vbar->value(), scrolled);
    QCOMPARE(vSpy.count(), 0);

    // Rehighlighting at maximum scroll must not drop reservations or clamp vbar.
    if (p_scrollToTail) {
      editor.getHighlighter()->rehighlight();
      QCoreApplication::processEvents();
      QCOMPARE(vbar->value(), scrolled);
      QCOMPARE(vSpy.count(), 0);
    }
    // Structural edit (inserting a row below) must also keep the viewport scroll position.
    const int blocksBefore = editor.document()->blockCount();
    QVERIFY(triggerTableAction(sheet, 40, 1, "InsertRowBelow"));
    flushSheet(sheet);
    QCOMPARE(sheetTable(sheet)->rows(), 62);
    QCOMPARE(editor.document()->blockCount(), blocksBefore + 1);
    QCOMPARE(vbar->value(), scrolled);
    settle(editor);
    QCOMPARE(vbar->value(), scrolled);
  };

  runCase(true, false, false);
  runCase(true, true, false);
  runCase(true, true, true);
  runCase(false, false, false);
  runCase(false, true, false);

  // Same-start blockquote wrapper fold: folding the longer wrapper hides the
  // nested table preview instead of promoting it onto the wrapper header.
  {
    auto config = makeConfig();
    config->m_autoFoldPreviewedBlocksEnabled = false;
    VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());
    editor.resize(600, 300);
    editor.show();
    QVERIFY(QTest::qWaitForWindowExposed(&editor));
    setTextAndSettle(editor, QStringLiteral("> | A | B |\n"
                                            "> | --- | --- |\n"
                                            "> | x | y |\n"
                                            ">\n"
                                            "> Additional quoted content\n"));
    QVERIFY(singlePreviewWidget(editor) && singlePreviewWidget(editor)->isVisible());
    QTextCursor top(editor.document()->firstBlock());
    editor.getTextEdit()->setTextCursor(top);
    QVERIFY(editor.foldAtCursor());
    QCoreApplication::processEvents();
    QVERIFY(!editor.document()->findBlockByNumber(2).isVisible());
    QVERIFY(!singlePreviewWidget(editor) || !singlePreviewWidget(editor)->isVisible());
    QVERIFY(editor.unfoldAtCursor());
    QCoreApplication::processEvents();
    QVERIFY(editor.document()->findBlockByNumber(2).isVisible());
    QTRY_VERIFY(singlePreviewWidget(editor) && singlePreviewWidget(editor)->isVisible());
  }
}

void TestInteractivePreview::
    testViewportWidgetFocusSkipsEnsureCursorVisibleAndRestoresNormalScrolling() {
  auto config = makeConfig();
  config->m_autoFoldPreviewedBlocksEnabled = true;
  VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());
  editor.resize(500, 260);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));
  editor.activateWindow();
  QApplication::setActiveWindow(&editor);

  QString text = QStringLiteral("Intro ");
  text += QString(300, QLatin1Char('x'));
  text += QStringLiteral("\n\n| Col1 | Col2 |\n| --- | --- |\n");
  for (int i = 0; i < 60; ++i) {
    text += QStringLiteral("| Row %1 | Val %1 |\n").arg(i);
  }
  text += QStringLiteral("\nAfter\n");
  setTextAndSettle(editor, text);

  auto *edit = editor.getTextEdit();
  auto *vbar = edit->verticalScrollBar();
  auto *hbar = edit->horizontalScrollBar();
  auto *widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto *sheet = sheetView(widget);
  QVERIFY(sheet);
  QVERIFY(vbar->maximum() > 400);

  const int scrolled = qMin(vbar->maximum(), 600);
  vbar->setValue(scrolled);
  QCoreApplication::processEvents();
  QCOMPARE(vbar->value(), scrolled);

  sheet->setFocus();
  QTRY_VERIFY(sheet->hasFocus());
  QVERIFY(edit->isViewportWidgetFocused());

  QSignalSpy vSpy(vbar, &QScrollBar::valueChanged);
  QSignalSpy hSpy(hbar, &QScrollBar::valueChanged);

  // Direct VTextEdit::ensureCursorVisible(), base QTextEdit::ensureCursorVisible(),
  // and QTextEdit::setTextCursor() must all be no-ops for scrolling while focus
  // is inside the viewport preview widget.
  edit->ensureCursorVisible();
  static_cast<QTextEdit *>(edit)->ensureCursorVisible();
  QTextCursor topCursor(editor.document());
  topCursor.setPosition(0);
  edit->setTextCursor(topCursor);
  QCoreApplication::processEvents();
  QCOMPARE(vbar->value(), scrolled);
  QCOMPARE(vSpy.count(), 0);
  QCOMPARE(hSpy.count(), 0);

  // Returning focus to the editor restores normal ensureCursorVisible() and
  // horizontal Home scrolling (including rect.x() == -1 at start of line).
  edit->setFocus();
  QTRY_VERIFY(edit->hasFocus());
  QVERIFY(!edit->isViewportWidgetFocused());
  edit->ensureCursorVisible();
  QVERIFY(vbar->value() < scrolled);
  QVERIFY(edit->viewport()->rect().intersects(edit->cursorRect()));

  // Long unwrapped line horizontal scrolling: End then Home in LTR and RTL.
  edit->setLineWrapMode(QTextEdit::NoWrap);
  QCoreApplication::processEvents();
  for (Qt::LayoutDirection dir : {Qt::LeftToRight, Qt::RightToLeft}) {
    edit->setLayoutDirection(dir);
    QCoreApplication::processEvents();
    QTextCursor c(editor.document()->firstBlock());
    c.movePosition(QTextCursor::EndOfBlock);
    edit->setTextCursor(c);
    QCoreApplication::processEvents();
    const int atEnd = hbar->value();
    QVERIFY(hbar->maximum() > 0);
    c.movePosition(QTextCursor::StartOfBlock);
    edit->setTextCursor(c);
    QCoreApplication::processEvents();
    if (dir == Qt::LeftToRight) {
      QCOMPARE(hbar->value(), 0);
      QVERIFY(atEnd > 0);
    } else {
      QCOMPARE(hbar->value(), hbar->maximum());
      QVERIFY(atEnd < hbar->maximum());
    }
  }

  // Keyboard focus escape out of a tall table with NeverCenter must reveal the
  // destination caret in the editor viewport.
  edit->setLayoutDirection(Qt::LeftToRight);
  edit->setLineWrapMode(QTextEdit::WidgetWidth);
  edit->setCenterCursor(CenterCursor::NeverCenter);
  vbar->setValue(scrolled);
  QCoreApplication::processEvents();
  sheet->setFocus();
  QTRY_VERIFY(sheet->hasFocus());
  putCaretIn(sheet, 0, 0);
  QTest::keyClick(sheet, Qt::Key_Up);
  QTRY_VERIFY(edit->hasFocus());
  QVERIFY(edit->viewport()->rect().intersects(edit->cursorRect()));
}

void TestInteractivePreview::testTableHeaderThemeInheritanceOverrideAndLiveSwitch() {
  const auto makeMdConfig = [](const QString &p_json) {
    auto textCfg = QSharedPointer<TextEditorConfig>::create();
    textCfg->m_theme = Theme::createThemeFromContent(p_json);
    auto mdCfg = QSharedPointer<MarkdownEditorConfig>::create(textCfg);
    mdCfg->m_inplacePreviewSources |= MarkdownEditorConfig::Table;
    return mdCfg;
  };

  // 1. Inherit TableHeader from editor-styles.
  auto config = makeMdConfig(QStringLiteral(R"({
    "metadata": {"type": "vtextedit"},
    "editor-styles": {
      "TableHeader": {"background-color": "#e8f0fe", "text-color": "#1a3b5d", "bold": true}
    }
  })"));
  VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());
  editor.resize(640, 480);
  editor.show();
  setTextAndSettle(editor, QStringLiteral("| H1 | H2 |\n| --- | --- |\n| a | b |\n"));
  auto *sheet = editor.getTextEdit()->viewport()->findChild<QTextEdit *>();
  QVERIFY(sheet);
  auto *table = sheetTable(sheet);
  QVERIFY(table);
  QCOMPARE(table->cellAt(0, 0).format().background().color(), QColor("#e8f0fe"));
  QCOMPARE(table->cellAt(1, 0).format().background().style(), Qt::NoBrush);
  QCOMPARE(table->cellAt(0, 0)
               .firstCursorPosition()
               .block()
               .begin()
               .fragment()
               .charFormat()
               .foreground()
               .color(),
           QColor("#1a3b5d"));

  // 2. Override TableHeader in markdown-editor-styles and live-switch theme on the existing
  // preview.
  auto overrideCfg = makeMdConfig(QStringLiteral(R"({
    "metadata": {"type": "vtextedit"},
    "editor-styles": {
      "TableHeader": {"background-color": "#e8f0fe"}
    },
    "markdown-editor-styles": {
      "TableHeader": {"background-color": "#ddeedd", "text-color": "#224422", "bold": false}
    }
  })"));
  editor.setConfig(overrideCfg);
  settle(editor);
  QTRY_COMPARE(table->cellAt(0, 0).format().background().color(), QColor("#ddeedd"));
  QCOMPARE(table->cellAt(1, 0).format().background().style(), Qt::NoBrush);
  const auto updatedFrag = table->cellAt(0, 0).firstCursorPosition().block().begin().fragment();
  QCOMPARE(updatedFrag.charFormat().foreground().color(), QColor("#224422"));
  QCOMPARE(updatedFrag.charFormat().fontWeight(), int(QFont::Normal));

  // 3. A newly realized table also receives the updated style from the factory.
  setTextAndSettle(editor, QStringLiteral("| H1 | H2 |\n| --- | --- |\n| a | b |\n\n"
                                          "| N1 | N2 |\n| --- | --- |\n| c | d |\n"));
  const auto sheets = editor.getTextEdit()->viewport()->findChildren<QTextEdit *>();
  QCOMPARE(sheets.size(), 2);
  for (auto *s : sheets) {
    auto *t = sheetTable(s);
    QVERIFY(t);
    QCOMPARE(t->cellAt(0, 0).format().background().color(), QColor("#ddeedd"));
    QCOMPARE(t->cellAt(1, 0).format().background().style(), Qt::NoBrush);
  }
}

void TestInteractivePreview::testSelectedTextHighlightBidirectionalWithTables() {
  const auto makeMdConfig = [](const QString &p_selectedBg) {
    auto textCfg = QSharedPointer<TextEditorConfig>::create();
    const QString json = QStringLiteral(R"({
      "metadata": {"type": "vtextedit"},
      "editor-styles": {
        "SelectedText": {"background-color": "%1", "text-color": "#111111"}
      }
    })")
                             .arg(p_selectedBg);
    textCfg->m_theme = Theme::createThemeFromContent(json);
    auto mdCfg = QSharedPointer<MarkdownEditorConfig>::create(textCfg);
    mdCfg->m_inplacePreviewSources |= MarkdownEditorConfig::Table;
    return mdCfg;
  };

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

  const QColor bg1("#ffee00");
  const QColor bg2("#00ccff");

  VMarkdownEditor editor(makeMdConfig(bg1.name()), QSharedPointer<TextEditorParameters>::create());
  editor.resize(700, 600);
  editor.show();
  QVERIFY(QTest::qWaitForWindowActive(&editor));

  const QString docText = QStringLiteral("Intro alpha and beta.\n\n"
                                         "| H1 | H2 |\n"
                                         "| --- | --- |\n"
                                         "| alpha | beta |\n"
                                         "| beta | other |\n\n"
                                         "| K1 | K2 |\n"
                                         "| --- | --- |\n"
                                         "| alpha | beta |\n");
  setTextAndSettle(editor, docText);

  auto sheets = editor.getTextEdit()->viewport()->findChildren<QTextEdit *>();
  QCOMPARE(sheets.size(), 2);
  QTextEdit *sheet1 = sheets.at(0);
  QTextEdit *sheet2 = sheets.at(1);
  if (sheet1->y() > sheet2->y()) {
    std::swap(sheet1, sheet2);
  }

  // 1. Main editor -> both table previews.
  editor.getTextEdit()->setFocus();
  {
    QTextCursor cur = editor.getTextEdit()->textCursor();
    const int pos = docText.indexOf(QStringLiteral("alpha"));
    cur.setPosition(pos);
    cur.setPosition(pos + 5, QTextCursor::KeepAnchor);
    editor.getTextEdit()->setTextCursor(cur);
  }
  QTRY_COMPARE_WITH_TIMEOUT(countHighlightedMatches(sheet1, QStringLiteral("alpha"), bg1), 1, 1500);
  QTRY_COMPARE_WITH_TIMEOUT(countHighlightedMatches(sheet2, QStringLiteral("alpha"), bg1), 1, 1500);

  // 2. Live theme SelectedText format switch propagates to existing table previews.
  editor.setConfig(makeMdConfig(bg2.name()));
  settle(editor);
  QTRY_COMPARE_WITH_TIMEOUT(countHighlightedMatches(sheet1, QStringLiteral("alpha"), bg2), 1, 1500);
  QTRY_COMPARE_WITH_TIMEOUT(countHighlightedMatches(sheet2, QStringLiteral("alpha"), bg2), 1, 1500);

  // 3. Focused table preview -> same table, sibling table, and main editor.
  // First park main editor's selection inside table 1's source range to verify stale-selection
  // suppression when table 1 clears its own selection.
  {
    QTextCursor cur = editor.getTextEdit()->textCursor();
    const int pos = docText.indexOf(QStringLiteral("alpha"), 25);
    cur.setPosition(pos);
    cur.setPosition(pos + 5, QTextCursor::KeepAnchor);
    editor.getTextEdit()->setTextCursor(cur);
  }
  sheet1->setFocus();
  QTRY_VERIFY(sheet1->hasFocus());
  {
    auto *table1 = sheetTable(sheet1);
    QVERIFY(table1);
    QTextCursor c = table1->cellAt(1, 1).firstCursorPosition();
    c.setPosition(c.position() + 4, QTextCursor::KeepAnchor);
    QCOMPARE(c.selectedText(), QStringLiteral("beta"));
    sheet1->setTextCursor(c);
  }
  QTRY_COMPARE_WITH_TIMEOUT(countHighlightedMatches(sheet1, QStringLiteral("beta"), bg2), 2, 1500);
  QTRY_COMPARE_WITH_TIMEOUT(countHighlightedMatches(sheet2, QStringLiteral("beta"), bg2), 1, 1500);
  // Main editor has 4 occurrences of "beta" (prose + 2 in table 1 source + 1 in table 2 source).
  QTRY_COMPARE_WITH_TIMEOUT(
      countHighlightedMatches(editor.getTextEdit(), QStringLiteral("beta"), bg2), 4, 1500);

  // 4. Main-document mutation while external term is unchanged rescans main editor matches.
  {
    QTextCursor ins(editor.document());
    ins.setPosition(0);
    ins.insertText(QStringLiteral("beta "));
  }
  QTRY_COMPARE_WITH_TIMEOUT(
      countHighlightedMatches(editor.getTextEdit(), QStringLiteral("beta"), bg2), 5, 1500);

  // 5. Clearing selection in focused table clears highlights without reviving main editor's
  // stale selection ("alpha").
  {
    QTextCursor c = sheet1->textCursor();
    c.clearSelection();
    sheet1->setTextCursor(c);
  }
  QTRY_COMPARE_WITH_TIMEOUT(
      countHighlightedMatches(editor.getTextEdit(), QStringLiteral("beta"), bg2), 0, 1500);
  QCOMPARE(countHighlightedMatches(editor.getTextEdit(), QStringLiteral("alpha"), bg2), 0);
  QCOMPARE(countHighlightedMatches(sheet1, QStringLiteral("beta"), bg2), 0);
  QCOMPARE(countHighlightedMatches(sheet2, QStringLiteral("beta"), bg2), 0);

  // 6. Multi-cell rectangle selection in table produces no text highlight.
  {
    auto *table1 = sheetTable(sheet1);
    QVERIFY(table1);
    QTextCursor rect = table1->cellAt(1, 0).firstCursorPosition();
    rect.setPosition(table1->cellAt(2, 1).lastPosition(), QTextCursor::KeepAnchor);
    QVERIFY(rect.hasComplexSelection());
    sheet1->setTextCursor(rect);
  }
  QTest::qWait(450);
  QCOMPARE(countHighlightedMatches(editor.getTextEdit(), QStringLiteral("alpha"), bg2), 0);
  QCOMPARE(countHighlightedMatches(sheet1, QStringLiteral("alpha"), bg2), 0);

  // 7. Focus leaving to an unrelated window and then returning to the main editor clears
  // the external highlight and the sheet selection.
  {
    auto *table1 = sheetTable(sheet1);
    QTextCursor c = table1->cellAt(1, 1).firstCursorPosition();
    c.setPosition(c.position() + 4, QTextCursor::KeepAnchor);
    sheet1->setTextCursor(c);
  }
  QTRY_COMPARE_WITH_TIMEOUT(
      countHighlightedMatches(editor.getTextEdit(), QStringLiteral("beta"), bg2), 5, 1500);

  QTextEdit unrelated;
  unrelated.resize(200, 100);
  unrelated.show();
  unrelated.setFocus();
  QTRY_VERIFY(unrelated.hasFocus());
  // External highlight persists while focus is in another window.
  QCOMPARE(countHighlightedMatches(editor.getTextEdit(), QStringLiteral("beta"), bg2), 5);

  // Returning focus directly to the main editor clears sheet selection and external highlight.
  editor.activateWindow();
  editor.getTextEdit()->setFocus();
  QTRY_VERIFY(editor.getTextEdit()->hasFocus());
  QVERIFY(!sheet1->textCursor().hasSelection());
  QTRY_COMPARE_WITH_TIMEOUT(
      countHighlightedMatches(editor.getTextEdit(), QStringLiteral("beta"), bg2), 0, 1500);
  QCOMPARE(countHighlightedMatches(sheet1, QStringLiteral("beta"), bg2), 0);

  // 8. Focus leaving to an unrelated window and then removing the owning table clears external
  // highlight.
  sheet1->setFocus();
  QTRY_VERIFY(sheet1->hasFocus());
  {
    auto *table1 = sheetTable(sheet1);
    QTextCursor c = table1->cellAt(1, 1).firstCursorPosition();
    c.setPosition(c.position() + 4, QTextCursor::KeepAnchor);
    sheet1->setTextCursor(c);
  }
  QTRY_COMPARE_WITH_TIMEOUT(
      countHighlightedMatches(editor.getTextEdit(), QStringLiteral("beta"), bg2), 5, 1500);
  unrelated.activateWindow();
  unrelated.setFocus();
  QTRY_VERIFY(unrelated.hasFocus());
  setTextAndSettle(editor, QStringLiteral("Just beta prose now.\n"));
  // Wait past the 300ms rescan + 200ms apply timers so any stale external owner would have
  // re-highlighted "beta" in the replaced document.
  QTest::qWait(650);
  QCOMPARE(countHighlightedMatches(editor.getTextEdit(), QStringLiteral("beta"), bg2), 0);
  // Confirm external ownership is cleared: selecting "prose" in the main editor works even while
  // focus remains in the unrelated window.
  {
    QTextCursor cur = editor.getTextEdit()->textCursor();
    const int pos = editor.getText().indexOf(QStringLiteral("prose"));
    cur.setPosition(pos);
    cur.setPosition(pos + 5, QTextCursor::KeepAnchor);
    editor.getTextEdit()->setTextCursor(cur);
  }
  QTRY_COMPARE_WITH_TIMEOUT(
      countHighlightedMatches(editor.getTextEdit(), QStringLiteral("prose"), bg2), 1, 1500);
}

namespace {
class CustomHighlightPreviewWidget : public PreviewWidget, public PreviewSelectionHighlightHandler {
  Q_OBJECT
  Q_INTERFACES(vte::PreviewSelectionHighlightHandler)
public:
  CustomHighlightPreviewWidget(PreviewWidgetContext *p_context, QWidget *p_parent)
      : PreviewWidget(p_context, p_parent) {
    setFocusPolicy(Qt::StrongFocus);
  }

  QSize sizeHint() const Q_DECL_OVERRIDE { return QSize(160, 40); }

  QVector<PreviewElementType> supportedTypes() const Q_DECL_OVERRIDE {
    return {PreviewElementType::Table};
  }

  bool setPreview(const QSharedPointer<const Preview> &) Q_DECL_OVERRIDE { return true; }

  void setHighlightedSelectedText(const QString &p_text,
                                  const QTextCharFormat &p_format) Q_DECL_OVERRIDE {
    m_lastHighlightedText = p_text;
    m_lastHighlightedBg = p_format.background().color();
    ++m_highlightCalls;
    if (m_onHighlightCallback) {
      auto cb = std::move(m_onHighlightCallback);
      m_onHighlightCallback = nullptr;
      cb(p_text);
    }
    if (!m_reentrantNextText.isEmpty() && p_text == m_reentrantTriggerText) {
      const QString next = m_reentrantNextText;
      m_reentrantNextText.clear();
      triggerSelection(next);
    }
    if (m_selfDestructOnText == p_text && !m_selfDestructOnText.isEmpty()) {
      delete this;
    }
  }

  QString selectedTextForHighlight() const Q_DECL_OVERRIDE { return m_selectedText; }

  void triggerSelection(const QString &p_text) {
    m_selectedText = p_text;
    if (auto *ctx = previewContext()) {
      ctx->notifySelectedTextChanged();
    }
  }

  QString m_selectedText;
  QString m_lastHighlightedText;
  QColor m_lastHighlightedBg;
  int m_highlightCalls = 0;
  QString m_selfDestructOnText;
  QString m_reentrantTriggerText;
  QString m_reentrantNextText;
  std::function<void(const QString &)> m_onHighlightCallback;
};

class CustomHighlightPreviewFactory : public PreviewWidgetFactory {
  Q_OBJECT
public:
  explicit CustomHighlightPreviewFactory(QObject *p_parent = nullptr)
      : PreviewWidgetFactory(p_parent) {}

  QVector<PreviewElementType> supportedTypes() const Q_DECL_OVERRIDE {
    return {PreviewElementType::Table};
  }

  PreviewWidget *createWidget(PreviewWidgetContext *p_context,
                              const QSharedPointer<const Preview> &,
                              QWidget *p_parent) Q_DECL_OVERRIDE {
    auto *w = new CustomHighlightPreviewWidget(p_context, p_parent);
    w->m_selfDestructOnText = m_initialSelfDestructOnText;
    if (m_initialHighlightCallback) {
      w->m_onHighlightCallback = m_initialHighlightCallback;
    }
    m_widgets.append(w);
    return w;
  }

  QString m_initialSelfDestructOnText;
  std::function<void(const QString &)> m_initialHighlightCallback;
  QVector<QPointer<CustomHighlightPreviewWidget>> m_widgets;
};

class LazySelfDestructHighlightFactory : public CustomHighlightPreviewFactory,
                                         public PreviewSizeEstimator {
  Q_OBJECT
  Q_INTERFACES(vte::PreviewSizeEstimator)
public:
  explicit LazySelfDestructHighlightFactory(QObject *p_parent = nullptr)
      : CustomHighlightPreviewFactory(p_parent) {}

  QSizeF estimatedSize(const QSharedPointer<const Preview> &, qreal,
                       const QFont &) const Q_DECL_OVERRIDE {
    return QSizeF(160.0, 40.0);
  }
};
} // namespace

void TestInteractivePreview::testSelectedTextHighlightViSingleCharAndCustomCompanion() {
  // Part A: Vi single-character visual selection (represented solely by VTextEdit's overridden
  // selection) must be cleared when focus returns to the editor and must not republish on refocus.
  {
    auto textCfg = QSharedPointer<TextEditorConfig>::create();
    textCfg->m_inputMode = InputMode::ViMode;
    textCfg->m_theme = Theme::createThemeFromContent(QStringLiteral(R"({
      "metadata": {"type": "vtextedit"},
      "editor-styles": {
        "SelectedText": {"background-color": "#ffee00", "text-color": "#111111"}
      }
    })"));
    auto mdCfg = QSharedPointer<MarkdownEditorConfig>::create(textCfg);
    mdCfg->m_inplacePreviewSources |= MarkdownEditorConfig::Table;

    VMarkdownEditor editor(mdCfg, QSharedPointer<TextEditorParameters>::create());
    editor.resize(640, 480);
    editor.show();
    QVERIFY(QTest::qWaitForWindowActive(&editor));
    setTextAndSettle(editor, QStringLiteral("z prose\n\n| H |\n| --- |\n| z |\n"));

    auto *sheet = editor.getTextEdit()->viewport()->findChild<QTextEdit *>();
    QVERIFY(sheet);
    sheet->setFocus();
    QTRY_VERIFY(sheet->hasFocus());
    auto *table = sheetTable(sheet);
    QVERIFY(table);
    sheet->setTextCursor(table->cellAt(1, 0).firstCursorPosition());
    const auto hasHighlight = [&](const QString &p_text) {
      const auto sels = editor.getTextEdit()->extraSelections();
      for (const auto &sel : sels) {
        if (sel.format.background().color() == QColor("#ffee00") &&
            (p_text.isEmpty() || sel.cursor.selectedText() == p_text)) {
          return true;
        }
      }
      return false;
    };
    // Enter Vi visual mode on the single character 'z'.
    QTest::keyClick(sheet, Qt::Key_V);
    QTRY_VERIFY_WITH_TIMEOUT(hasHighlight(QStringLiteral("z")), 1500);

    // Return focus to main editor: must clear Vi's overridden selection too.
    editor.getTextEdit()->setFocus();
    QTRY_VERIFY(editor.getTextEdit()->hasFocus());
    QTRY_VERIFY_WITH_TIMEOUT(!hasHighlight(QString()), 1500);

    // Refocus the sheet without making a new selection: stale 'z' must NOT republish.
    sheet->setFocus();
    QTRY_VERIFY(sheet->hasFocus());
    QTest::qWait(450);
    QVERIFY(!hasHighlight(QString()));
  }

  // Part B: Custom PreviewSelectionHighlightHandler companion: zero-match propagation & clearing,
  // inactive sibling notification ignored, and self-destruction during callback is safe.
  {
    auto textCfg = QSharedPointer<TextEditorConfig>::create();
    textCfg->m_theme = Theme::createThemeFromContent(QStringLiteral(R"({
      "metadata": {"type": "vtextedit"},
      "editor-styles": {
        "SelectedText": {"background-color": "#aaffaa", "text-color": "#111111"}
      }
    })"));
    auto mdCfg = QSharedPointer<MarkdownEditorConfig>::create(textCfg);
    mdCfg->m_inplacePreviewSources |= MarkdownEditorConfig::Table;

    VMarkdownEditor editor(mdCfg, QSharedPointer<TextEditorParameters>::create());
    auto *factory = new CustomHighlightPreviewFactory();
    QVERIFY(editor.registerPreviewWidgetFactory(factory, 10));
    editor.resize(640, 480);
    editor.show();
    QVERIFY(QTest::qWaitForWindowActive(&editor));
    setTextAndSettle(editor, QStringLiteral("| A |\n| --- |\n| 1 |\n\n| B |\n| --- |\n| 2 |\n"));

    QCOMPARE(factory->m_widgets.size(), 2);
    QPointer<CustomHighlightPreviewWidget> w1 = factory->m_widgets.at(0);
    QPointer<CustomHighlightPreviewWidget> w2 = factory->m_widgets.at(1);
    QVERIFY(w1 && w2);

    w1->setFocus();
    QTRY_VERIFY(w1->hasFocus());

    // Inactive sibling notification must be ignored.
    w2->triggerSelection(QStringLiteral("ignoredTerm"));
    QCOMPARE(w1->m_lastHighlightedText, QString());

    // Zero-match term in main editor still propagates to sibling and clears properly.
    w1->triggerSelection(QStringLiteral("onlyInCustomPreview"));
    QCOMPARE(w1->m_lastHighlightedText, QStringLiteral("onlyInCustomPreview"));
    QCOMPARE(w2->m_lastHighlightedText, QStringLiteral("onlyInCustomPreview"));
    QCOMPARE(w2->m_lastHighlightedBg, QColor("#aaffaa"));

    w1->triggerSelection(QString());
    QCOMPARE(w1->m_lastHighlightedText, QString());
    QCOMPARE(w2->m_lastHighlightedText, QString());

    // Reentrant selection update during a broadcast must not leave siblings with the stale term.
    // Exercise both w1 and w2 as the focused initiator so the test is independent of QHash order.
    w1->m_reentrantTriggerText = QStringLiteral("stale1");
    w1->m_reentrantNextText = QStringLiteral("fresh1");
    w1->triggerSelection(QStringLiteral("stale1"));
    QCOMPARE(w1->m_lastHighlightedText, QStringLiteral("fresh1"));
    QCOMPARE(w2->m_lastHighlightedText, QStringLiteral("fresh1"));

    w2->setFocus();
    QTRY_VERIFY(w2->hasFocus());
    w2->m_reentrantTriggerText = QStringLiteral("stale2");
    w2->m_reentrantNextText = QStringLiteral("fresh2");
    w2->triggerSelection(QStringLiteral("stale2"));
    QCOMPARE(w1->m_lastHighlightedText, QStringLiteral("fresh2"));
    QCOMPARE(w2->m_lastHighlightedText, QStringLiteral("fresh2"));

    // Reentrant selection change during a newly realized widget's initial highlight callback must
    // converge the newly realized widget to the latest term too.
    factory->m_initialHighlightCallback = [w2](const QString &p_text) {
      if (p_text == QStringLiteral("fresh2") && w2) {
        w2->triggerSelection(QStringLiteral("afterInit"));
      }
    };
    {
      QTextCursor cur(editor.document());
      cur.movePosition(QTextCursor::End);
      cur.insertText(QStringLiteral("\n| C |\n| --- |\n| 3 |\n"));
    }
    settle(editor);
    factory->m_initialHighlightCallback = nullptr;
    QVERIFY(factory->m_widgets.size() >= 3);
    QPointer<CustomHighlightPreviewWidget> w3 = factory->m_widgets.last();
    QVERIFY(w3);
    QCOMPARE(w3->m_lastHighlightedText, QStringLiteral("afterInit"));
    QCOMPARE(w2->m_lastHighlightedText, QStringLiteral("afterInit"));

    w1->setFocus();
    QTRY_VERIFY(w1->hasFocus());
    // Self-destruction inside setHighlightedSelectedText() must not crash the host.
    w2->m_selfDestructOnText = QStringLiteral("boom");
    w1->triggerSelection(QStringLiteral("boom"));
    QVERIFY(w2.isNull());
    QVERIFY(!w1.isNull());
    QCOMPARE(w1->m_lastHighlightedText, QStringLiteral("boom"));
  }

  // Part C: Self-destruction during initial highlight application on both eager and lazy
  // realization paths must not crash or leave broken realization state.
  for (const bool lazy : {false, true}) {
    auto textCfg = QSharedPointer<TextEditorConfig>::create();
    textCfg->m_theme = Theme::createThemeFromContent(QStringLiteral(R"({
      "metadata": {"type": "vtextedit"},
      "editor-styles": {
        "SelectedText": {"background-color": "#aaffaa", "text-color": "#111111"}
      }
    })"));
    auto mdCfg = QSharedPointer<MarkdownEditorConfig>::create(textCfg);
    mdCfg->m_inplacePreviewSources |= MarkdownEditorConfig::Table;

    VMarkdownEditor editor(mdCfg, QSharedPointer<TextEditorParameters>::create());
    auto *factory =
        lazy ? static_cast<CustomHighlightPreviewFactory *>(new LazySelfDestructHighlightFactory())
             : new CustomHighlightPreviewFactory();
    factory->m_initialSelfDestructOnText = QStringLiteral("seed");
    QVERIFY(editor.registerPreviewWidgetFactory(factory, 10));
    editor.resize(640, 480);
    editor.show();
    QVERIFY(QTest::qWaitForWindowActive(&editor));

    setTextAndSettle(editor, QStringLiteral("seed prose\n"));
    {
      QTextCursor cur = editor.getTextEdit()->textCursor();
      cur.setPosition(0);
      cur.setPosition(4, QTextCursor::KeepAnchor);
      editor.getTextEdit()->setTextCursor(cur);
    }
    QTRY_VERIFY_WITH_TIMEOUT(
        [&]() {
          const auto sels = editor.getTextEdit()->extraSelections();
          for (const auto &sel : sels) {
            if (sel.format.background().color() == QColor("#aaffaa") &&
                sel.cursor.selectedText() == QStringLiteral("seed")) {
              return true;
            }
          }
          return false;
        }(),
        1500);

    // Append a table while "seed" is actively highlighted; the companion deletes itself inside
    // setHighlightedSelectedText() during realization.
    {
      QTextCursor cur(editor.document());
      cur.movePosition(QTextCursor::End);
      cur.insertText(QStringLiteral("\n| A |\n| --- |\n| 1 |\n"));
    }
    settle(editor);
    QVERIFY(!factory->m_widgets.isEmpty());
    QVERIFY(factory->m_widgets.last().isNull());
  }
}

void TestInteractivePreview::testTableImageContextMenuAndReplace() {
  auto config = makeConfig();
  VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());
  editor.resize(700, 420);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));

  const QString docText =
      QStringLiteral("| Col1 | Col2 |\n"
                     "| --- | --- |\n"
                     "| before ![Alt](pic.png) after | <img src=\"html.png\" width=\"40\"> |\n"
                     "| ![Ref][r1] | ![empty]() |\n"
                     "\n"
                     "[r1]:\n"
                     "  ref.png\n"
                     "  \"Ref Title\"\n");
  setTextAndSettle(editor, docText);

  auto *widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto *sheet = sheetView(widget);
  QVERIFY(sheet);

  int signalCount = 0;
  TableImageContext lastCtx;
  QStringList lastMenuOrder;
  connect(&editor, &VMarkdownEditor::tableImageContextMenuRequested, &editor,
          [&](QMenu *p_menu, QAction *p_before, const TableImageContext &p_ctx) {
            ++signalCount;
            lastCtx = p_ctx;
            auto *act = new QAction(QStringLiteral("CustomViewImage"), p_menu);
            act->setObjectName(QStringLiteral("CustomViewImage"));
            p_menu->insertAction(p_before, act);
            p_menu->insertSeparator(p_before);
          });

  auto openMenuAtCellOffset = [&](int p_row, int p_col, int p_offset,
                                  QStringList *p_orderOut = nullptr) {
    putCaretIn(sheet, p_row, p_col);
    QTextCursor cur = sheet->textCursor();
    cur.movePosition(QTextCursor::StartOfBlock);
    cur.setPosition(cur.position() + p_offset);
    const QPoint pos = sheet->cursorRect(cur).center();
    bool sawMenu = false;
    QTimer driver;
    connect(&driver, &QTimer::timeout, &editor, [&]() {
      auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
      if (!menu) {
        return;
      }
      driver.stop();
      sawMenu = true;
      if (p_orderOut) {
        p_orderOut->clear();
        for (QAction *a : menu->actions()) {
          if (!a->isSeparator()) {
            p_orderOut->append(a->menu() ? a->menu()->objectName() : a->objectName());
          }
        }
      }
      menu->close();
    });
    driver.start(10);
    QContextMenuEvent ev(QContextMenuEvent::Mouse, pos, sheet->viewport()->mapToGlobal(pos));
    QCoreApplication::sendEvent(sheet->viewport(), &ev);
    QVERIFY(sawMenu);
  };

  // 1. Clicking on Markdown image in (1, 0) emits context and inserts before Table menu.
  openMenuAtCellOffset(1, 0, 10, &lastMenuOrder);
  QCOMPARE(signalCount, 1);
  QCOMPARE(lastCtx.m_link.m_destination, QStringLiteral("pic.png"));
  QCOMPARE(lastCtx.m_link.m_alt, QStringLiteral("Alt"));
  QCOMPARE(lastCtx.m_link.m_syntax, md::ImageLinkInfo::Syntax::Markdown);
  QVERIFY(lastCtx.m_allowMarkdownSyntax);
  QVERIFY(!lastCtx.m_readOnly);
  QVERIFY(lastCtx.m_editToken != 0);
  const int customIdx = lastMenuOrder.indexOf(QStringLiteral("CustomViewImage"));
  const int tableIdx = lastMenuOrder.indexOf(QStringLiteral("TablePreviewTableMenu"));
  QVERIFY(customIdx >= 0);
  QVERIFY(tableIdx > customIdx);

  // 2. Clicking on surrounding non-image text ("before") does NOT emit.
  openMenuAtCellOffset(1, 0, 2);
  QCOMPARE(signalCount, 1);

  // 3. Clicking on HTML <img> in (1, 1) emits Html syntax with declared width.
  openMenuAtCellOffset(1, 1, 5);
  QCOMPARE(signalCount, 2);
  QCOMPARE(lastCtx.m_link.m_destination, QStringLiteral("html.png"));
  QCOMPARE(lastCtx.m_link.m_syntax, md::ImageLinkInfo::Syntax::Html);
  QCOMPARE(lastCtx.m_link.m_width, 40);

  // 4. Reference-style image in (2, 0) resolves multiline outer definition (dest + title),
  // including when right-clicking at the trailing edge of the cell.
  openMenuAtCellOffset(2, 0, QStringLiteral("![Ref][r1]").size());
  QCOMPARE(signalCount, 3);
  QCOMPARE(lastCtx.m_link.m_destination, QStringLiteral("ref.png"));
  QCOMPARE(lastCtx.m_link.m_title, QStringLiteral("Ref Title"));

  // 5. Image with empty destination in (2, 1) does NOT emit.
  openMenuAtCellOffset(2, 1, 3);
  QCOMPARE(signalCount, 3);

  // 6. Active selection suppresses image context menu.
  {
    putCaretIn(sheet, 1, 0);
    QTextCursor sel = sheet->textCursor();
    sel.movePosition(QTextCursor::StartOfBlock);
    sel.setPosition(sel.position() + 7);
    sel.setPosition(sel.position() + 10, QTextCursor::KeepAnchor);
    sheet->setTextCursor(sel);
    const QPoint pos = sheet->cursorRect(sel).center();
    bool sawMenu = false;
    QTimer driver;
    connect(&driver, &QTimer::timeout, &editor, [&]() {
      auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
      if (!menu) {
        return;
      }
      driver.stop();
      sawMenu = true;
      menu->close();
    });
    driver.start(10);
    QContextMenuEvent ev(QContextMenuEvent::Mouse, pos, sheet->viewport()->mapToGlobal(pos));
    QCoreApplication::sendEvent(sheet->viewport(), &ev);
    QVERIFY(sawMenu);
    QCOMPARE(signalCount, 3);
  }

  // 7. replaceTableCellImage replaces image span, rejects multiline & reuse, writes back.
  openMenuAtCellOffset(1, 0, 10);
  QCOMPARE(signalCount, 4);
  const quint64 token = lastCtx.m_editToken;
  QVERIFY(token != 0);
  QVERIFY(!editor.replaceTableCellImage(token, QStringLiteral("line1\nline2")));
  // Failed call consumed the one-shot token.
  QVERIFY(
      !editor.replaceTableCellImage(token, QStringLiteral("<img src=\"pic.png\" width=\"99\"/>")));

  openMenuAtCellOffset(1, 0, 10);
  const quint64 validToken = lastCtx.m_editToken;
  QVERIFY(editor.replaceTableCellImage(
      validToken, QStringLiteral("<img src=\"pic.png\" alt=\"Alt\" width=\"100\"/>")));
  QVERIFY(!editor.replaceTableCellImage(validToken, QStringLiteral("![Alt](pic.png)")));
  flushSheet(sheet);
  QVERIFY(editor.document()->toPlainText().contains(
      QStringLiteral("before <img src=\"pic.png\" alt=\"Alt\" width=\"100\"/> after")));

  // 7b. beginTableImageReplacement replaces the matched image span cleanly (never splices into
  // URL).
  openMenuAtCellOffset(1, 0, 10);
  const quint64 replaceReqId = editor.beginTableImageReplacement(lastCtx.m_editToken);
  QVERIFY(replaceReqId != 0);
  QVERIFY(editor.completeImageInsertion(replaceReqId, QStringLiteral("![New](new.png)")));
  flushSheet(sheet);
  QVERIFY(
      editor.document()->toPlainText().contains(QStringLiteral("before ![New](new.png) after")));

  // 8. Read-only mode sets m_readOnly and omits edit token.
  editor.setReadOnly(true);
  openMenuAtCellOffset(1, 1, 5);
  QVERIFY(lastCtx.m_readOnly);
  QCOMPARE(lastCtx.m_editToken, quint64(0));
}

void TestInteractivePreview::testHtmlOnlyTableImageContextMenuPreservesHtmlSemantics() {
  auto config = makeConfig();
  VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());
  editor.resize(700, 420);
  editor.show();
  QVERIFY(QTest::qWaitForWindowExposed(&editor));

  const QString docText =
      QStringLiteral("<table>\n"
                     "<tr><td>![notimg](a.png) <img src=\"real.png\" width=\"50\"></td></tr>\n"
                     "</table>\n");
  setTextAndSettle(editor, docText);

  auto *widget = singlePreviewWidget(editor);
  QVERIFY(widget);
  auto *sheet = sheetView(widget);
  QVERIFY(sheet);

  int signalCount = 0;
  TableImageContext lastCtx;
  connect(&editor, &VMarkdownEditor::tableImageContextMenuRequested, &editor,
          [&](QMenu *, QAction *, const TableImageContext &p_ctx) {
            ++signalCount;
            lastCtx = p_ctx;
          });

  auto openMenuAtOffset = [&](int p_offset) {
    putCaretIn(sheet, 0, 0);
    QTextCursor cur = sheet->textCursor();
    cur.movePosition(QTextCursor::StartOfBlock);
    cur.setPosition(cur.position() + p_offset);
    const QPoint pos = sheet->cursorRect(cur).center();
    bool sawMenu = false;
    QTimer driver;
    connect(&driver, &QTimer::timeout, &editor, [&]() {
      auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
      if (!menu) {
        return;
      }
      driver.stop();
      sawMenu = true;
      menu->close();
    });
    driver.start(10);
    QContextMenuEvent ev(QContextMenuEvent::Mouse, pos, sheet->viewport()->mapToGlobal(pos));
    QCoreApplication::sendEvent(sheet->viewport(), &ev);
    QVERIFY(sawMenu);
  };

  // Literal Markdown syntax in an HTML-only table cell is NOT recognized as an image.
  openMenuAtOffset(4);
  QCOMPARE(signalCount, 0);

  // Real <img> tag IS recognized with m_allowMarkdownSyntax == false.
  openMenuAtOffset(QStringLiteral("![notimg](a.png) ").size() + 5);
  QCOMPARE(signalCount, 1);
  QCOMPARE(lastCtx.m_link.m_destination, QStringLiteral("real.png"));
  QCOMPARE(lastCtx.m_link.m_syntax, md::ImageLinkInfo::Syntax::Html);
  QCOMPARE(lastCtx.m_link.m_width, 50);
  QVERIFY(!lastCtx.m_allowMarkdownSyntax);

  // beginTableImageReplacement in an HTML-only table rejects Markdown syntax and accepts <img>.
  const quint64 htmlReq1 = editor.beginTableImageReplacement(lastCtx.m_editToken);
  QVERIFY(htmlReq1 != 0);
  QVERIFY(!editor.completeImageInsertion(htmlReq1, QStringLiteral("![New](new.png)")));
  openMenuAtOffset(QStringLiteral("![notimg](a.png) ").size() + 5);
  const quint64 htmlReq2 = editor.beginTableImageReplacement(lastCtx.m_editToken);
  QVERIFY(htmlReq2 != 0);
  QVERIFY(editor.completeImageInsertion(htmlReq2, QStringLiteral("<img src=\"new.png\" />")));
  flushSheet(sheet);
  QVERIFY(editor.document()->toPlainText().contains(
      QStringLiteral("<td>![notimg](a.png) <img src=\"new.png\" /></td>")));
}

void TestInteractivePreview::testTableRenderedImageHitTestAndReferenceContainerBoundaries() {
  // 1. Right-clicking the right-hand half of a wide rendered inline preview image
  //    (beyond its source text width, above trailing text) still targets the image.
  {
    auto config = makeConfig();
    VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());
    editor.resize(700, 420);
    editor.show();
    QVERIFY(QTest::qWaitForWindowExposed(&editor));

    auto *manager = editor.getPreviewMgr();
    manager->seedImageData(QStringLiteral("wide.png"),
                           previewImageBytes(QSize(220, 48), qRgb(20, 120, 220)));
    const QString source =
        QStringLiteral("| Col1 | Col2 |\n"
                       "| --- | --- |\n"
                       "| ![x](wide.png) trailing text that extends right | tail |\n");
    setTextAndSettle(editor, source);

    auto *widget = singlePreviewWidget(editor);
    QVERIFY(widget);
    auto *sheet = sheetView(widget);
    QVERIFY(sheet);
    QTRY_COMPARE(sheetInlineObjectCount(sheet), 1);

    int signalCount = 0;
    TableImageContext lastCtx;
    connect(&editor, &VMarkdownEditor::tableImageContextMenuRequested, &editor,
            [&](QMenu *, QAction *, const TableImageContext &p_ctx) {
              ++signalCount;
              lastCtx = p_ctx;
            });

    // Locate the painted inline preview rect in cell (1, 0) and click its right-hand side
    // (above "trailing text", well past the end of "![x](wide.png)").
    putCaretIn(sheet, 1, 0);
    QTextCursor cur = sheet->textCursor();
    cur.movePosition(QTextCursor::StartOfBlock);
    const QRect startRect = sheet->cursorRect(cur);
    cur.setPosition(cur.position() + QStringLiteral("![x](wide.png)").size());
    const QRect endSourceRect = sheet->cursorRect(cur);
    // The inline preview is drawn directly above the text line, starting near startRect.left()
    // with width ~220px. Pick a point well to the right of endSourceRect.right() and inside the
    // preview image band above startRect.top().
    const QPoint clickOnWidePreview(endSourceRect.right() + 40, startRect.top() - 16);
    QVERIFY(clickOnWidePreview.y() >= 0);

    bool sawMenu = false;
    QTimer driver;
    connect(&driver, &QTimer::timeout, &editor, [&]() {
      auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
      if (!menu) {
        return;
      }
      driver.stop();
      sawMenu = true;
      menu->close();
    });
    driver.start(10);
    QContextMenuEvent ev(QContextMenuEvent::Mouse, clickOnWidePreview,
                         sheet->viewport()->mapToGlobal(clickOnWidePreview));
    QCoreApplication::sendEvent(sheet->viewport(), &ev);
    QVERIFY(sawMenu);
    QCOMPARE(signalCount, 1);
    QCOMPARE(lastCtx.m_link.m_destination, QStringLiteral("wide.png"));
    QVERIFY(!lastCtx.m_previewImage.isNull());
  }

  // 2. Quoted fenced code block ending implicitly at end of blockquote must NOT suppress
  //    subsequent outer reference definitions, and prose between definitions must NOT merge.
  {
    auto config = makeConfig();
    VMarkdownEditor editor(config, QSharedPointer<TextEditorParameters>::create());
    editor.resize(700, 420);
    editor.show();
    QVERIFY(QTest::qWaitForWindowExposed(&editor));

    const QString source = QStringLiteral("---\n"
                                          "[logo]: frontmatter.png\n"
                                          "---\n"
                                          "\n"
                                          "| A | B | C | D |\n"
                                          "| --- | --- | --- | --- |\n"
                                          "| ![a][r1] | ![b][r2] | ![c][fake] | ![d][logo] |\n"
                                          "\n"
                                          "> ```\n"
                                          "> [fake]: bad.png\n"
                                          "\n"
                                          "[r1]: ref1.png\n"
                                          "Unrelated prose paragraph\n"
                                          "[r2]: bad_in_prose.png\n"
                                          "\n"
                                          "[r2]: ref2.png\n"
                                          "\n"
                                          "# References\n"
                                          "[logo]: correct.png\n"
                                          "\n"
                                          "[logo]: wrong.png\n"
                                          "\n"
                                          "```cpp\n"
                                          "int unclosedFence = 1;\n");
    setTextAndSettle(editor, source);

    auto *widget = singlePreviewWidget(editor);
    QVERIFY(widget);
    auto *sheet = sheetView(widget);
    QVERIFY(sheet);

    QStringList destinations;
    connect(&editor, &VMarkdownEditor::tableImageContextMenuRequested, &editor,
            [&](QMenu *, QAction *, const TableImageContext &p_ctx) {
              destinations.append(p_ctx.m_link.m_destination);
            });

    auto clickCell = [&](int p_col) {
      putCaretIn(sheet, 1, p_col);
      QTextCursor cur = sheet->textCursor();
      cur.movePosition(QTextCursor::StartOfBlock);
      cur.setPosition(cur.position() + 3);
      const QPoint pos = sheet->cursorRect(cur).center();
      bool sawMenu = false;
      QTimer driver;
      connect(&driver, &QTimer::timeout, &editor, [&]() {
        auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
        if (!menu) {
          return;
        }
        driver.stop();
        sawMenu = true;
        menu->close();
      });
      driver.start(10);
      QContextMenuEvent ev(QContextMenuEvent::Mouse, pos, sheet->viewport()->mapToGlobal(pos));
      QCoreApplication::sendEvent(sheet->viewport(), &ev);
      QVERIFY(sawMenu);
    };

    clickCell(0);
    clickCell(1);
    clickCell(2);
    clickCell(3);
    QCOMPARE(destinations, QStringList({QStringLiteral("ref1.png"), QStringLiteral("ref2.png"),
                                        QStringLiteral("correct.png")}));

    // Ctrl+Click on ![d][logo] also resolves the first definition right after the ATX heading.
    QSignalSpy linkSpy(&editor, &VMarkdownEditor::tableLinkActivated);
    putCaretIn(sheet, 1, 3);
    QTextCursor logoCur = sheet->textCursor();
    logoCur.movePosition(QTextCursor::StartOfBlock);
    logoCur.setPosition(logoCur.position() + 3);
    QTest::mouseClick(sheet->viewport(), Qt::LeftButton, Qt::ControlModifier,
                      sheet->cursorRect(logoCur).center());
    QCOMPARE(linkSpy.count(), 1);
    QCOMPARE(linkSpy.first().first().toString(), QStringLiteral("correct.png"));
  }
}

QTEST_MAIN(tests::TestInteractivePreview)
#include "test_interactivepreview.moc"

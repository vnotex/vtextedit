#include "asciidocpreview.h"

#include <QAbstractItemDelegate>
#include <QApplication>
#include <QClipboard>
#include <QContextMenuEvent>
#include <QHeaderView>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMimeData>
#include <QMouseEvent>
#include <QPixmap>
#include <QRegularExpression>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QStringTokenizer>
#include <QStyledItemDelegate>
#include <QTableWidget>
#include <QTextBlock>
#include <QTimer>

#include <limits>
#include <utility>

#include <vtextedit/vasciidoceditor.h>
#include <vtextedit/vtextedit.h>

#include "markdowneditor/textdocumentlayout.h"
#include "texteditor/textfolding.h"

namespace vte {
namespace {
using Kind = adoc::BlockKind;
using Config = AsciiDocEditorConfig;

bool enabled(Kind p_kind, Config::PreviewSources p_sources) {
  switch (p_kind) {
  case Kind::Image:
    return p_sources.testFlag(Config::Image);
  case Kind::Source:
    return p_sources.testFlag(Config::Source);
  case Kind::Stem:
    return p_sources.testFlag(Config::Stem);
  case Kind::Table:
    return p_sources.testFlag(Config::Table);
  case Kind::Admonition:
    return p_sources.testFlag(Config::Admonition);
  default:
    return false;
  }
}

class ImagePreview final : public QLabel {
public:
  ImagePreview(QImage p_image, bool p_inline, QWidget *p_parent)
      : QLabel(p_parent), m_inline(p_inline) {
    setPixmap(QPixmap::fromImage(std::move(p_image)));
    setScaledContents(true);
    setAttribute(Qt::WA_TransparentForMouseEvents);
  }

  QSize sizeHint() const override {
    const auto natural = QLabel::sizeHint();
    const int limit = fontMetrics().height() * 6;
    return m_inline && natural.height() > limit
               ? natural.scaled(natural.width(), limit, Qt::KeepAspectRatio)
               : natural;
  }

  int heightForWidth(int p_width) const override {
    const auto size = sizeHint();
    return qMax(1, qRound(qreal(size.height()) * p_width / qMax(1, size.width())));
  }

private:
  bool m_inline;
};

QWidget *imagePreview(const Config &p_config, Kind p_kind, const QString &p_target,
                      QStringView p_body, bool p_inline, QWidget *p_parent) {
  QPointer<QWidget> parent(p_parent);
  QImage image;
  if (p_kind == Kind::Image && p_config.m_imageReader && !p_target.isEmpty()) {
    image = p_config.m_imageReader(p_target);
  } else if (p_kind == Kind::Stem && p_config.m_stemRenderer) {
    image = p_config.m_stemRenderer(p_body.toString(), !p_inline);
  }
  if (image.isNull() || !parent) {
    return nullptr;
  }
  auto *label = new ImagePreview(std::move(image), p_inline, parent);
  label->setObjectName(p_kind == Kind::Image ? QStringLiteral("asciidocImagePreview")
                                             : QStringLiteral("asciidocStemPreview"));
  label->setAccessibleName(p_kind == Kind::Image ? p_target : p_body.toString());
  return label;
}

struct CellRange {
  int m_start;
  int m_end;
  int m_pipe;
  int m_fieldEnd;
  bool m_beforePipe;
};

// A spec immediately before a separator can change the *next* cell's style or span.
// Never accept a replacement that creates one, escapes a pipe or closes the table.
bool safeCell(QStringView p_text, bool p_beforePipe) {
  if (p_text != p_text.trimmed() || p_text.startsWith(QLatin1String("==="))) {
    return false;
  }
  for (QChar ch : p_text) {
    if (ch == QLatin1Char('|') || ch == QLatin1Char('\n') || ch == QLatin1Char('\r') ||
        ch == QChar::LineSeparator || ch == QChar::ParagraphSeparator) {
      return false;
    }
  }
  if (!p_beforePipe || p_text.isEmpty()) {
    return true;
  }
  static const QRegularExpression spec(QStringLiteral(
      R"((?:^|\s)(?:(?:\d+(?:\.\d+)?|\.\d+)?\+|\d+\*)?[<^>]?(?:\.[<^>])?[adehlms]?$)"));
  return !p_text.endsWith(QLatin1Char('\\')) && !spec.matchView(p_text).hasMatch();
}

// Map only simple pipe fields, in order, onto the parser's logical cells. No searching
// by value: repeated text, blank lines, padding and multiple cells per line are lossless.
QVector<CellRange> editableRanges(const adoc::Block &p_block, QStringView p_source, int p_columns) {
  const auto table = p_source.sliced(p_block.m_start, p_block.m_end - p_block.m_start);
  if (!table.startsWith(QLatin1String("|===\n")) || !table.endsWith(QLatin1String("\n|==="))) {
    return {};
  }
  const int count = int(p_block.m_rows.size()) * p_columns;
  QVector<CellRange> ranges;
  ranges.reserve(count);
  const auto body = p_source.sliced(p_block.m_bodyStart, p_block.m_bodyEnd - p_block.m_bodyStart);
  for (const auto line : body.tokenize(QLatin1Char('\n'))) {
    if (line.trimmed().isEmpty()) {
      continue;
    }
    if (!line.startsWith(QLatin1Char('|'))) {
      return {};
    }
    for (const auto field : line.sliced(1).tokenize(QLatin1Char('|'))) {
      if (ranges.size() == count) {
        return {};
      }
      const auto &row = p_block.m_rows.at(ranges.size() / p_columns);
      if (row.size() != p_columns) {
        return {};
      }
      const auto &cell = row.at(ranges.size() % p_columns);
      const auto text = field.trimmed();
      // Preserve all padding when an empty field acquires its first character.
      const auto *payload = text.isEmpty() ? field.data() + field.size() : text.data();
      const int start = int(payload - p_source.data());
      const int end = start + int(text.size());
      const bool beforePipe = end < p_source.size() && p_source.at(end) == QLatin1Char('|');
      if (cell.m_rowSpan != 1 || cell.m_colSpan != 1 || text != cell.m_text ||
          !safeCell(text, beforePipe)) {
        return {};
      }
      const int pipe = int(field.data() - p_source.data()) - 1;
      ranges.append({start, end, pipe, pipe + 1 + int(field.size()), beforePipe});
    }
  }
  if (ranges.size() != count) {
    return {};
  }
  return ranges;
}

// Use one native text editor for the active cell, including selection-only cells.
// The default Qt string delegate selects the entire value on entry and has a
// 32767-character limit, which could truncate the original on focus loss.
class CellDelegate final : public QStyledItemDelegate {
public:
  explicit CellDelegate(QTableWidget *p_table) : QStyledItemDelegate(p_table), m_table(p_table) {}

  QWidget *createEditor(QWidget *p_parent, const QStyleOptionViewItem &p_option,
                        const QModelIndex &p_index) const override {
    auto *line = new QLineEdit(p_parent);
    auto option = p_option;
    initStyleOption(&option, p_index);
    line->setFont(option.font);
    line->setFrame(false);
    line->setMaxLength(std::numeric_limits<int>::max());
    line->setReadOnly(!p_index.flags().testFlag(Qt::ItemIsEditable));
    return line;
  }

  void setModelData(QWidget *p_editor, QAbstractItemModel *p_model,
                    const QModelIndex &p_index) const override {
    const auto *line = static_cast<QLineEdit *>(p_editor);
    if (!line->isReadOnly() && line->isModified()) {
      QStyledItemDelegate::setModelData(p_editor, p_model, p_index);
    }
  }

protected:
  bool eventFilter(QObject *p_object, QEvent *p_event) override {
    if (p_event->type() == QEvent::ContextMenu) {
      const auto *event = static_cast<QContextMenuEvent *>(p_event);
      auto *viewport = m_table->viewport();
      QContextMenuEvent mapped(event->reason(), viewport->mapFromGlobal(event->globalPos()),
                               event->globalPos(), event->modifiers());
      QApplication::sendEvent(viewport, &mapped);
      return true;
    }
    return QStyledItemDelegate::eventFilter(p_object, p_event);
  }

private:
  QTableWidget *const m_table;
};

class AsciiDocTablePreview final : public QTableWidget {
  Q_DECLARE_TR_FUNCTIONS(vte::AsciiDocTablePreview)

  static constexpr int MaxColumns = 128;
  static constexpr int MaxCells = 8192;

public:
  static AsciiDocTablePreview *create(VAsciiDocEditor *p_editor, TextDocumentLayout *p_layout,
                                      const adoc::Block &p_block, const QString &p_source,
                                      bool p_editable) {
    // Bound both axes before allocating the dense Qt model. A span can be arbitrarily
    // large even in a very short input. Carry row spans over to the next logical row.
    const auto &rows = p_block.m_rows;
    if (rows.isEmpty() || rows.size() > MaxCells) {
      return nullptr;
    }
    int occupiedUntil[MaxColumns] = {};
    int columns = 0;
    QVector<int> origins;
    for (int r = 0; r < rows.size(); ++r) {
      int c = 0;
      for (const auto &cell : rows.at(r)) {
        while (c < MaxColumns && occupiedUntil[c] > r) {
          ++c;
        }
        if (cell.m_rowSpan < 1 || cell.m_rowSpan > rows.size() - r || cell.m_colSpan < 1 ||
            cell.m_colSpan > MaxColumns - c) {
          return nullptr;
        }
        origins.append(c);
        for (int i = 0; i < cell.m_colSpan; ++i, ++c) {
          if (occupiedUntil[c] > r) {
            return nullptr;
          }
          occupiedUntil[c] = r + cell.m_rowSpan;
        }
      }
      columns = qMax(columns, c);
      if (columns * rows.size() > MaxCells) {
        return nullptr;
      }
    }
    if (columns == 0) {
      return nullptr;
    }
    auto *table = new AsciiDocTablePreview(p_editor, p_layout, p_block, columns, p_source);
    int index = 0;
    for (int r = 0; r < rows.size(); ++r) {
      for (const auto &cell : rows.at(r)) {
        const int c = origins.at(index++);
        auto *item = new QTableWidgetItem(cell.m_text);
        if (r < p_block.m_headerRows) {
          auto font = table->font();
          font.setBold(true);
          item->setFont(font);
          item->setBackground(table->palette().alternateBase());
        }
        table->setItem(r, c, item);
        if (cell.m_rowSpan > 1 || cell.m_colSpan > 1) {
          table->setSpan(r, c, cell.m_rowSpan, cell.m_colSpan);
        }
      }
    }
    if (p_editable) {
      table->m_ranges = editableRanges(p_block, p_source, columns);
    }
    if (!table->m_ranges.isEmpty()) {
      table->m_edit->installEventFilter(table);
    }
    table->applyReadOnly();
    return table;
  }

  QSize sizeHint() const override {
    return QSize(parentWidget()->width(),
                 qMin(12, rowCount()) * verticalHeader()->defaultSectionSize() + 2 * frameWidth() +
                     horizontalScrollBar()->sizeHint().height());
  }

  void commit(QTableWidgetItem *p_item) {
    if (m_ranges.isEmpty()) {
      return;
    }
    const auto range = m_ranges.at(p_item->row() * columnCount() + p_item->column());
    const auto original = QStringView(m_source).sliced(range.m_start, range.m_end - range.m_start);
    const auto replacement = p_item->text();
    if (original == replacement) {
      return;
    }
    if (isCurrent() && !m_edit->isReadOnly() && safeCell(replacement, range.m_beforePipe)) {
      QTextCursor cursor(m_edit->document());
      cursor.setPosition(m_start);
      cursor.setPosition(m_end, QTextCursor::KeepAnchor);
      const auto expected = QStringView(m_source).sliced(m_start, m_end - m_start);
      if (cursor.selectedText().replace(QChar::ParagraphSeparator, QLatin1Char('\n')) == expected) {
        cursor.setPosition(range.m_start);
        cursor.setPosition(range.m_end, QTextCursor::KeepAnchor);
        cursor.beginEditBlock();
        cursor.insertText(replacement);
        cursor.endEditBlock();
        return; // The source change invalidates this sheet.
      }
    }
    const QSignalBlocker blocker(this);
    p_item->setText(original.toString());
  }

protected:
  void mousePressEvent(QMouseEvent *p_event) override {
    m_pressedEditor.clear();
    if (p_event->button() == Qt::LeftButton && p_event->modifiers() == Qt::NoModifier) {
      if (auto *cell = itemAt(p_event->pos())) {
        QPointer<AsciiDocTablePreview> guard(this);
        auto *line = openCell(cell);
        if (!guard || !line) {
          return;
        }
        // The viewport owns the initial mouse grab. Route this gesture, not
        // just the press, so a first-click drag selects text instead of cells.
        m_pressedEditor = line;
        forwardMouse(line, p_event);
        return;
      }
    }
    QTableWidget::mousePressEvent(p_event);
  }

  void mouseMoveEvent(QMouseEvent *p_event) override {
    if (m_pressedEditor && p_event->buttons().testFlag(Qt::LeftButton)) {
      forwardMouse(m_pressedEditor, p_event);
      return;
    }
    QTableWidget::mouseMoveEvent(p_event);
  }

  void mouseReleaseEvent(QMouseEvent *p_event) override {
    if (m_pressedEditor && p_event->button() == Qt::LeftButton) {
      auto *line = m_pressedEditor.data();
      m_pressedEditor.clear();
      forwardMouse(line, p_event);
      return;
    }
    QTableWidget::mouseReleaseEvent(p_event);
  }

  void contextMenuEvent(QContextMenuEvent *p_event) override {
    m_pressedEditor.clear();
    if (!isCurrent()) {
      return;
    }
    const bool keyboard = p_event->reason() == QContextMenuEvent::Keyboard;
    // QAbstractScrollArea forwards viewport mouse events without remapping their position.
    auto *cell = keyboard ? currentItem() : itemAt(p_event->pos());
    const int row = cell ? cell->row() : -1;
    const int column = cell ? cell->column() : -1;
    const auto anchor = cell ? visualItemRect(cell).center() : viewport()->rect().center();
    const auto global = keyboard ? viewport()->mapToGlobal(anchor) : p_event->globalPos();
    QPointer<QLineEdit> line;
    if (cell) {
      line = openCell(cell);
      if (!line) {
        return;
      }
      if (!keyboard && !line->hasSelectedText()) {
        line->setCursorPosition(line->cursorPositionAt(line->mapFromGlobal(global)));
      }
    }
    const bool editable = line && !line->isReadOnly() && line->text() == cell->text();
    const bool structural = editable && canReshape();
    const bool growRow = structural && (rowCount() + 1) * columnCount() <= MaxCells;
    const bool growColumn =
        structural && columnCount() < MaxColumns && rowCount() * (columnCount() + 1) <= MaxCells;
    auto *popup = line ? line->createStandardContextMenu() : new QMenu(this);
    const auto actions = popup->actions();
    auto *first = actions.isEmpty() ? nullptr : actions.first();
    auto *menu = new QMenu(tr("Table"), popup);
    menu->setObjectName(QStringLiteral("AsciiDocTableMenu"));
    popup->insertMenu(first, menu);
    if (first) {
      popup->insertSeparator(first);
    }
    connect(popup, &QMenu::aboutToHide, popup, &QObject::deleteLater);
    auto add = [this, menu, row, column, line](const QString &p_label, const char *p_name,
                                               bool p_enabled, auto p_run) {
      auto *action = menu->addAction(p_label);
      action->setObjectName(QString::fromLatin1(p_name));
      action->setEnabled(p_enabled);
      connect(action, &QAction::triggered, this, [this, row, column, line, p_run]() {
        if (isCurrent() &&
            (row < 0 || (line && item(row, column) && line == cellWidget(row, column)))) {
          p_run(row, column);
        }
      });
    };
    if (cell) {
      add(tr("Copy Cell"), "CopyCell", true,
          [line](int, int) { QApplication::clipboard()->setText(line->text()); });
      add(tr("Edit Cell"), "EditCell", editable, [line](int, int) {
        if (!line->isReadOnly()) {
          line->setFocus();
          if (line) {
            line->selectAll();
          }
        }
      });
      add(tr("Clear Cell"), "ClearCell", editable && !cell->text().isEmpty(), [this](int r, int c) {
        if (canChangeTable()) {
          item(r, c)->setText({}); // Reuse the validated single-cell commit.
        }
      });
      menu->addSeparator();
      add(tr("Insert Row Above"), "InsertRowAbove", growRow && row >= m_headerRows,
          [this](int r, int) { changeRow(r, true); });
      add(tr("Insert Row Below"), "InsertRowBelow", growRow && row + 1 >= m_headerRows,
          [this](int r, int) { changeRow(r + 1, true); });
      add(tr("Delete Row"), "DeleteRow",
          structural && row >= m_headerRows && rowCount() - m_headerRows > 1,
          [this](int r, int) { changeRow(r, false); });
      menu->addSeparator();
      add(tr("Insert Column Left"), "InsertColumnLeft", growColumn,
          [this](int, int c) { changeColumn(c, true); });
      add(tr("Insert Column Right"), "InsertColumnRight", growColumn,
          [this](int, int c) { changeColumn(c + 1, true); });
      add(tr("Delete Column"), "DeleteColumn", structural && columnCount() > 1,
          [this](int, int c) { changeColumn(c, false); });
      menu->addSeparator();
    }
    add(tr("Copy as AsciiDoc"), "CopyAsAsciiDoc", true, [this](int, int) {
      QApplication::clipboard()->setText(m_source.mid(m_start, m_end - m_start));
    });
    add(tr("Copy as HTML"), "CopyAsHtml", true, [this](int, int) { copyHtml(); });
    if (cell) {
      menu->addSeparator();
      add(tr("Delete Table"), "DeleteTable", structural, [this](int, int) {
        if (canChangeTable()) {
          QTextCursor cursor(m_edit->document());
          cursor.setPosition(m_start);
          cursor.setPosition(m_end < m_source.size() ? m_end + 1 : m_end, QTextCursor::KeepAnchor);
          cursor.removeSelectedText();
        }
      });
    }
    p_event->accept();
    popup->popup(global);
  }

  bool eventFilter(QObject *p_object, QEvent *p_event) override {
    if (p_object == m_edit) {
      if (p_event->type() == QEvent::ReadOnlyChange) {
        applyReadOnly();
      }
      return false;
    }
    return QTableWidget::eventFilter(p_object, p_event);
  }

private:
  QLineEdit *openCell(QTableWidgetItem *p_cell) {
    if (!isCurrent()) {
      return nullptr;
    }
    QPointer<AsciiDocTablePreview> guard(this);
    setCurrentItem(p_cell);
    // Moving away from a dirty cell may have committed it and retired the sheet.
    if (!guard || !isCurrent()) {
      return nullptr;
    }
    if (auto *line = qobject_cast<QLineEdit *>(indexWidget(currentIndex()))) {
      return line;
    }
    if (p_cell->flags().testFlag(Qt::ItemIsEditable)) {
      editItem(p_cell);
    } else {
      // Qt's normal edit() rejects noneditable items. Keep their flags intact
      // and use a read-only delegate solely for text selection and copying.
      openPersistentEditor(p_cell);
    }
    if (!guard || !isCurrent()) {
      return nullptr;
    }
    QPointer<QLineEdit> line = qobject_cast<QLineEdit *>(indexWidget(currentIndex()));
    if (line) {
      line->deselect();
      line->setFocus(Qt::MouseFocusReason);
    }
    return guard && isCurrent() ? line.data() : nullptr;
  }

  void forwardMouse(QLineEdit *p_line, QMouseEvent *p_event) {
    const auto local = p_line->mapFrom(viewport(), p_event->position());
    QMouseEvent mapped(p_event->type(), local, p_event->scenePosition(), p_event->globalPosition(),
                       p_event->button(), p_event->buttons(), p_event->modifiers(),
                       p_event->pointingDevice());
    p_event->accept();
    QApplication::sendEvent(p_line, &mapped);
  }

  bool canChangeTable() const {
    if (m_edit->isReadOnly() || m_ranges.isEmpty()) {
      return false;
    }
    const auto *line = qobject_cast<QLineEdit *>(indexWidget(currentIndex()));
    const auto *cell = currentItem();
    return cell && line && !line->isReadOnly() && line->text() == cell->text();
  }

  AsciiDocTablePreview(VAsciiDocEditor *p_editor, TextDocumentLayout *p_layout,
                       const adoc::Block &p_block, int p_columns, const QString &p_source)
      : QTableWidget(int(p_block.m_rows.size()), p_columns, p_editor->getTextEdit()->viewport()),
        m_editor(p_editor), m_edit(p_editor->getTextEdit()), m_layout(p_layout),
        m_start(p_block.m_start), m_end(p_block.m_end), m_headerRows(p_block.m_headerRows),
        m_source(p_source) {
    setObjectName(QStringLiteral("asciidocTablePreview"));
    auto *delegate = new CellDelegate(this);
    setItemDelegate(delegate);
    // Persistent read-only editors otherwise survive focus loss and Escape.
    connect(delegate, &QAbstractItemDelegate::closeEditor, this,
            [this](QWidget *p_editor, QAbstractItemDelegate::EndEditHint p_hint) {
              if (m_pressedEditor == p_editor) {
                m_pressedEditor.clear();
              }
              auto *cell = currentItem();
              if (cell && isPersistentEditorOpen(cell) && indexWidget(currentIndex()) == p_editor) {
                QPointer<AsciiDocTablePreview> guard(this);
                closePersistentEditor(cell);
                if (guard && p_hint == QAbstractItemDelegate::RevertModelCache) {
                  setFocus(Qt::OtherFocusReason);
                }
              }
            });
    connect(this, &QTableWidget::currentItemChanged, this,
            [this](QTableWidgetItem *, QTableWidgetItem *p_previous) {
              if (p_previous && isPersistentEditorOpen(p_previous)) {
                closePersistentEditor(p_previous);
              }
            });
    horizontalHeader()->hide();
    verticalHeader()->hide();
    horizontalHeader()->setMinimumSectionSize(fontMetrics().horizontalAdvance(QLatin1Char('M')) *
                                              5);
    horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
    setWordWrap(false);
    setFocusPolicy(Qt::ClickFocus);
  }

  bool isCurrent() const {
    if (!isVisible() || !m_layout || m_layout->isBusy()) {
      return false;
    }
    const auto current = m_editor->currentDocument();
    return current && current->source() == m_source;
  }

  int rowStart(int p_row) const {
    return p_row == rowCount() ? m_end - 4 : m_ranges.at(p_row * columnCount()).m_pipe;
  }

  // Structural commands never infer a schema from the visual grid. Require a
  // standalone, undecorated |=== table with one physical line per logical row
  // and, optionally, one blank header separator. Cell edits have looser rules.
  bool canReshape() const {
    const auto current = m_editor->currentDocument();
    if (!current || m_ranges.isEmpty() || m_headerRows >= rowCount()) {
      return false;
    }
    for (const auto &block : current->blocks()) {
      if (block.m_start < m_start && block.m_end >= m_end &&
          block.m_kind != adoc::BlockKind::Section) {
        return false;
      }
    }
    auto previous = m_edit->document()->findBlock(m_start).previous();
    const auto next = m_edit->document()->findBlock(m_end).next();
    if ((previous.isValid() && !previous.text().trimmed().isEmpty()) ||
        (next.isValid() && !next.text().trimmed().isEmpty())) {
      return false;
    }
    // The parser can skip blank lines after a pending title, anchor or [cols].
    while (previous.isValid() && previous.text().trimmed().isEmpty()) {
      previous = previous.previous();
    }
    const auto prefix = previous.isValid() ? previous.text().trimmed() : QString();
    if (prefix.startsWith('[') || prefix.startsWith('.') || prefix == QStringLiteral("+")) {
      return false;
    }
    int expected = m_start + 5; // |=== and LF
    for (int r = 0; r < rowCount(); ++r) {
      if (r > 0 && r == m_headerRows) {
        if (expected >= m_source.size() || m_source.at(expected) != '\n') {
          return false;
        }
        ++expected;
      }
      for (int c = 0; c < columnCount(); ++c) {
        const auto &field = m_ranges.at(r * columnCount() + c);
        if (field.m_pipe != expected) {
          return false;
        }
        expected = field.m_fieldEnd;
      }
      if (expected >= m_source.size() || m_source.at(expected) != '\n') {
        return false;
      }
      ++expected;
    }
    return expected == rowStart(rowCount());
  }

  void changeRow(int p_row, bool p_insert) {
    if (!canChangeTable()) {
      return;
    }
    QTextCursor cursor(m_edit->document());
    cursor.setPosition(rowStart(p_row));
    cursor.beginEditBlock();
    if (p_insert) {
      cursor.insertText(QStringLiteral("| ").repeated(columnCount()) + '\n');
    } else {
      cursor.setPosition(rowStart(p_row + 1), QTextCursor::KeepAnchor);
      cursor.removeSelectedText();
    }
    cursor.endEditBlock();
  }

  void changeColumn(int p_column, bool p_insert) {
    if (!canChangeTable()) {
      return;
    }
    QTextCursor cursor(m_edit->document());
    cursor.beginEditBlock();
    for (int r = rowCount() - 1; r >= 0; --r) {
      if (p_column == columnCount()) {
        // Padding prevents a trailing backslash or span spec from consuming the new pipe.
        const int end = m_ranges.at((r + 1) * columnCount() - 1).m_fieldEnd;
        cursor.setPosition(end);
        cursor.insertText(m_source.at(end - 1).isSpace() ? QStringLiteral("| ")
                                                         : QStringLiteral(" | "));
      } else {
        const auto &field = m_ranges.at(r * columnCount() + p_column);
        cursor.setPosition(field.m_pipe);
        if (p_insert) {
          cursor.insertText(QStringLiteral("| "));
        } else {
          cursor.setPosition(field.m_fieldEnd, QTextCursor::KeepAnchor);
          cursor.removeSelectedText();
        }
      }
    }
    cursor.endEditBlock();
  }

  void copyHtml() const {
    // Copy the displayed cells, never interpret user text as active HTML.
    QString html = QStringLiteral("<table>"); // html-table-allow: clipboard generator
    for (int r = 0; r < rowCount(); ++r) {
      html += QStringLiteral("<tr>");
      const bool heading = r < m_headerRows;
      for (int c = 0; c < columnCount(); ++c) {
        const auto *cell = item(r, c);
        if (!cell) {
          continue;
        }
        html += heading ? QStringLiteral("<th") : QStringLiteral("<td");
        if (columnSpan(r, c) > 1) {
          html += QStringLiteral(" colspan=\"%1\"").arg(columnSpan(r, c));
        }
        if (rowSpan(r, c) > 1) {
          html += QStringLiteral(" rowspan=\"%1\"").arg(rowSpan(r, c));
        }
        html += '>';
        html += cell->text().toHtmlEscaped();
        html += heading ? QStringLiteral("</th>") : QStringLiteral("</td>");
      }
      html += QStringLiteral("</tr>");
    }
    html += QStringLiteral("</table>"); // html-table-allow: clipboard generator
    auto *mime = new QMimeData();
    mime->setHtml(html);
    mime->setText(html);
    QApplication::clipboard()->setMimeData(mime);
  }

  void applyReadOnly() {
    const bool writable = !m_ranges.isEmpty() && !m_edit->isReadOnly();
    if (auto *cell = currentItem(); cell && isPersistentEditorOpen(cell)) {
      closePersistentEditor(cell);
    }
    if (!writable && state() == EditingState) {
      if (auto *editor = indexWidget(currentIndex())) {
        closeEditor(editor, QAbstractItemDelegate::RevertModelCache);
      }
    }
    const QSignalBlocker blocker(this);
    setEditTriggers(writable ? EditTriggers(DoubleClicked | EditKeyPressed | AnyKeyPressed)
                             : EditTriggers(NoEditTriggers));
    for (int r = 0; r < rowCount(); ++r) {
      for (int c = 0; c < columnCount(); ++c) {
        if (auto *cell = item(r, c)) {
          cell->setFlags(cell->flags().setFlag(Qt::ItemIsEditable, writable));
        }
      }
    }
  }

  VAsciiDocEditor *m_editor;
  QPointer<QLineEdit> m_pressedEditor;
  VTextEdit *m_edit;
  QPointer<TextDocumentLayout> m_layout;
  int m_start;
  int m_end;
  int m_headerRows;
  QString m_source;
  QVector<CellRange> m_ranges;
};

bool hasFocusWithin(QWidget *p_widget) {
  auto *focused = QApplication::focusWidget();
  return focused && (focused == p_widget || p_widget->isAncestorOf(focused));
}
} // namespace

AsciiDocPreview::AsciiDocPreview(VAsciiDocEditor *p_editor, TextDocumentLayout *p_layout)
    : QObject(p_editor), m_editor(p_editor), m_layout(p_layout) {
  auto *edit = p_editor->getTextEdit();
  edit->viewport()->installEventFilter(this);
  connect(edit->verticalScrollBar(), &QScrollBar::valueChanged, this,
          &AsciiDocPreview::placeWidgets);
  connect(edit->horizontalScrollBar(), &QScrollBar::valueChanged, this,
          &AsciiDocPreview::placeWidgets);
  connect(p_editor->getTextFolding(), &TextFolding::foldingRangesChanged, this,
          &AsciiDocPreview::scheduleReposition);
  connect(p_layout, &TextDocumentLayout::widgetPreviewGeometryChanged, this,
          &AsciiDocPreview::scheduleReposition);
  connect(p_layout, &TextDocumentLayout::becameIdle, this, &AsciiDocPreview::scheduleReposition);
}

void AsciiDocPreview::clear() {
  ++m_generation;
  const auto items = std::exchange(m_items, {});
  QPointer<AsciiDocPreview> self(this);
  if (m_layout && !m_layout->widgetPreviews().isEmpty()) {
    m_layout->setWidgetPreviews({});
  }
  for (const auto &item : items) {
    if (!self) {
      return;
    }
    if (auto widget = item.m_widget) {
      widget->removeEventFilter(this);
      if (hasFocusWithin(widget)) {
        m_editor->getTextEdit()->setFocus(Qt::OtherFocusReason);
      }
      if (widget) {
        widget->deleteLater();
        widget->hide();
      }
    }
  }
}

QSet<int> AsciiDocPreview::update(const AsciiDocDocumentPtr &p_document, const Config &p_config) {
  // A host callback can change the config or the source. Keep its inputs alive and
  // never install anything produced for a superseded snapshot or generation.
  const auto document = p_document;
  const auto config = p_config;
  QPointer<AsciiDocPreview> self(this);
  const auto generation = m_generation + 1;
  clear();
  const auto current = [&]() {
    if (!self || !document || generation != m_generation || !m_layout) {
      return false;
    }
    const auto live = m_editor->currentDocument();
    return live && live->source() == document->source();
  };
  if (!config.m_inplacePreviewSources || !current()) {
    return {};
  }
  auto *edit = m_editor->getTextEdit();
  auto *parent = edit->viewport();
  const QStringView source(document->source());
  QSet<int> previewed;
  const auto add = [&](QWidget *p_widget, int p_start, int p_end, bool p_inline) {
    if (!current()) {
      if (p_widget) {
        p_widget->deleteLater();
      }
      return false;
    }
    if (p_widget) {
      p_widget->installEventFilter(this);
      m_items.append({p_widget, p_start, p_end, p_inline});
    }
    return true;
  };
  for (const auto &block : document->blocks()) {
    if (!enabled(block.m_kind, config.m_inplacePreviewSources)) {
      continue;
    }
    QWidget *widget = nullptr;
    if (config.m_previewFactory) {
      widget = config.m_previewFactory(
          block, source.sliced(block.m_start, block.m_end - block.m_start).toString(), parent);
      if (!current()) {
        if (self && widget) {
          widget->deleteLater();
        }
        return {};
      }
    }
    if (!widget) {
      const auto body = source.sliced(block.m_bodyStart, block.m_bodyEnd - block.m_bodyStart);
      switch (block.m_kind) {
      case Kind::Image:
      case Kind::Stem:
        widget = imagePreview(config, block.m_kind, block.m_target, body, false, parent);
        break;
      case Kind::Admonition: {
        auto *label = new QLabel(parent);
        label->setObjectName(QStringLiteral("asciidocAdmonitionPreview"));
        label->setTextFormat(Qt::PlainText);
        label->setWordWrap(true);
        label->setMargin(8);
        label->setFrameShape(QFrame::StyledPanel);
        label->setBackgroundRole(QPalette::AlternateBase);
        label->setAutoFillBackground(true);
        auto text = block.m_target.toUpper();
        text += QStringLiteral(": ");
        label->setText(text.append(body.trimmed()));
        widget = label;
        break;
      }
      case Kind::Table:
        if (auto *table = AsciiDocTablePreview::create(
                m_editor, m_layout, block, document->source(), config.m_tableEditingEnabled)) {
          connect(table, &QTableWidget::itemChanged, this,
                  [this, table, generation](QTableWidgetItem *p_item) {
                    if (generation == m_generation) {
                      table->commit(p_item);
                    }
                  });
          widget = table;
        }
        break;
      default:
        break;
      }
    }
    if (!add(widget, block.m_start, block.m_end, false)) {
      return {};
    }
    if (widget) {
      previewed.insert(block.m_firstLine);
    }
  }
  for (const auto &span : document->inlines()) {
    if (span.m_kind != adoc::InlineKind::Image && span.m_kind != adoc::InlineKind::Stem) {
      continue;
    }
    const auto kind = span.m_kind == adoc::InlineKind::Image ? Kind::Image : Kind::Stem;
    if (enabled(kind, config.m_inplacePreviewSources)) {
      const auto body = source.sliced(span.m_bodyStart, span.m_bodyEnd - span.m_bodyStart);
      if (!add(imagePreview(config, kind, span.m_target, body, true, parent), span.m_start,
               span.m_end, true)) {
        return {};
      }
    }
  }
  return previewed;
}

bool AsciiDocPreview::eventFilter(QObject *p_object, QEvent *p_event) {
  if (p_object == m_editor->getTextEdit()->viewport()) {
    if (p_event->type() == QEvent::Resize || p_event->type() == QEvent::Show) {
      scheduleReposition();
    }
  } else if (p_event->type() == QEvent::LayoutRequest || p_event->type() == QEvent::FontChange) {
    scheduleReposition();
  } else if (p_event->type() == QEvent::KeyPress &&
             static_cast<QKeyEvent *>(p_event)->key() == Qt::Key_Escape) {
    m_editor->getTextEdit()->setFocus(Qt::OtherFocusReason);
    return true;
  }
  return QObject::eventFilter(p_object, p_event);
}

void AsciiDocPreview::scheduleReposition() {
  if (m_repositionPending || m_items.isEmpty()) {
    return;
  }
  m_repositionPending = true;
  QTimer::singleShot(0, this, [this]() {
    m_repositionPending = false;
    reposition();
  });
}

void AsciiDocPreview::reposition() {
  if (!m_layout || m_items.isEmpty() || !m_editor->currentDocument()) {
    return;
  }
  if (m_layout->isBusy()) {
    m_layout->requestIdleNotification();
    return;
  }
  QPointer<AsciiDocPreview> self(this);
  const auto generation = m_generation;
  auto *document = m_editor->document();
  auto *folding = m_editor->getTextFolding();
  const auto width = m_layout->availableContentWidth();
  QVector<TextDocumentLayout::WidgetPreviewSpec> specs;
  specs.reserve(m_items.size());
  for (int i = 0; i < m_items.size(); ++i) {
    const auto item = m_items.at(i);
    auto widget = item.m_widget;
    const auto first = document->findBlock(item.m_start);
    if (!widget || !first.isVisible()) {
      continue;
    }
    TextDocumentLayout::WidgetPreviewSpec spec;
    spec.m_id = i + 1;
    spec.m_startPos = item.m_start;
    spec.m_endPos = item.m_end;
    qreal available = width;
    if (item.m_inline) {
      spec.m_placement = PreviewPlacement::InlineAboveLine;
      spec.m_fullWidth = true;
      qreal x = 0;
      m_layout->inlinePlacementWidth(item.m_start, item.m_end, &x);
      available -= x - document->documentMargin();
    } else {
      const auto last = document->findBlock(item.m_end - 1);
      if (!last.isVisible()) {
        // Promote only the preview of this exact fold, never a nested hidden element.
        const auto id = folding->outermostFoldedRangeOnBlock(last.blockNumber());
        int start = -1, end = -1;
        if (!folding->foldingRangeBlocks(id, &start, &end) || start != first.blockNumber() ||
            end != last.blockNumber()) {
          continue;
        }
        spec.m_startPos = first.position();
        spec.m_endPos = first.position() + first.length() - 1;
      }
    }
    auto size = widget->sizeHint();
    if (!self || generation != m_generation || !widget) {
      return;
    }
    if (!size.isValid()) {
      size = widget->size();
    }
    size = size.expandedTo(widget->minimumSize()).boundedTo(widget->maximumSize());
    spec.m_width = available > 0 ? qMin<qreal>(available, size.width()) : size.width();
    const int height = widget->heightForWidth(int(spec.m_width));
    if (!self || generation != m_generation || !widget) {
      return;
    }
    spec.m_height = height > 0 ? height : size.height();
    specs.append(spec);
  }
  m_layout->setWidgetPreviews(specs);
  if (self && generation == m_generation) {
    placeWidgets();
  }
}

void AsciiDocPreview::placeWidgets() {
  if (!m_layout || m_items.isEmpty()) {
    return;
  }
  if (m_layout->isBusy()) {
    m_layout->requestIdleNotification();
    return;
  }
  const auto *edit = m_editor->getTextEdit();
  const auto viewport = edit->viewport()->rect();
  const int dx = -edit->horizontalScrollBar()->value();
  const int dy = -edit->verticalScrollBar()->value();
  QPointer<AsciiDocPreview> self(this);
  const auto generation = m_generation;
  for (int i = 0; i < m_items.size(); ++i) {
    auto widget = m_items.at(i).m_widget;
    if (!widget) {
      continue;
    }
    const auto rect = m_layout->widgetPreviewRect(i + 1).translated(dx, dy).toAlignedRect();
    // Keep a focused editor alive while scrolling, but not when its source folds away.
    const bool focused = hasFocusWithin(widget);
    const bool visible = !rect.isEmpty() && (focused || viewport.intersects(rect));
    if (visible && widget->geometry() != rect) {
      widget->setGeometry(rect);
    } else if (!visible && focused) {
      m_editor->getTextEdit()->setFocus(Qt::OtherFocusReason);
    }
    if (!self || generation != m_generation || !widget) {
      return;
    }
    if (widget->isHidden() == visible) {
      widget->setVisible(visible);
    }
    if (!self || generation != m_generation) {
      return;
    }
  }
}
} // namespace vte

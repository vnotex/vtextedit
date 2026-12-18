#include "asciidocediting.h"

#include <QRegularExpression>
#include <QTextBlock>
#include <QTextDocument>

#include <algorithm>

#include <vtextedit/vtextedit.h>

namespace vte::adoc {
namespace {
using Action = AsciiDocAction;
using Insertion = VTextEdit::BlockInsertion;

struct ListPrefix {
  int m_indent = 0;
  int m_markerEnd = 0;
  int m_end = 0;
  int m_depth = 0;
  bool m_ordered = false;
  bool m_task = false;
  bool m_checked = false;
};

// Unlike a completed list item, the prefix being typed can have an empty body.
ListPrefix listPrefix(QStringView p_line) {
  ListPrefix prefix;
  while (prefix.m_indent < p_line.size() &&
         (p_line[prefix.m_indent] == u' ' || p_line[prefix.m_indent] == u'\t')) {
    ++prefix.m_indent;
  }
  prefix.m_end = prefix.m_indent;
  const auto content = p_line.sliced(prefix.m_indent);
  if (content.isEmpty() || (content.front() != u'*' && content.front() != u'.' &&
                            content.front() != u'-' && !content.front().isDigit())) {
    return prefix;
  }
  static const QRegularExpression pattern(
      QStringLiteral(R"(^(\*{1,5}|-|\.{1,5}|[0-9]{1,9}\.)[ \t]+(?:\[([ xX*])\](?:[ \t]+|$))?)"));
  const auto match = pattern.matchView(content);
  if (!match.hasMatch()) {
    return prefix;
  }
  const auto marker = match.capturedView(1);
  if ((marker == u"*" || marker == u"-") && prefix.m_indent <= 3 &&
      content.size() == 2 * match.capturedEnd() + 1 && content.endsWith(marker) &&
      content.first(match.capturedEnd()) ==
          content.sliced(match.capturedEnd(), match.capturedEnd())) {
    return prefix; // Thematic break: * * * or - - -.
  }
  prefix.m_markerEnd = prefix.m_indent + int(match.capturedEnd(1));
  prefix.m_end += int(match.capturedEnd());
  prefix.m_depth = marker.front().isDigit() ? 1 : int(marker.size());
  prefix.m_ordered = marker.back() == u'.';
  prefix.m_task = match.hasCaptured(2);
  prefix.m_checked = prefix.m_task && match.capturedView(2) != u" ";
  return prefix;
}

int headingPrefix(QStringView p_line) {
  int count = 0;
  while (count < p_line.size() && count < 6 && p_line[count] == u'=') {
    ++count;
  }
  return count > 0 && count < p_line.size() && (p_line[count] == u' ' || p_line[count] == u'\t')
             ? count + 1
             : 0;
}

void replace(QTextCursor &p_cursor, int p_start, int p_end, const QString &p_text) {
  p_cursor.setPosition(p_start);
  p_cursor.setPosition(p_end, QTextCursor::KeepAnchor);
  if (p_text.isEmpty()) {
    p_cursor.removeSelectedText();
  } else {
    p_cursor.insertText(p_text);
  }
}

void select(QTextCursor &p_cursor, int p_start, int p_end, bool p_reversed) {
  p_cursor.setPosition(p_reversed ? p_end : p_start);
  p_cursor.setPosition(p_reversed ? p_start : p_end, QTextCursor::KeepAnchor);
}

QTextBlock lastSelectedBlock(const QTextCursor &p_cursor) {
  // A selection ending at column zero doesn't include that next line.
  return p_cursor.document()->findBlock(p_cursor.selectionEnd() - int(p_cursor.hasSelection()));
}

// Edit from the end so all source offsets remain valid. The endpoint cursors
// select the body on a single line, but retain complete syntax across lines.
template <typename Transform> void editLines(QTextCursor &p_cursor, Transform p_transform) {
  const int start = p_cursor.selectionStart();
  const int end = p_cursor.selectionEnd();
  const bool reversed = p_cursor.position() < p_cursor.anchor();
  const auto last = lastSelectedBlock(p_cursor);
  const bool multiline = start < last.position();
  QTextCursor left(p_cursor), right(p_cursor);
  left.setPosition(start);
  right.setPosition(end);
  left.setKeepPositionOnInsert(multiline);
  right.setKeepPositionOnInsert(!multiline);
  for (auto block = last; block.isValid(); block = block.previous()) {
    const int pos = block.position();
    const auto text = block.text();
    p_transform(pos, QStringView(text), qMax(0, start - pos), qMin(int(text.size()), end - pos));
    if (pos <= start) {
      break;
    }
  }
  const int newEnd = start == end ? left.position() : qMax(left.position(), right.position());
  select(p_cursor, left.position(), newEnd, reversed);
}

void changePrefix(QTextCursor &p_cursor, Action p_action, const QVariant &p_data) {
  const bool multiline =
      p_cursor.document()->findBlock(p_cursor.selectionStart()) != lastSelectedBlock(p_cursor);
  editLines(p_cursor, [&](int p_pos, QStringView p_line, int, int) {
    if (multiline && p_line.trimmed().isEmpty()) {
      return;
    }
    if (p_action == Action::DocumentTitle || p_action == Action::Section ||
        p_action == Action::ClearHeading) {
      const int old = headingPrefix(p_line);
      const int level = p_action == Action::ClearHeading    ? 0
                        : p_action == Action::DocumentTitle ? 1
                                                            : p_data.toInt() + 1;
      if (old != (level ? level + 1 : 0)) {
        const auto heading = level ? QString(level, u'=') + u' ' : QString();
        replace(p_cursor, p_pos, p_pos + old, heading);
      }
      return;
    }

    const auto prefix = listPrefix(p_line);
    const bool ordered = p_action == Action::OrderedList;
    const bool task = p_action == Action::Checklist;
    const bool remove = prefix.m_depth && prefix.m_ordered == ordered && prefix.m_task == task &&
                        (!task || prefix.m_checked == p_data.toBool());
    QString marker;
    if (!remove) {
      marker = QString(qMax(1, prefix.m_depth), ordered ? u'.' : u'*') + u' ';
      if (task) {
        marker += p_data.toBool() ? QStringLiteral("[x] ") : QStringLiteral("[ ] ");
      }
    }
    replace(p_cursor, p_pos + prefix.m_indent, p_pos + prefix.m_end, marker);
  });
}

bool needsDouble(QStringView p_line, int p_start, int p_end, QChar p_mark) {
  const auto before = p_start ? p_line[p_start - 1] : QChar();
  const auto after = p_end < p_line.size() ? p_line[p_end] : QChar();
  if (before.isLetterOrNumber() || after.isLetterOrNumber() || before == p_mark ||
      after == p_mark || (p_mark == u'*' && (before == u'/' || before == u':'))) {
    return true;
  }
  const auto body = p_line.sliced(p_start, p_end - p_start);
  if (body.isEmpty()) {
    return false;
  }
  // asciiquack's constrained #...# additionally requires ASCII alphanumeric ends.
  const auto alnum = [](QChar p_ch) { return p_ch.unicode() < 128 && p_ch.isLetterOrNumber(); };
  return body.contains(p_mark) || (p_mark == u'#' && (!alnum(body.front()) || !alnum(body.back())));
}

void formatInline(QTextCursor &p_cursor, Action p_action, bool p_cell) {
  const QChar mark = p_action == Action::Bold     ? u'*'
                     : p_action == Action::Italic ? u'_'
                     : p_action == Action::Mark   ? u'#'
                                                  : u'`';
  const bool selected = p_cursor.hasSelection();
  const bool stem = p_action == Action::Stem;
  const auto single = stem ? QStringLiteral("stem:[") : QString(1, mark);
  const auto doubled = stem ? QString() : QString(2, mark);
  const auto bracket = QStringLiteral("]");
  int caret = -1;
  editLines(p_cursor, [&](int p_pos, QStringView p_line, int p_start, int p_end) {
    if (selected) {
      if (!p_cell) {
        p_start = qMax(p_start, qMax(headingPrefix(p_line), listPrefix(p_line).m_end));
      }
      while (p_start < p_end && p_line[p_start].isSpace()) {
        ++p_start;
      }
      while (p_start < p_end && p_line[p_end - 1].isSpace()) {
        --p_end;
      }
      if (p_start >= p_end) {
        return;
      }
    }

    const auto before = p_line.first(p_start);
    const auto after = p_line.sliced(p_end);
    const auto body = p_line.sliced(p_start, p_end - p_start);
    // Toggle both an existing body selection and a selection including its markers.
    const bool wide =
        !stem && ((before.endsWith(doubled) && after.startsWith(doubled)) ||
                  (body.size() >= 4 && body.startsWith(doubled) && body.endsWith(doubled)));
    const auto &open = wide ? doubled : single;
    const auto &close = stem ? bracket : open;
    if (before.endsWith(open) && after.startsWith(close)) {
      replace(p_cursor, p_pos + p_end, p_pos + p_end + int(close.size()), {});
      replace(p_cursor, p_pos + p_start - int(open.size()), p_pos + p_start, {});
      return;
    }
    if (body.size() >= open.size() + close.size() && body.startsWith(open) &&
        body.endsWith(close)) {
      replace(p_cursor, p_pos + p_end - int(close.size()), p_pos + p_end, {});
      replace(p_cursor, p_pos + p_start, p_pos + p_start + int(open.size()), {});
      return;
    }
    const auto &marker = !stem && needsDouble(p_line, p_start, p_end, mark) ? doubled : single;
    const auto &closing = stem ? bracket : marker;
    if (selected) {
      replace(p_cursor, p_pos + p_end, p_pos + p_end, closing);
      replace(p_cursor, p_pos + p_start, p_pos + p_start, marker);
    } else {
      p_cursor.insertText(marker + closing);
      caret = p_pos + p_start + int(marker.size());
    }
  });
  if (caret >= 0) {
    p_cursor.setPosition(caret);
  }
}

// Block macros and fences must start at column zero. Split only where the
// insertion would otherwise run into surrounding text.
void insertBlock(QTextCursor &p_cursor, QString p_open, QString p_close, int p_caret = -1) {
  const int start = p_cursor.selectionStart();
  int end = p_cursor.selectionEnd();
  const bool reversed = p_cursor.position() < p_cursor.anchor();
  const auto first = p_cursor.document()->findBlock(start);
  if (end > start && p_cursor.document()->findBlock(end).position() == end) {
    --end;
  }
  const auto last = p_cursor.document()->findBlock(end);
  const bool multiline = first != last;
  const int openingSize = int(p_open.size());
  const int closingSize = int(p_close.size());
  if (p_open.startsWith(u'[') &&
      (start > first.position() || (first.position() > 0 && first.previous().length() > 1))) {
    p_open.prepend(u'\n'); // Keep a style line out of the preceding paragraph.
  }
  if (start > first.position()) {
    p_open.prepend(u'\n');
    if (p_caret >= 0) {
      ++p_caret;
    }
  }
  if (end < last.position() + last.length() - 1) {
    p_close += u'\n';
  }
  if (p_caret >= 0) {
    replace(p_cursor, start, end, p_open + p_close);
    p_cursor.setPosition(start + p_caret);
  } else {
    replace(p_cursor, end, end, p_close);
    replace(p_cursor, start, start, p_open);
    const int offset = int(p_open.size());
    select(p_cursor, start + offset - (multiline ? openingSize : 0),
           end + offset + (multiline ? closingSize : 0), reversed);
  }
}

bool unwrapBlock(QTextCursor &p_cursor, const QTextBlock &p_open, const QTextBlock &p_close,
                 QChar p_mark, const QString &p_style) {
  if (!p_open.isValid() || !p_close.isValid() || p_open.length() < 5 ||
      p_open.length() != p_close.length() || p_open.blockNumber() + 2 > p_close.blockNumber()) {
    return false;
  }
  const auto first = p_style.isEmpty() ? p_open : p_open.previous();
  if (!first.isValid() || (!p_style.isEmpty() && first.text() != p_style)) {
    return false;
  }
  const auto fence = p_open.text();
  if (!std::all_of(fence.cbegin(), fence.cend(), [p_mark](QChar p_ch) { return p_ch == p_mark; }) ||
      p_close.text() != fence) {
    return false;
  }
  // A selection spanning several blocks must not strip unrelated outer fences.
  for (auto block = p_open.next(); block != p_close; block = block.next()) {
    if (block.length() == p_open.length() && block.text() == fence) {
      return false;
    }
  }
  const bool reversed = p_cursor.position() < p_cursor.anchor();
  const int start = first.position();
  const int bodyStart = p_open.position() + p_open.length();
  const int bodyEnd = p_close.position() - 1;
  replace(p_cursor, bodyEnd, p_close.position() + p_close.length() - 1, {});
  replace(p_cursor, start, bodyStart, {});
  select(p_cursor, start, start + bodyEnd - bodyStart, reversed);
  return true;
}

void wrapBlock(QTextCursor &p_cursor, Action p_action, const QString &p_language) {
  const QChar mark = p_action == Action::Quote ? u'_' : p_action == Action::StemBlock ? u'+' : u'-';
  QString style;
  if (p_action == Action::SourceBlock) {
    style = p_language.isEmpty() ? QStringLiteral("[source]")
                                 : QStringLiteral("[source,%1]").arg(p_language);
  } else if (p_action == Action::StemBlock) {
    style = QStringLiteral("[stem]");
  }
  const auto first = p_cursor.document()->findBlock(p_cursor.selectionStart());
  const auto last = lastSelectedBlock(p_cursor);
  if (p_cursor.selectionStart() == first.position() &&
      p_cursor.selectionEnd() == last.position() + last.length() - 1 &&
      (unwrapBlock(p_cursor, style.isEmpty() ? first : first.next(), last, mark, style) ||
       unwrapBlock(p_cursor, first.previous(), last.next(), mark, style))) {
    return;
  }
  int width = 4;
  // Do not let an authored delimiter prematurely close the new block.
  for (auto block = first; block.isValid() && block.position() < p_cursor.selectionEnd();
       block = block.next()) {
    const int start = qMax(0, p_cursor.selectionStart() - block.position());
    const int end = qMin(block.length() - 1, p_cursor.selectionEnd() - block.position());
    if (end - start >= width) {
      const auto text = block.text();
      const auto part = QStringView(text).sliced(start, end - start);
      if (std::all_of(part.begin(), part.end(), [mark](QChar p_ch) { return p_ch == mark; })) {
        width = end - start + 1;
      }
    }
  }
  const QString fence(width, mark);
  if (!style.isEmpty()) {
    style += u'\n';
  }
  insertBlock(p_cursor, style + fence + u'\n', u'\n' + fence);
}

void insertMacro(QTextCursor &p_cursor, Action p_action, const QStringList &p_fields, bool p_cell) {
  auto label = p_fields[0];
  auto target = p_fields[1];
  target.replace(u'[', QStringLiteral("%5B")).replace(u']', QStringLiteral("%5D"));
  const bool inlineMacro = p_cell || p_action == Action::Link;
  if (inlineMacro) {
    if (p_cell) {
      target.replace(u'\t', QStringLiteral("%09"));
      label.replace(u'\\', QStringLiteral("\\\\"));
    }
    target.replace(u' ', QStringLiteral("%20"));
    label.replace(u']', QStringLiteral("\\]"));
  }
  if (p_action == Action::Image && label.contains(u',')) {
    label = u'"' + label.replace(u'"', QStringLiteral("\\\"")) + u'"';
  }
  if (inlineMacro) {
    const auto prefix =
        p_action == Action::Image ? QStringLiteral("image:") : QStringLiteral("link:");
    p_cursor.insertText(prefix + target + u'[' + label + u']');
  } else {
    const auto macro = QStringLiteral("image::") + target + u'[' + label + u']';
    insertBlock(p_cursor, macro, {}, int(macro.size()));
  }
}

bool validPayload(Action p_action, const QVariant &p_data) {
  switch (p_action) {
  case Action::Section:
    return p_data.typeId() == QMetaType::Int && p_data.toInt() >= 1 && p_data.toInt() <= 5;
  case Action::Checklist:
    return p_data.typeId() == QMetaType::Bool;
  case Action::Image:
  case Action::Link: {
    if (p_data.typeId() != QMetaType::QStringList) {
      return false;
    }
    const auto fields = p_data.toStringList();
    static const QRegularExpression newline(QStringLiteral("[\\r\\n\\x{2028}\\x{2029}]"));
    return fields.size() == 2 && !QStringView(fields[1]).trimmed().isEmpty() &&
           !fields[0].contains(newline) && !fields[1].contains(newline);
  }
  case Action::SourceBlock: {
    static const QRegularExpression invalid(QStringLiteral("[,\\[\\]\\s]"));
    return !p_data.isValid() ||
           (p_data.typeId() == QMetaType::QString && !p_data.toString().contains(invalid));
  }
  case Action::Table: {
    if (!p_data.isValid()) {
      return true;
    }
    const auto size = p_data.toSize();
    return p_data.typeId() == QMetaType::QSize && !size.isEmpty() &&
           qint64(size.width()) * size.height() <= 65536;
  }
  case Action::DocumentTitle:
  case Action::ClearHeading:
  case Action::Bold:
  case Action::Italic:
  case Action::Mark:
  case Action::Code:
  case Action::UnorderedList:
  case Action::OrderedList:
  case Action::Quote:
  case Action::Stem:
  case Action::StemBlock:
    return !p_data.isValid();
  }
  return false;
}

class ListEditing final : public QObject {
public:
  explicit ListEditing(VAsciiDocEditor *p_editor)
      : QObject(p_editor), m_editor(p_editor), m_edit(p_editor->getTextEdit()) {
    connect(m_edit, &VTextEdit::preKeyReturn, this,
            [this](int p_modifiers, bool *p_changed, bool *p_handled) {
              if (!*p_handled && p_modifiers == Qt::NoModifier && insert(Insertion::Split)) {
                *p_changed = *p_handled = true;
              }
            });
    connect(m_edit, &VTextEdit::openLineRequested, this,
            [this](Insertion p_where, bool *p_handled) {
              if (!*p_handled) {
                *p_handled = insert(p_where);
              }
            });
    connect(m_edit, &VTextEdit::preKeyTab, this, [this](int p_modifiers, bool *p_handled) {
      if (!*p_handled && p_modifiers == Qt::NoModifier) {
        *p_handled = nest(1);
      }
    });
    connect(m_edit, &VTextEdit::preKeyBacktab, this, [this](int p_modifiers, bool *p_handled) {
      if (!*p_handled && (p_modifiers == Qt::ShiftModifier || p_modifiers == Qt::NoModifier)) {
        *p_handled = nest(-1);
      }
    });
    // The outline publishes for every accepted source, even without tree retention.
    connect(m_editor, &VAsciiDocEditor::headingsUpdated, this, &ListEditing::rememberLine);
    connect(m_edit, &VTextEdit::cursorLineChanged, this, &ListEditing::rememberLine);
    connect(m_edit, &VTextEdit::documentAboutToChange, this, [this]() {
      disconnect(m_guard);
      m_guard = {};
      m_safeStart = -1;
    });
  }

private:
  // Only the unchanged text BEFORE this line is trusted. Edits to the list
  // body, including rapid typing between Returns, don't invalidate that fact.
  void rememberLine() {
    if (const auto doc = m_editor->currentDocument()) {
      const auto block = m_edit->textCursor().block();
      m_safeStart = doc->isVerbatim(block.blockNumber()) ? -1 : block.position();
      watchPrefix();
    }
  }

  void watchPrefix() {
    if (!m_guard) {
      m_guard =
          connect(m_edit->document(), &QTextDocument::contentsChange, this, [this](int p_pos) {
            if (p_pos < m_safeStart) {
              m_safeStart = -1;
            }
          });
    }
  }

  bool allowed(const QTextBlock &p_block) {
    if (const auto doc = m_editor->currentDocument()) {
      return !doc->isVerbatim(p_block.blockNumber());
    }
    // On a cold document, accept only a short, unambiguous prefix. An unknown
    // earlier context (including a possible open fence) waits for the parser.
    int remaining = 8192;
    int lines = 64;
    auto block = p_block;
    while (block.position() != m_safeStart && block.position() != 0) {
      block = block.previous();
      if (!block.isValid() || --lines < 0 || (remaining -= block.length()) < 0) {
        return false;
      }
      const auto text = block.text();
      const auto line = QStringView(text).trimmed();
      if (line.startsWith(u"----") || line.startsWith(u"....") || line.startsWith(u"++++") ||
          line.startsWith(u"~~~~") || line.startsWith(u"////") || line.startsWith(u"____") ||
          line.startsWith(u"|===") || line.startsWith(u",===") || line.startsWith(u'[')) {
        return false;
      }
    }
    return true;
  }

  bool insert(Insertion p_where) {
    auto cursor = m_edit->textCursor();
    const bool split = p_where == Insertion::Split;
    const auto block = cursor.block();
    if (m_edit->isReadOnly() || (split && m_edit->hasSelection()) || block.length() > 16384) {
      return false;
    }
    const auto text = block.text();
    const auto prefix = listPrefix(text);
    if (!prefix.m_depth || (split && cursor.positionInBlock() < prefix.m_end) || !allowed(block)) {
      return false;
    }
    const bool above = p_where == Insertion::Above;
    cursor.beginEditBlock();
    if (split && prefix.m_end == text.size()) {
      replace(cursor, block.position() + prefix.m_indent, cursor.position(), {});
    } else {
      auto next = text.left(prefix.m_end);
      if (prefix.m_task) {
        next[next.indexOf(u'[') + 1] = u' ';
        if (next.endsWith(u']')) {
          next += u' ';
        }
      }
      if (!above && text[prefix.m_indent].isDigit()) {
        const int digits = prefix.m_markerEnd - prefix.m_indent - 1;
        const int number = QStringView(text).sliced(prefix.m_indent, digits).toInt();
        next.replace(prefix.m_indent, digits,
                     QString::number(number + 1).rightJustified(digits, u'0'));
      }
      if (!split) {
        cursor.setPosition(block.position() + (above ? 0 : block.length() - 1));
      }
      const int position = cursor.position();
      cursor.insertBlock();
      if (above) {
        cursor.setPosition(position);
      }
      cursor.insertText(next);
    }
    cursor.endEditBlock();
    m_safeStart = cursor.block().position();
    watchPrefix();
    m_edit->setTextCursor(cursor);
    return true;
  }

  bool nest(int p_delta) {
    auto cursor = m_edit->textCursor();
    if (m_edit->isReadOnly()) {
      return false;
    }
    const auto first = cursor.document()->findBlock(cursor.selectionStart());
    const auto last = lastSelectedBlock(cursor);
    for (auto block = first; block.isValid(); block = block.next()) {
      if (block.length() > 16384 || !listPrefix(block.text()).m_depth) {
        return false;
      }
      if (block == last) {
        break;
      }
    }
    // A contiguous run of list markers cannot itself open a verbatim block.
    if (!allowed(first)) {
      return false;
    }
    m_safeStart = first.position();
    watchPrefix();
    cursor.beginEditBlock();
    editLines(cursor, [&](int p_pos, QStringView p_line, int, int) {
      const auto prefix = listPrefix(p_line);
      const int depth = prefix.m_depth + p_delta;
      if (depth >= 1 && depth <= 5) {
        replace(cursor, p_pos + prefix.m_indent, p_pos + prefix.m_markerEnd,
                QString(depth, prefix.m_ordered ? u'.' : u'*'));
      }
    });
    cursor.endEditBlock();
    m_edit->setTextCursorWithoutProjection(cursor);
    return true;
  }

  VAsciiDocEditor *m_editor;
  VTextEdit *m_edit;
  QMetaObject::Connection m_guard;
  int m_safeStart = -1;
};
} // namespace

void installEditing(VAsciiDocEditor *p_editor) { new ListEditing(p_editor); }

bool validCellAction(AsciiDocAction p_action, const QVariant &p_data) {
  switch (p_action) {
  case Action::Bold:
  case Action::Italic:
  case Action::Mark:
  case Action::Code:
  case Action::Stem:
    return validPayload(p_action, p_data);
  case Action::Link:
  case Action::Image: {
    if (!validPayload(p_action, p_data)) {
      return false;
    }
    const auto fields = p_data.toStringList();
    return !fields[0].contains(u'|') && !fields[1].contains(u'|');
  }
  default:
    return false;
  }
}

void applyCellAction(VTextEdit *p_edit, AsciiDocAction p_action, const QVariant &p_data) {
  auto cursor = p_edit->textCursor();
  cursor.beginEditBlock();
  if (p_action == Action::Link || p_action == Action::Image) {
    insertMacro(cursor, p_action, p_data.toStringList(), true);
  } else {
    formatInline(cursor, p_action, true);
  }
  cursor.endEditBlock();
  p_edit->setTextCursorWithoutProjection(cursor);
}

bool handleAction(VAsciiDocEditor *p_editor, AsciiDocAction p_action, const QVariant &p_data) {
  auto *edit = p_editor->getTextEdit();
  if (edit->isReadOnly() || edit->isViewportWidgetFocused() || !validPayload(p_action, p_data)) {
    return false;
  }
  auto cursor = edit->textCursor();
  if (edit->hasSelection()) {
    const auto &selection = edit->getSelection();
    select(cursor, selection.start(), selection.end(), cursor.position() < cursor.anchor());
  }
  p_editor->enterInsertModeIfApplicable();
  cursor.beginEditBlock();
  switch (p_action) {
  case Action::DocumentTitle:
  case Action::Section:
  case Action::ClearHeading:
  case Action::UnorderedList:
  case Action::OrderedList:
  case Action::Checklist:
    changePrefix(cursor, p_action, p_data);
    break;
  case Action::Bold:
  case Action::Italic:
  case Action::Mark:
  case Action::Code:
  case Action::Stem:
    formatInline(cursor, p_action, false);
    break;
  case Action::SourceBlock:
  case Action::Quote:
  case Action::StemBlock:
    wrapBlock(cursor, p_action, p_data.toString());
    break;
  case Action::Link:
  case Action::Image:
    insertMacro(cursor, p_action, p_data.toStringList(), false);
    break;
  case Action::Table: {
    const auto size = p_data.isValid() ? p_data.toSize() : QSize(2, 2);
    const auto row = QStringLiteral("| ").repeated(size.width()) + u'\n';
    const auto opening = QStringLiteral("|===\n");
    const auto table = opening + row.repeated(size.height()) + QStringLiteral("|===");
    insertBlock(cursor, table, {}, int(opening.size()) + 2);
    break;
  }
  }
  cursor.endEditBlock();
  edit->setTextCursorWithoutProjection(cursor);
  return true;
}
} // namespace vte::adoc

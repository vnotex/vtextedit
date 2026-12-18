#include "typstsourceeditor.h"

#include <QEvent>
#include <QFontMetricsF>
#include <QPointer>
#include <QTextBlock>
#include <QTextDocument>

#include "typsthighlighter.h"
#include <markdowneditor/documentresourcemgr.h>
#include <markdowneditor/textdocumentlayout.h>
#include <vtextedit/texteditorconfig.h>
#include <vtextedit/vtextedit.h>
#include <vtextedit/vtypsteditor.h>

using namespace vte;

namespace {
QSharedPointer<TextEditorConfig> sourceConfig(const QSharedPointer<TextEditorConfig> &p_config) {
  const auto config = p_config ? p_config : QSharedPointer<TextEditorConfig>::create();
  const auto theme = config->m_theme ? config->m_theme : TextEditorConfig::defaultTheme();
  const auto &override = theme->typstTextStyle();
  if (override.m_fontFamily.isEmpty() && override.m_fontPointSize <= 0 && !override.m_textColor &&
      !override.m_backgroundColor && !override.m_selectedTextColor &&
      !override.m_selectedBackgroundColor && !override.m_hasBold && !override.m_hasItalic &&
      !override.m_hasUnderline && !override.m_hasStrikeThrough)
    return config;

  // VTypstEditor keeps the canonical config. Specialize only this source editor,
  // so refreshes and removing the override never inherit an earlier merge.
  auto specialized = QSharedPointer<TextEditorConfig>::create(*config);
  specialized->m_theme = QSharedPointer<Theme>::create(*theme);
  auto &text = specialized->m_theme->editorStyle(Theme::Text);
  if (!override.m_fontFamily.isEmpty()) {
    text.m_fontFamilies = override.m_fontFamilies;
    text.m_fontFamily = override.m_fontFamily;
  }
  if (override.m_fontPointSize > 0)
    text.m_fontPointSize = override.m_fontPointSize;
  if (override.m_textColor)
    text.m_textColor = override.m_textColor;
  if (override.m_backgroundColor)
    text.m_backgroundColor = override.m_backgroundColor;
  if (override.m_selectedTextColor)
    text.m_selectedTextColor = override.m_selectedTextColor;
  if (override.m_selectedBackgroundColor)
    text.m_selectedBackgroundColor = override.m_selectedBackgroundColor;
  if (override.m_hasBold) {
    text.m_bold = override.m_bold;
    text.m_hasBold = true;
  }
  if (override.m_hasItalic) {
    text.m_italic = override.m_italic;
    text.m_hasItalic = true;
  }
  if (override.m_hasUnderline) {
    text.m_underline = override.m_underline;
    text.m_hasUnderline = true;
  }
  if (override.m_hasStrikeThrough) {
    text.m_strikeThrough = override.m_strikeThrough;
    text.m_hasStrikeThrough = true;
  }
  return specialized;
}

void select(QTextCursor &p_cursor, int p_start, int p_end, bool p_reversed) {
  p_cursor.setPosition(p_reversed ? p_end : p_start);
  p_cursor.setPosition(p_reversed ? p_start : p_end, QTextCursor::KeepAnchor);
}

template <typename Edit> bool editSource(TypstSourceEditor *p_source, Edit p_edit) {
  const QPointer<VTextEdit> edit(p_source->getTextEdit());
  auto cursor = edit->textCursor();
  // Vi can expose a different selection from the native caret. Capture it before changing modes.
  const auto &selection = edit->getSelections().getOverriddenSelection();
  if (selection.isValid()) {
    if (selection.end() >= cursor.document()->characterCount())
      return false;
    select(cursor, selection.start(), selection.end(), cursor.position() < cursor.anchor());
  }
  p_source->enterInsertModeIfApplicable();
  if (edit && edit->getSelections().getOverriddenSelection().isValid())
    edit->clearOverriddenSelection();
  if (!edit || edit->isReadOnly() || !edit->isEnabled())
    return false;
  cursor.beginEditBlock();
  p_edit(cursor);
  cursor.endEditBlock();
  if (!edit)
    return false;
  edit->setTextCursorWithoutProjection(cursor);
  return true;
}

void changePrefix(QTextCursor &p_cursor, TypstAction p_action, int p_level) {
  const bool heading = p_action == TypstAction::Heading;
  const auto marker = heading ? (p_level ? QString(p_level, u'=') + u' ' : QString())
                      : p_action == TypstAction::OrderedList ? QStringLiteral("+ ")
                                                             : QStringLiteral("- ");
  const int start = p_cursor.selectionStart();
  const int end = p_cursor.selectionEnd();
  auto *doc = p_cursor.document();
  const bool multiline = doc->findBlock(end).position() > start;
  // Leave both original cursor endpoints tracking their text. Edit backwards to keep the
  // start offset stable and exclude a trailing selection endpoint at column zero.
  auto edit = p_cursor;
  auto block = doc->findBlock(end - int(p_cursor.hasSelection()));
  for (; block.isValid() && block.position() + block.length() > start; block = block.previous()) {
    const auto text = block.text();
    int indent = 0;
    while (indent < text.size() && text[indent].isSpace())
      ++indent;
    if (multiline && indent == text.size())
      continue;
    const auto line = QStringView(text).sliced(indent);
    int width = 0;
    if (heading) {
      while (width < line.size() && line[width] == u'=')
        ++width;
    } else if (line.startsWith(u'+') || line.startsWith(u'-')) {
      width = 1;
    }
    if (width && width < line.size())
      width = line[width].isSpace() ? width + 1 : 0;
    const bool remove = !heading && width && line.front() == marker.front();
    if (heading && width == marker.size() && line.first(width) == marker)
      continue;
    const int pos = block.position() + indent;
    select(edit, pos, pos + width, false);
    if (remove || marker.isEmpty())
      edit.removeSelectedText();
    else
      edit.insertText(marker);
  }
}

// Change only the delimiters, not the selected source (including paragraph boundaries).
void wrap(QTextCursor &p_cursor, const QString &p_open, const QString &p_close) {
  const int start = p_cursor.selectionStart();
  const int end = p_cursor.selectionEnd();
  const bool reversed = p_cursor.position() < p_cursor.anchor();
  p_cursor.setPosition(end);
  p_cursor.insertText(p_close);
  p_cursor.setPosition(start);
  p_cursor.insertText(p_open);
  select(p_cursor, start + int(p_open.size()), end + int(p_open.size()), reversed);
}

bool matches(const QTextDocument *p_doc, int p_pos, QStringView p_token) {
  if (p_pos < 0 || p_pos + p_token.size() >= p_doc->characterCount())
    return false;
  for (const auto ch : p_token) {
    const auto actual = p_doc->characterAt(p_pos++);
    if (actual != ch && !(ch == u'\n' && actual == QChar::ParagraphSeparator))
      return false;
  }
  return true;
}

bool unwrap(QTextCursor &p_cursor, const QString &p_open, const QString &p_close) {
  const auto *doc = p_cursor.document();
  const int left = int(p_open.size());
  const int right = int(p_close.size());
  int start = p_cursor.selectionStart();
  int end = p_cursor.selectionEnd();
  // Accept both the body selected by wrap() and a manually selected complete expression.
  if (!matches(doc, start - left, p_open) || !matches(doc, end, p_close)) {
    if (end - start < left + right || !matches(doc, start, p_open) ||
        !matches(doc, end - right, p_close))
      return false;
    start += left;
    end -= right;
  }
  const auto escaped = [doc](int p_pos) {
    int count = 0;
    while (p_pos > 0 && doc->characterAt(--p_pos) == u'\\')
      ++count;
    return count % 2 != 0;
  };
  // An escaped opener is literal source. Backslashes inside raw spans do not escape ticks.
  if (escaped(start - left) || (!p_open.startsWith(u'`') && escaped(end)))
    return false;
  if (p_open == QLatin1String("*") || p_open == QLatin1String("_")) {
    const auto literal = [doc](int p_pos) {
      return p_pos > 0 && doc->characterAt(p_pos - 1).isLetterOrNumber() &&
             doc->characterAt(p_pos + 1).isLetterOrNumber();
    };
    if (literal(start - left) || literal(end))
      return false;
  }
  // Two neighbouring expressions are not one wrapper. Never peel one tick off a fence.
  if (p_open.startsWith(u'`') && ((start > left && doc->characterAt(start - left - 1) == u'`') ||
                                  doc->characterAt(end + right) == u'`'))
    return false;
  auto body = p_cursor;
  select(body, start, end, false);
  const auto text = body.selectedText();
  if (p_close == QLatin1String("]")) {
    int depth = 0;
    for (int i = 0; i < text.size(); ++i) {
      if (text[i] == u'\\')
        ++i;
      else if (text[i] == u'[')
        ++depth;
      else if (text[i] == u']' && --depth < 0)
        return false;
    }
    if (depth)
      return false;
  } else if (text.contains(QStringView(p_open).trimmed())) {
    return false;
  }
  const bool reversed = p_cursor.position() < p_cursor.anchor();
  select(p_cursor, end, end + right, false);
  p_cursor.removeSelectedText();
  select(p_cursor, start - left, start, false);
  p_cursor.removeSelectedText();
  select(p_cursor, start - left, end - left, reversed);
  return true;
}

void formatCode(QTextCursor &p_cursor, bool p_block) {
  const auto text = p_cursor.selectedText();
  int longest = 0;
  int run = 0;
  for (const auto ch : text) {
    run = ch == u'`' ? run + 1 : 0;
    longest = qMax(longest, run);
  }
  // Raw spans containing backticks need a longer fence and spaces instead of a language tag.
  const auto fence = [p_block](int p_width) {
    QString open(p_width, u'`');
    QString close = open;
    if (p_width >= 3) {
      const QChar separator = p_block ? u'\n' : u' ';
      open += separator;
      close.prepend(separator);
    }
    return qMakePair(open, close);
  };
  if (run >= 3 || (!p_block && run == 1)) {
    const auto existing = fence(run);
    if (unwrap(p_cursor, existing.first, existing.second))
      return;
  }
  const auto marks = fence(p_block || longest ? qMax(3, longest + 1) : 1);
  if (!unwrap(p_cursor, marks.first, marks.second))
    wrap(p_cursor, marks.first, marks.second);
}

void formatMarkup(QTextCursor &p_cursor, TypstAction p_action, const QString &p_open,
                  const QString &p_close) {
  if (unwrap(p_cursor, p_open, p_close))
    return;
  if (p_action == TypstAction::Bold || p_action == TypstAction::Italic) {
    const auto function =
        p_action == TypstAction::Bold ? QStringLiteral("#strong[") : QStringLiteral("#emph[");
    const auto close = QStringLiteral("]");
    if (unwrap(p_cursor, function, close))
      return;
    // Typst treats emphasis delimiters between alphanumerics as literal punctuation.
    const auto *doc = p_cursor.document();
    const auto insideWord = [doc](int p_pos) {
      return p_pos > 0 && doc->characterAt(p_pos - 1).isLetterOrNumber() &&
             doc->characterAt(p_pos).isLetterOrNumber();
    };
    if (insideWord(p_cursor.selectionStart()) || insideWord(p_cursor.selectionEnd()) ||
        p_cursor.selectedText().contains(p_open)) {
      wrap(p_cursor, function, close);
      return;
    }
  }
  wrap(p_cursor, p_open, p_close);
}
} // namespace

TypstSourceEditor::TypstSourceEditor(const QSharedPointer<TextEditorConfig> &p_config,
                                     const QSharedPointer<TextEditorParameters> &p_parameters,
                                     QWidget *p_parent)
    : VTextEditor(sourceConfig(p_config), p_parameters, p_parent) {
  // The document owns the layout and can outlive this subclass's members. Tie
  // the empty resource manager to layout destruction, not editor destruction.
  const auto resources = QSharedPointer<DocumentResourceMgr>::create();
  auto layout = new TextDocumentLayout(document(), resources.data());
  connect(layout, &QObject::destroyed, [resources]() {});
  layout->setPreviewEnabled(true);
  // Installing a layout can reset Qt's native cursor width after Vi has hidden it.
  const int cursorWidth = m_textEdit->cursorWidth();
  layout->setCursorWidth(cursorWidth);
  document()->setDocumentLayout(layout);
  m_textEdit->QTextEdit::setCursorWidth(cursorWidth);
  connect(m_textEdit, &VTextEdit::cursorWidthChanged, this,
          [this]() { typstLayout()->setCursorWidth(m_textEdit->cursorWidth()); });

  delete m_highlighter;
  m_highlighter = new TypstHighlighter(document(), getConfig());
  connect(typstHighlighter(), &TypstHighlighter::highlightingUpdated, m_textEdit,
          &VTextEdit::updateCursorWidth);
  updateSpellCheck();

  m_geometryTimer.setSingleShot(true);
  connect(&m_geometryTimer, &QTimer::timeout, this, &TypstSourceEditor::refreshGeometry);
  connect(layout, &TextDocumentLayout::becameIdle, this, [this]() {
    if (m_geometryPending)
      m_geometryTimer.start(0);
  });
  m_textEdit->installEventFilter(this);
  refreshGeometry();
  emit syntaxChanged();
}

TypstSourceEditor::~TypstSourceEditor() = default;

void TypstSourceEditor::setSyntax(const QString &p_syntax) {
  Q_UNUSED(p_syntax);
  // The protected seam installs the sole highlighter after the base ctor.
}

QString TypstSourceEditor::getSyntax() const { return QStringLiteral("Typst"); }

TextDocumentLayout *TypstSourceEditor::typstLayout() const {
  return static_cast<TextDocumentLayout *>(document()->documentLayout());
}

TypstHighlighter *TypstSourceEditor::typstHighlighter() const {
  return static_cast<TypstHighlighter *>(m_highlighter);
}

bool TypstSourceEditor::handleTypeAction(TypstAction p_action, int p_level) {
  using Action = TypstAction;
  const auto markup = [&](const QString &p_open, const QString &p_close) {
    return editSource(
        this, [&](QTextCursor &p_cursor) { formatMarkup(p_cursor, p_action, p_open, p_close); });
  };
  switch (p_action) {
  case Action::Heading:
    if (p_level < 0 || p_level > 6)
      return false;
    Q_FALLTHROUGH();
  case Action::UnorderedList:
  case Action::OrderedList:
    return editSource(this,
                      [&](QTextCursor &p_cursor) { changePrefix(p_cursor, p_action, p_level); });
  case Action::Bold:
    return markup(QStringLiteral("*"), QStringLiteral("*"));
  case Action::Italic:
    return markup(QStringLiteral("_"), QStringLiteral("_"));
  case Action::Strikethrough:
    return markup(QStringLiteral("#strike["), QStringLiteral("]"));
  case Action::Mark:
    return markup(QStringLiteral("#highlight["), QStringLiteral("]"));
  case Action::Quote:
    return markup(QStringLiteral("#quote(block: true)["), QStringLiteral("]"));
  case Action::Math:
    return markup(QStringLiteral("$"), QStringLiteral("$"));
  case Action::MathBlock:
    return markup(QStringLiteral("$\n"), QStringLiteral("\n$"));
  case Action::Code:
  case Action::CodeBlock:
    return editSource(
        this, [&](QTextCursor &p_cursor) { formatCode(p_cursor, p_action == Action::CodeBlock); });
  }
  return false;
}

bool TypstSourceEditor::insertTable(int p_bodyRows, int p_columns, Qt::Alignment p_alignment) {
  if (p_bodyRows < 0 || p_bodyRows > 1000 || p_columns < 1 || p_columns > 1000 ||
      (p_bodyRows + 1) * p_columns > 65536)
    return false;
  QString align;
  if (p_alignment == Qt::AlignLeft)
    align = QStringLiteral("left");
  else if (p_alignment == Qt::AlignHCenter)
    align = QStringLiteral("center");
  else if (p_alignment == Qt::AlignRight)
    align = QStringLiteral("right");
  else if (p_alignment)
    return false;

  auto open = QStringLiteral("#table(\n  columns: %1,\n").arg(p_columns);
  if (!align.isEmpty())
    open += QStringLiteral("  align: %1,\n").arg(align);
  open += QStringLiteral("  table.header([");
  const auto rest = QStringLiteral(", []").repeated(p_columns - 1);
  QString close = u']' + rest + QStringLiteral("),\n");
  if (p_bodyRows) {
    const auto row = QStringLiteral("  []") + rest + QStringLiteral(",\n");
    close.reserve(close.size() + p_bodyRows * row.size() + 1);
    for (int i = 0; i < p_bodyRows; ++i)
      close += row;
  }
  close += u')';
  return editSource(this, [&](QTextCursor &p_cursor) { wrap(p_cursor, open, close); });
}

void TypstSourceEditor::applyConfig(const QSharedPointer<TextEditorConfig> &p_config) {
  const int delta = zoomDelta();
  VTextEditor::zoom(0);
  const auto &previous = getConfig().m_theme->typstTextStyle();
  if (!previous.m_fontFamily.isEmpty() || previous.m_textColor || previous.m_backgroundColor ||
      previous.m_selectedTextColor || previous.m_selectedBackgroundColor) {
    // The base editor reads unspecified font/palette properties from the widget.
    // Remove our old stylesheet first so omitted generic properties inherit the
    // unstyled widget, rather than retaining the previous Typst override.
    setStyleSheet(QString());
    m_textEdit->viewport()->setStyleSheet(QString());
  }
  VTextEditor::setConfig(sourceConfig(p_config));
  VTextEditor::zoom(delta);
  typstHighlighter()->refreshTheme(getConfig(), editorFontPointSize() - baseEditorFontPointSize());
  refreshGeometry();
}

void TypstSourceEditor::zoom(int p_delta) {
  VTextEditor::zoom(p_delta);
  refreshGeometry();
}

void TypstSourceEditor::refreshGeometry() {
  auto layout = typstLayout();
  if (layout->isBusy()) {
    m_geometryPending = true;
    layout->requestIdleNotification();
    return;
  }
  m_geometryPending = false;
  // TextDocumentLayout consumes the document's default font/text option and
  // margin; unlike QTextDocumentLayout it uses explicit leading for spacing.
  const QFontMetricsF metrics(m_textEdit->font(), m_textEdit);
  m_textEdit->setSpaceWidth(metrics.horizontalAdvance(QLatin1Char(' ')));
  m_textEdit->setTabStopWidthInSpaces(qMax(1, getConfig().m_tabStopWidth));
  const qreal leading = metrics.lineSpacing() * (qMax(1.0, getConfig().m_lineSpacing) - 1.0);
  if (!qFuzzyCompare(layout->getLeadingSpaceOfLine() + 1, leading + 1)) {
    layout->setLeadingSpaceOfLine(leading);
    layout->relayout();
  }
  m_textEdit->updateCursorWidth();
}

bool TypstSourceEditor::eventFilter(QObject *p_object, QEvent *p_event) {
  if (p_object == m_textEdit && m_highlighter &&
      (p_event->type() == QEvent::FontChange || p_event->type() == QEvent::PaletteChange ||
       p_event->type() == QEvent::StyleChange)) {
    typstHighlighter()->refreshTheme(getConfig(),
                                     editorFontPointSize() - baseEditorFontPointSize());
    m_geometryTimer.start(0);
  }
  return VTextEditor::eventFilter(p_object, p_event);
}

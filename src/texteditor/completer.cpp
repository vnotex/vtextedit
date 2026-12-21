#include "completer.h"

#include <QAbstractItemView>
#include <QDebug>
#include <QKeyEvent>
#include <QScrollBar>
#include <QStringList>
#include <QStringListModel>
#include <QStyledItemDelegate>
#include <QTextBlock>
#include <QTextDocument>
#include <QTextEdit>
#include <QTimer>

using namespace vte;

const char *Completer::c_popupProperty = "Popup.Completer.vte";

Completer::Completer(QObject *p_parent) : QCompleter(p_parent) {
  m_model = new QStringListModel(this);
  setModel(m_model);

  popup()->installEventFilter(this);
  popup()->setProperty(c_popupProperty, true);
  popup()->setItemDelegate(new QStyledItemDelegate(this));
  connect(this, QOverload<const QString &>::of(&QCompleter::activated), this,
          &Completer::acceptCompletion);
}

QPair<int, int> Completer::findCompletionPrefix(CompleterInterface *p_interface) {
  // Find beginning of the word.
  auto cursor = p_interface->textCursor();
  auto block = cursor.block();
  auto text = block.text();

  int pib = cursor.positionInBlock();
  int wordStart = pib;
  if (pib >= text.size() || (!text[pib].isLetterOrNumber() && text[pib] != QLatin1Char('_'))) {
    --pib;
  }
  while (pib >= 0 && (text[pib].isLetterOrNumber() || text[pib] == QLatin1Char('_'))) {
    wordStart = pib;
    --pib;
  }

  // Find end of current word.
  pib = cursor.positionInBlock();
  int wordEnd = pib - 1;
  while (pib < text.size() && (text[pib].isLetterOrNumber() || text[pib] == QLatin1Char('_'))) {
    wordEnd = pib;
    ++pib;
  }

  // Now [wordStart, wordEnd] is the prefix word.
  const int position = block.position();
  return qMakePair(position + wordStart, position + wordEnd + 1);
}

QStringList Completer::generateCompletionCandidates(CompleterInterface *p_interface,
                                                    int p_wordStart, int p_wordEnd,
                                                    bool p_reversed) {
  const QString contents = p_interface->contents();
  QRegularExpression reg("\\W+");
  QStringList above = contents.left(p_wordStart).split(reg, Qt::SkipEmptyParts);
  QStringList below = contents.mid(p_wordEnd).split(reg, Qt::SkipEmptyParts);

  // It differs in order regarding duplicates.
  if (p_reversed) {
    QStringList rev;
    rev.reserve(above.size() + below.size());
    for (auto it = above.rbegin(); it != above.rend(); ++it) {
      rev.append(*it);
    }

    for (auto it = below.rbegin(); it != below.rend(); ++it) {
      rev.append(*it);
    }

    rev.removeDuplicates();

    QStringList res;
    res.reserve(rev.size());
    for (auto it = rev.rbegin(); it != rev.rend(); ++it) {
      res.append(*it);
    }

    return res;
  } else {
    // below + above.
    below.append(above);
    below.removeDuplicates();
    return below;
  }
}

static Qt::CaseSensitivity completionCaseSensitivity(const QString &p_prefix) {
  bool upperCase = false;
  for (int i = 0; i < p_prefix.size(); ++i) {
    if (p_prefix[i].isUpper()) {
      upperCase = true;
      break;
    }
  }
  return upperCase ? Qt::CaseSensitive : Qt::CaseInsensitive;
}

void Completer::triggerCompletion(CompleterInterface *p_interface, const QStringList &p_candidates,
                                  const QPair<int, int> &p_prefixRange, Mode p_mode,
                                  const QRect &p_popupRect, bool p_sorted) {
  if (m_interface)
    finishCompletion();
  m_mode = p_mode;
  m_interface = p_interface;
  connect(m_interface->document(), &QTextDocument::contentsChange, this,
          &Completer::handleContentsChange);
  m_prefixRange = p_prefixRange;

  setWidget(m_interface->widget());
  if (m_mode == Mode::Supplied) {
    m_cursorConnection =
        connect(m_interface->widget(), &QTextEdit::cursorPositionChanged, this, [this]() {
          const auto cursor = m_interface->textCursor();
          if (cursor.hasSelection() || cursor.position() != m_prefixRange.second) {
            finishCompletion();
          } else if (popup()->isVisible()) {
            // The layout has caught up with contentsChange. Recompute both the
            // visible row count and the anchor, including wrapping and scrolling.
            complete(
                m_caretRelativePopup.translated(m_interface->widget()->cursorRect().topLeft()));
            selectRow(0);
          }
        });
  }

  setModelSorting(p_sorted ? CaseInsensitivelySortedModel : UnsortedModel);
  m_model->setStringList(p_candidates);

  const auto prefix = m_interface->getText(p_prefixRange.first, p_prefixRange.second);

  // MUST set before setCompletionPrefix().
  setCaseSensitivity(m_mode == Mode::Supplied ? Qt::CaseInsensitive
                                              : completionCaseSensitivity(prefix));

  setCompletionPrefix(prefix);

  if (!setCurrentRow(0) || (currentCompletion() == prefix && completionCount() == 1)) {
    finishCompletion();
    return;
  }

  auto pu = popup();
  auto rt(p_popupRect);
  if (m_mode != Mode::Supplied || rt.width() <= 1) {
    const int extraWidth =
        (int)(pu->verticalScrollBar()->sizeHint().width() * (m_interface->scaleFactor() + 1));
    rt.setWidth(pu->sizeHintForColumn(0) + extraWidth);
  }
  if (m_mode == Mode::Supplied) {
    m_caretRelativePopup = rt.translated(-m_interface->widget()->cursorRect().topLeft());
  }
  complete(rt);
  selectRow(m_mode == Mode::ReverseWord ? completionCount() - 1 : 0);
}

void Completer::finishCompletion() {
  cleanUp();
  popup()->hide();
}

bool Completer::selectRow(int p_row) {
  // setCurrentRow() won't select the model index but currentIndex() is updated.
  if (setCurrentRow(p_row)) {
    selectIndex(currentIndex());
    return true;
  }

  return false;
}

void Completer::selectIndex(QModelIndex p_index) {
  auto pu = popup();
  if (!pu) {
    return;
  }

  if (!p_index.isValid()) {
    pu->selectionModel()->clear();
  } else {
    pu->selectionModel()->setCurrentIndex(p_index, QItemSelectionModel::ClearAndSelect);
  }

  p_index = pu->selectionModel()->currentIndex();
  if (!p_index.isValid()) {
    pu->scrollToTop();
  } else {
    pu->scrollTo(p_index);
  }
}

bool Completer::eventFilter(QObject *p_obj, QEvent *p_eve) {
  if (!m_interface) {
    return QCompleter::eventFilter(p_obj, p_eve);
  }
  if (p_obj == widget() && p_eve->type() == QEvent::KeyPress && !popup()->isVisible()) {
    cleanUp();
    return false;
  }
  if (p_obj == widget() &&
      (p_eve->type() == QEvent::Hide || p_eve->type() == QEvent::ReadOnlyChange ||
       (p_eve->type() == QEvent::FocusOut &&
        static_cast<QFocusEvent *>(p_eve)->reason() != Qt::PopupFocusReason) ||
       (m_mode == Mode::Supplied && p_eve->type() == QEvent::InputMethod))) {
    finishCompletion();
  }
  if (p_obj != popup() && p_eve->type() != QEvent::KeyPress) {
    return QCompleter::eventFilter(p_obj, p_eve);
  }

  switch (p_eve->type()) {
  case QEvent::Hide: {
    // A click can emit activated() after Hide. Keep the binding for that signal,
    // but never detach a newer session opened in the same event-loop turn.
    QTimer::singleShot(0, this, [this]() {
      if (!popup()->isVisible())
        cleanUp();
    });
    break;
  }

  case QEvent::KeyPress: {
    auto keyEvent = static_cast<QKeyEvent *>(p_eve);
    if (m_mode == Mode::Supplied && !(keyEvent->modifiers() & ~Qt::KeypadModifier)) {
      switch (keyEvent->key()) {
      case Qt::Key_Return:
      case Qt::Key_Enter:
      case Qt::Key_Tab:
        execute();
        return true;
      case Qt::Key_Escape:
        finishCompletion();
        return true;
      }
    }
    if (keyEvent->modifiers() == Qt::NoModifier) {
      switch (keyEvent->key()) {
      case Qt::Key_Down:
        next(false);
        keyEvent->accept();
        return true;

      case Qt::Key_Up:
        next(true);
        keyEvent->accept();
        return true;

      default:
        break;
      }
    }
    break;
  }

  default:
    break;
  }

  return QCompleter::eventFilter(p_obj, p_eve);
}

bool Completer::isActive(CompleterInterface *p_interface) const {
  return owns(p_interface) && popup()->isVisible();
}

void Completer::next(bool p_reversed) {
  QModelIndex curIndex = popup()->currentIndex();
  if (m_mode == Mode::Supplied) {
    const int row = curIndex.row() + (p_reversed ? -1 : 1);
    if (row >= 0)
      selectRow(row);
    return;
  }
  if (p_reversed) {
    if (curIndex.isValid()) {
      int row = curIndex.row();
      if (row == 0) {
        selectIndex(QModelIndex());
      } else {
        selectRow(row - 1);
      }
    } else {
      selectRow(completionCount() - 1);
    }
  } else {
    if (curIndex.isValid()) {
      int row = curIndex.row();
      if (!selectRow(row + 1)) {
        selectIndex(QModelIndex());
      }
    } else {
      selectRow(0);
    }
  }
}

void Completer::cleanUp() {
  if (!m_interface)
    return;
  disconnect(m_interface->document(), &QTextDocument::contentsChange, this,
             &Completer::handleContentsChange);
  disconnect(m_cursorConnection);
  m_interface = nullptr;
  // Qt temporarily removes and reinstalls its widget filter when forwarding keys.
  QTimer::singleShot(0, this, [this]() {
    if (!m_interface)
      setWidget(nullptr);
  });
}

void Completer::updateCompletionPrefix() {
  auto prefix = m_interface->getText(m_prefixRange.first, m_prefixRange.second);
  setCompletionPrefix(prefix);

  const int count = completionCount();
  if (count == 0 || (count == 1 && currentCompletion() == prefix)) {
    finishCompletion();
  } else if (m_mode == Mode::Supplied || count == 1) {
    selectRow(0);
  }
}

void Completer::handleContentsChange(int p_position, int p_charsRemoved, int p_charsAdded) {
  if (!m_interface) {
    return;
  }

  if (!p_charsRemoved && !p_charsAdded)
    return;
  if (p_position + p_charsRemoved != m_prefixRange.second || (p_charsAdded && p_charsRemoved) ||
      (p_charsRemoved && p_position <= m_prefixRange.first) ||
      (m_mode != Mode::Supplied && p_charsAdded + p_charsRemoved != 1)) {
    finishCompletion();
    return;
  }
  m_prefixRange.second = p_position + p_charsAdded;
  updateCompletionPrefix();
}

void Completer::execute() {
  acceptCompletion(m_mode == Mode::Supplied ? popup()->currentIndex().data().toString()
                                            : currentCompletion());
}

void Completer::acceptCompletion(const QString &p_completion) {
  if (!m_interface)
    return;
  auto *interface = m_interface;
  const auto range = m_prefixRange;
  const auto cursor = interface->textCursor();
  const bool valid = !p_completion.isEmpty() && !interface->widget()->isReadOnly() &&
                     (m_mode != Mode::Supplied ||
                      (!cursor.hasSelection() && cursor.position() == range.second &&
                       interface->getText(range.first, range.second) == completionPrefix() &&
                       p_completion.startsWith(completionPrefix(), caseSensitivity())));
  finishCompletion();
  if (valid)
    interface->insertCompletion(range.first, range.second, p_completion);
}

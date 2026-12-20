/*  This file is part of the KDE libraries and the Kate part.
 *
 *  Copyright (C) 2013-2016 Simon St James <kdedevel@etotheipiplusone.com>
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Library General Public
 *  License as published by the Free Software Foundation; either
 *  version 2 of the License, or (at your option) any later version.
 *
 *  This library is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *  Library General Public License for more details.
 *
 *  You should have received a copy of the GNU Library General Public License
 *  along with this library; see the file COPYING.LIB.  If not, write to
 *  the Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
 *  Boston, MA 02110-1301, USA.
 */

#include <katevi/emulatedcommandbar.h>

#include "commandmode.h"
#include "completer.h"
#include "substitute.h"
#include <katevi/global.h>
#include <katevi/globalstate.h>
#include <katevi/inputmodemanager.h>
#include <katevi/interface/katevieditorinterface.h>
#include <katevi/interface/kateviinputmode.h>
#include <keyparser.h>
#include <modes/normalvimode.h>

#include <history.h>

#include <registers.h>
#include <searcher.h>

#include <QAbstractScrollArea>
#include <QApplication>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QPointer>
#include <QScopedValueRollback>
#include <QScrollBar>
#include <QTimer>
#include <QVBoxLayout>

using namespace KateVi;

namespace {
QString unsupportedCommandMessage(const QString &command) {
  return EmulatedCommandBar::tr("Unsupported command: %1").arg(command);
}

QString wrapMessage(bool backwards) {
  return backwards ? EmulatedCommandBar::tr("Search wrapped to bottom")
                   : EmulatedCommandBar::tr("Search wrapped to top");
}

bool isCancelKey(const QKeyEvent *event) {
  return (event->modifiers() == Qt::NoModifier && event->key() == Qt::Key_Escape) ||
         (event->modifiers() == Qt::ControlModifier &&
          (event->key() == Qt::Key_C || event->key() == Qt::Key_BracketLeft));
}

/**
 * @return \a originalRegex but escaped in such a way that a Qt regex search for
 * the resulting string will match the string \a originalRegex.
 */
QString escapedForSearchingAsLiteral(const QString &originalQtRegex) {
  QString escapedForSearchingAsLiteral = originalQtRegex;
  escapedForSearchingAsLiteral.replace(QLatin1Char('\\'), QLatin1String("\\\\"));
  escapedForSearchingAsLiteral.replace(QLatin1Char('$'), QLatin1String("\\$"));
  escapedForSearchingAsLiteral.replace(QLatin1Char('^'), QLatin1String("\\^"));
  escapedForSearchingAsLiteral.replace(QLatin1Char('.'), QLatin1String("\\."));
  escapedForSearchingAsLiteral.replace(QLatin1Char('*'), QLatin1String("\\*"));
  escapedForSearchingAsLiteral.replace(QLatin1Char('/'), QLatin1String("\\/"));
  escapedForSearchingAsLiteral.replace(QLatin1Char('['), QLatin1String("\\["));
  escapedForSearchingAsLiteral.replace(QLatin1Char(']'), QLatin1String("\\]"));
  escapedForSearchingAsLiteral.replace(QLatin1Char('\n'), QLatin1String("\\n"));
  return escapedForSearchingAsLiteral;
}
} // namespace

class KateVi::SearchMode : public ActiveMode {
public:
  SearchMode(EmulatedCommandBar *p_bar, InputModeManager *p_manager, QLineEdit *p_edit)
      : ActiveMode(p_bar, nullptr, p_manager), m_edit(p_edit) {}

  void init(bool p_backwards) {
    m_origin = editorInterface()->cursorPosition();
    if (auto area = qobject_cast<QAbstractScrollArea *>(editorInterface()->focusProxy())) {
      m_scroll = QPoint(area->horizontalScrollBar()->value(), area->verticalScrollBar()->value());
    }
    m_params.isBackwards = p_backwards;
    m_count = viInputModeManager()->getCurrentViModeHandler()->getCount();
    viInputModeManager()->searcher()->beginPreview();
  }

  bool handleKeyPress(const QKeyEvent *p_event) Q_DECL_OVERRIDE {
    Q_UNUSED(p_event);
    return false;
  }

  void editTextChanged(const QString &p_text) Q_DECL_OVERRIDE {
    auto searcher = viInputModeManager()->searcher();
    QString message;
    if (p_text.isEmpty()) {
      searcher->clearHighlights();
      restoreOrigin();
    } else {
      message = search(p_text, false);
      if (message.isEmpty() && searcher->wrapped()) {
        message = wrapMessage(m_params.isBackwards);
      }
    }
    auto feedback = emulatedCommandBar()->m_exitStatusMessageDisplay;
    feedback->setText(message);
    feedback->setVisible(!message.isEmpty());
  }

  void completionChosen() Q_DECL_OVERRIDE {
    auto searcher = viInputModeManager()->searcher();
    const QString pattern =
        m_edit->text().isEmpty() ? searcher->getLastSearchPattern() : m_edit->text();
    const QString error = pattern.isEmpty() ? EmulatedCommandBar::tr("No previous search pattern")
                                            : search(pattern, true);
    const bool backwards = m_params.isBackwards;
    const bool wrapped = searcher->wrapped();
    QPointer<EmulatedCommandBar> bar = emulatedCommandBar();
    if (!bar->isActive()) {
      return;
    }
    // Closing dispatches the operator's synthetic key and returns focus before
    // any passive feedback is shown. Either step can change the active host.
    bar->m_wasAborted = !error.isEmpty();
    emit bar->hideMe();
    if (!bar || bar->isActive()) {
      return;
    }
    if (error.isEmpty()) {
      bar->showSearchResult(wrapped, backwards);
    } else {
      bar->showStatusMessage(error);
    }
  }

  CompletionStartParams
  completionInvoked(Completer::CompletionInvocation p_invocation) Q_DECL_OVERRIDE {
    Q_UNUSED(p_invocation);
    const auto &history = viInputModeManager()->globalState()->searchHistory()->items();
    return history.isEmpty() ? CompletionStartParams::invalid()
                             : CompletionStartParams::createModeSpecific(history, 0);
  }

  void deactivate(bool p_wasAborted) Q_DECL_OVERRIDE {
    QScopedValueRollback<bool> sending(m_sendingSyntheticSearchCompletedKeypress, true);
    const bool success = !p_wasAborted;
    if (!success) {
      restoreOrigin();
    }
    viInputModeManager()->searcher()->endPreview(success);
    QKeyEvent event(QEvent::KeyPress, success ? Qt::Key_Enter : Qt::Key_Escape, Qt::NoModifier,
                    success ? QStringLiteral("\r") : QString());
    viInputModeManager()->handleKeyPress(&event);
  }

  bool isSendingSyntheticSearchCompletedKeypress() const {
    return m_sendingSyntheticSearchCompletedKeypress;
  }

private:
  QString search(const QString &p_pattern, bool p_commit) {
    m_params.pattern = p_pattern;
    auto searcher = viInputModeManager()->searcher();
    const auto match = searcher->findPattern(m_params, m_origin, m_count, p_commit);
    if (match.isValid() && moveTo(match.start())) {
      return {};
    }
    if (!p_commit) {
      restoreOrigin();
    }
    return searcher->invalidPattern() ? EmulatedCommandBar::tr("Invalid regular expression")
                                      : EmulatedCommandBar::tr("Pattern not found");
  }

  void restoreOrigin() {
    if (editorInterface()->cursorPosition() != m_origin) {
      moveTo(m_origin);
    }
    if (auto area = qobject_cast<QAbstractScrollArea *>(editorInterface()->focusProxy())) {
      area->horizontalScrollBar()->setValue(m_scroll.x());
      area->verticalScrollBar()->setValue(m_scroll.y());
    }
  }

  bool moveTo(const KateViI::Cursor &p_cursor) {
    viInputModeManager()->getCurrentViModeHandler()->goToPos(Range(p_cursor, ExclusiveMotion));
    return editorInterface()->cursorPosition() == p_cursor;
  }

  QLineEdit *m_edit;
  KateViI::Cursor m_origin;
  Searcher::SearchParams m_params;
  QPoint m_scroll;
  int m_count = 1;
  bool m_sendingSyntheticSearchCompletedKeypress = false;
};

EmulatedCommandBar::EmulatedCommandBar(KateViI::KateViInputMode *viInputMode,
                                       InputModeManager *viInputModeManager, QWidget *parent)
    : QWidget(parent), m_viInputMode(viInputMode), m_viInputModeManager(viInputModeManager),
      m_interface(viInputModeManager->editorInterface()) {
  QHBoxLayout *layout = new QHBoxLayout(this);
  layout->setContentsMargins(0, 0, 0, 0);

  createAndAddBarTypeIndicator(layout);

  createAndAddEditWidget(layout);

  createAndAddExitStatusMessageDisplay(layout);

  createAndInitExitStatusMessageDisplayTimer();

  createAndAddWaitingForRegisterIndicator(layout);

  m_completer.reset(new Completer(this, m_interface, m_edit));

  m_searchMode.reset(new SearchMode(this, m_viInputModeManager, m_edit));
  m_commandMode.reset(new CommandMode(this, m_viInputModeManager, m_edit));
}

EmulatedCommandBar::~EmulatedCommandBar() {}

void EmulatedCommandBar::init(EmulatedCommandBar::Mode mode, const QString &initialText) {
  if (m_isActive) {
    // A prompt owns key dispatch until its host has closed it. Do not dispatch a
    // synthetic cancellation or start a second prompt from a focus callback.
    return;
  }
  m_showingSearchResult = false;
  setSearchCount(0, 0);
  m_isActive = true;
  m_wasAborted = true;
  m_waitingForRegister = false;
  m_insertedTextShouldBeEscapedForSearchingAsLiteral = false;
  m_waitingForRegisterIndicator->hide();
  m_exitStatusMessageDisplay->hide();
  m_exitStatusMessageDisplayHideTimer->stop();
  showBarTypeIndicator(mode);

  if (mode == SearchBackward || mode == SearchForward) {
    m_currentMode = m_searchMode.data();
    m_searchMode->init(mode == SearchBackward);
  } else {
    m_currentMode = m_commandMode.data();
  }
  m_completer->setCurrentMode(m_currentMode);

  const bool unchanged = m_edit->text() == initialText;
  m_edit->show();
  m_edit->setText(initialText);
  if (unchanged) {
    editTextChanged(initialText);
  }
  // Revealing the slot may synchronously replace the host's transient message.
  // A missing host still needs a synthetic Escape for a pending operator.
  if (!parentWidget()) {
    closed();
    return;
  }
  QPointer<EmulatedCommandBar> guard(this);
  emit promptOpened();
  if (!guard || !m_isActive) {
    return;
  }
  QPointer<QWidget> editor = m_interface->focusProxy();
  if (!parentWidget()->parentWidget() || !m_edit->isVisible() || !m_edit->isEnabled() || !editor ||
      !editor->isVisible()) {
    emit hideMe();
    return;
  }
  // setFocus() is synchronous. Pumping the event loop here lets an unrelated
  // key, mode switch or queued deletion run inside the initiating keypress.
  m_edit->setFocus();
  if (!guard || !m_isActive) {
    return;
  }
  if (!editor || !m_edit->hasFocus()) {
    emit hideMe();
    return;
  }
  m_promptEditor = editor;
  editor->installEventFilter(this);
  m_promptFocusConnection =
      connect(qApp, &QApplication::focusChanged, this, [this](QWidget *, QWidget *now) {
        if (m_isActive && now != m_edit && (!now || now->window()->focusProxy() != m_edit)) {
          emit hideMe();
        }
      });
}

bool EmulatedCommandBar::isActive() { return m_isActive; }

void EmulatedCommandBar::setCommandResponseMessageTimeout(
    long int commandResponseMessageTimeOutMS) {
  m_exitStatusMessageHideTimeOutMS = commandResponseMessageTimeOutMS;
}

void EmulatedCommandBar::closed() {
  if (m_isActive) {
    disconnect(m_promptFocusConnection);
    if (m_promptEditor) {
      m_promptEditor->removeEventFilter(this);
      m_promptEditor.clear();
    }
  }
  if (m_wasAborted || m_currentMode != m_searchMode.data()) {
    setSearchCount(0, 0);
  }
  m_showingSearchResult = false;
  m_isActive = false;
  m_exitStatusMessageDisplayHideTimer->stop();
  m_exitStatusMessageDisplay->hide();
  m_completer->deactivateCompletion();
  auto mode = m_currentMode;
  m_currentMode = nullptr;
  m_completer->setCurrentMode(nullptr);
  if (mode) {
    mode->deactivate(m_wasAborted);
  }
}

bool EmulatedCommandBar::barHandledKeypress(const QKeyEvent *keyEvent) {
  const int key = keyEvent->key();
  const int modifiers = keyEvent->modifiers();
  if ((modifiers == Qt::ControlModifier && key == Qt::Key_H) || key == Qt::Key_Backspace) {
    if (m_edit->text().isEmpty()) {
      emit hideMe();
    }

    m_edit->backspace();
    return true;
  }

  if (modifiers != Qt::ControlModifier) {
    return false;
  }

  if (key == Qt::Key_B) {
    m_edit->setCursorPosition(0);
    return true;
  } else if (key == Qt::Key_E) {
    m_edit->setCursorPosition(m_edit->text().length());
    return true;
  } else if (key == Qt::Key_W) {
    deleteSpacesToLeftOfCursor();
    if (!deleteNonWordCharsToLeftOfCursor()) {
      deleteWordCharsToLeftOfCursor();
    }
    return true;
  } else if (key == Qt::Key_R || key == Qt::Key_G) {
    m_waitingForRegister = true;
    m_waitingForRegisterIndicator->setVisible(true);
    if (key == Qt::Key_G) {
      m_insertedTextShouldBeEscapedForSearchingAsLiteral = true;
    }
    return true;
  }
  return false;
}

void EmulatedCommandBar::insertRegisterContents(const QKeyEvent *keyEvent) {
  const int key = keyEvent->key();
  const int modifiers = keyEvent->modifiers();
  if (key != Qt::Key_Shift && key != Qt::Key_Control) {
    QString textToInsert;
    if (modifiers == Qt::ControlModifier && key == Qt::Key_W) {
      textToInsert = m_interface->wordAt(m_interface->cursorPosition());
    } else {
      const QChar reg = KeyParser::self()->KeyEventToQChar(*keyEvent).toLower();
      textToInsert = m_viInputModeManager->globalState()->registers()->getContent(reg);
    }
    if (m_insertedTextShouldBeEscapedForSearchingAsLiteral) {
      textToInsert = escapedForSearchingAsLiteral(textToInsert);
      m_insertedTextShouldBeEscapedForSearchingAsLiteral = false;
    }
    m_edit->insert(textToInsert);
    m_waitingForRegister = false;
    m_waitingForRegisterIndicator->setVisible(false);
  }
}

bool EmulatedCommandBar::eventFilter(QObject *object, QEvent *event) {
  if (!m_isActive) {
    return false;
  }
  // A host can unmount the prompt or hide its editor without sending a key.
  const bool editor = object == m_promptEditor;
  if ((editor || object == m_edit) && event->type() == QEvent::Hide) {
    emit hideMe();
    return false;
  }
  if (editor || m_suspendEditEventFiltering) {
    return false;
  }

  if (event->type() == QEvent::ShortcutOverride) {
    // Prompt cancellation and completion must win over application shortcuts.
    auto keyEvent = static_cast<QKeyEvent *>(event);
    const int key = keyEvent->key();
    if (isCancelKey(keyEvent) ||
        (keyEvent->modifiers() == Qt::ControlModifier &&
         (key == Qt::Key_R || key == Qt::Key_G || key == Qt::Key_P || key == Qt::Key_N ||
          key == Qt::Key_Space || (m_waitingForRegister && key == Qt::Key_W)))) {
      event->accept();
      return true;
    }
  }
  if (event->type() == QEvent::KeyPress) {
    // Re-route this keypress through Vim's central keypress handling area,
    // so that we can use the keypress in e.g. mappings and macros.
    return m_viInputMode->keyPress(static_cast<QKeyEvent *>(event));
  }

  return false;
}

void EmulatedCommandBar::deleteSpacesToLeftOfCursor() {
  while (m_edit->cursorPosition() != 0 &&
         m_edit->text().at(m_edit->cursorPosition() - 1) == QLatin1Char(' ')) {
    m_edit->backspace();
  }
}

void EmulatedCommandBar::deleteWordCharsToLeftOfCursor() {
  while (m_edit->cursorPosition() != 0) {
    const QChar charToTheLeftOfCursor = m_edit->text().at(m_edit->cursorPosition() - 1);
    if (!charToTheLeftOfCursor.isLetterOrNumber() && charToTheLeftOfCursor != QLatin1Char('_')) {
      break;
    }

    m_edit->backspace();
  }
}

bool EmulatedCommandBar::deleteNonWordCharsToLeftOfCursor() {
  bool deletionsMade = false;
  while (m_edit->cursorPosition() != 0) {
    const QChar charToTheLeftOfCursor = m_edit->text().at(m_edit->cursorPosition() - 1);
    if (charToTheLeftOfCursor.isLetterOrNumber() || charToTheLeftOfCursor == QLatin1Char('_') ||
        charToTheLeftOfCursor == QLatin1Char(' ')) {
      break;
    }

    m_edit->backspace();
    deletionsMade = true;
  }
  return deletionsMade;
}

bool EmulatedCommandBar::handleKeyPress(const QKeyEvent *keyEvent) {
  if (m_waitingForRegister && !isCancelKey(keyEvent)) {
    insertRegisterContents(keyEvent);
    return true;
  }

  const bool completerHandled = m_completer->completerHandledKeyPress(keyEvent);
  if (completerHandled) {
    return true;
  }

  if (isCancelKey(keyEvent)) {
    emit hideMe();
    return true;
  }

  // Is this a built-in Emulated Command Bar keypress e.g. insert from register,
  // ctrl-h, etc?
  const bool barHandled = barHandledKeypress(keyEvent);
  if (barHandled) {
    return true;
  }

  // Can the current mode handle it?
  const bool currentModeHandled = m_currentMode->handleKeyPress(keyEvent);
  if (currentModeHandled) {
    return true;
  }

  // Couldn't handle this key event.
  // Send the keypress back to the QLineEdit.
  // Ideally, instead of doing this, we would simply return "false",
  // and let Qt re-dispatch the event itself; however, there is a corner case
  // in that if the selection changes (as a result of e.g. incremental searches
  // during Visual Mode), and the keypress that causes it
  // is not dispatched from within KateViInputModeHandler::handleKeypress(...)
  // (so KateViInputModeManager::isHandlingKeypress() returns false),
  // we lose information about whether we are in Visual Mode, Visual Line Mode,
  // etc.  See VisualViMode::updateSelection( ).
  if (m_edit->isVisible()) {
    if (m_suspendEditEventFiltering) {
      return false;
    }

    m_suspendEditEventFiltering = true;
    QKeyEvent keyEventCopy(keyEvent->type(), keyEvent->key(), keyEvent->modifiers(),
                           keyEvent->text(), keyEvent->isAutoRepeat(), keyEvent->count());
    qApp->notify(m_edit, &keyEventCopy);
    m_suspendEditEventFiltering = false;
  }
  return true;
}

bool EmulatedCommandBar::isSendingSyntheticSearchCompletedKeypress() {
  return m_searchMode && m_searchMode->isSendingSyntheticSearchCompletedKeypress();
}

void EmulatedCommandBar::showBarTypeIndicator(EmulatedCommandBar::Mode mode) {
  QChar barTypeIndicator = QChar::Null;
  switch (mode) {
  case SearchForward:
    barTypeIndicator = QLatin1Char('/');
    break;
  case SearchBackward:
    barTypeIndicator = QLatin1Char('?');
    break;
  case Command:
    barTypeIndicator = QLatin1Char(':');
    break;
  default:
    Q_ASSERT(false && "Unknown mode!");
  }
  m_barTypeIndicator->setText(barTypeIndicator);
  m_barTypeIndicator->show();
}

QString EmulatedCommandBar::executeCommand(const QString &commandToExecute) {
  const SubstituteResult sub = executeSubstituteCommand(m_viInputModeManager, commandToExecute);
  if (sub.handled) {
    return sub.message;
  }
  const QString command = commandToExecute.trimmed();
  if (command == QLatin1String("noh") || command == QLatin1String("nohlsearch")) {
    m_viInputModeManager->searcher()->clearHighlights();
    return {};
  }
  return command.isEmpty() ? QString() : unsupportedCommandMessage(QLatin1Char(':') + command);
}

void EmulatedCommandBar::showUnsupportedCommand(const QString &command) {
  showStatusMessage(unsupportedCommandMessage(command));
}

void EmulatedCommandBar::showStatusMessage(const QString &message) {
  if (m_isActive && m_currentMode == m_searchMode.data()) {
    // A search owns the bar until it sends its synthetic Enter or Escape.
    m_exitStatusMessageDisplay->setText(message);
    m_exitStatusMessageDisplay->show();
    return;
  }
  if (m_isActive) {
    emit hideMe();
  }
  showResponse(message, false);
}

void EmulatedCommandBar::setSearchCount(int index, int total) {
  // A cache hit may precede showSearchResult(); an asynchronous result may
  // arrive after its timeout. Neither case should reopen the bar or an error.
  const bool valid = index > 0 && total > 0;
  m_searchCount->setText(valid ? QStringLiteral("[%1/%2]").arg(index).arg(total) : QString());
  m_searchCount->setVisible(valid &&
                            (m_currentMode == m_searchMode.data() || m_showingSearchResult));
}

void EmulatedCommandBar::showSearchResult(bool wrapped, bool backwards) {
  showResponse(wrapped ? wrapMessage(backwards) : QString(), true);
}

void EmulatedCommandBar::showResponse(const QString &message, bool searchResult) {
  if (m_isActive || !parentWidget() || !parentWidget()->isVisible() || !m_viInputMode->isActive()) {
    return;
  }

  m_showingSearchResult = searchResult;
  m_searchCount->setVisible(searchResult && !m_searchCount->text().isEmpty());
  m_edit->hide();
  m_barTypeIndicator->hide();
  m_waitingForRegisterIndicator->hide();
  m_exitStatusMessageDisplay->setText(message);
  m_exitStatusMessageDisplay->setVisible(!message.isEmpty());
  if (isHidden()) {
    emit showMe();
  }
  m_exitStatusMessageDisplayHideTimer->start(m_exitStatusMessageHideTimeOutMS);
}

void EmulatedCommandBar::editTextChanged(const QString &newText) {
  if (!m_isActive || !m_currentMode) {
    return;
  }
  m_currentMode->editTextChanged(newText);
  m_completer->editTextChanged(newText);
}

void EmulatedCommandBar::setViInputModeManager(InputModeManager *viInputModeManager) {
  m_viInputModeManager = viInputModeManager;
  m_searchMode->setViInputModeManager(viInputModeManager);
  m_commandMode->setViInputModeManager(viInputModeManager);
}

void EmulatedCommandBar::createAndAddBarTypeIndicator(QLayout *layout) {
  m_barTypeIndicator = new QLabel(this);
  m_barTypeIndicator->setObjectName(QStringLiteral("BarTypeIndicator.EmulatedCommandBar.KateVi"));
  layout->addWidget(m_barTypeIndicator);
}

void EmulatedCommandBar::createAndAddEditWidget(QLayout *layout) {
  m_edit = new QLineEdit(this);
  m_edit->setObjectName(QStringLiteral("CommandText.EmulatedCommandBar.KateVi"));
  layout->addWidget(m_edit);

  m_edit->installEventFilter(this);
  connect(m_edit, SIGNAL(textChanged(const QString &)), this,
          SLOT(editTextChanged(const QString &)));
}

void EmulatedCommandBar::createAndAddExitStatusMessageDisplay(QLayout *layout) {
  m_exitStatusMessageDisplay = new QLabel(this);
  m_exitStatusMessageDisplay->setObjectName(
      QStringLiteral("CommandResponseMessage.EmulatedCommandBar.KateVi"));
  m_exitStatusMessageDisplay->setTextFormat(Qt::PlainText);
  layout->addWidget(m_exitStatusMessageDisplay);

  m_searchCount = new QLabel(this);
  m_searchCount->setObjectName(QStringLiteral("SearchCount.EmulatedCommandBar.KateVi"));
  m_searchCount->setTextFormat(Qt::PlainText);
  m_searchCount->hide();
  layout->addWidget(m_searchCount);
}

void EmulatedCommandBar::createAndInitExitStatusMessageDisplayTimer() {
  m_exitStatusMessageDisplayHideTimer = new QTimer(this);
  m_exitStatusMessageDisplayHideTimer->setSingleShot(true);
  connect(m_exitStatusMessageDisplayHideTimer, &QTimer::timeout, this, &EmulatedCommandBar::hideMe);
}

void EmulatedCommandBar::createAndAddWaitingForRegisterIndicator(QLayout *layout) {
  m_waitingForRegisterIndicator = new QLabel(this);
  m_waitingForRegisterIndicator->setObjectName(
      QStringLiteral("WaitingForRegisterIndicator.EmulatedCommandBar.KateVi"));
  m_waitingForRegisterIndicator->setVisible(false);
  m_waitingForRegisterIndicator->setText(QStringLiteral("\""));
  layout->addWidget(m_waitingForRegisterIndicator);
}

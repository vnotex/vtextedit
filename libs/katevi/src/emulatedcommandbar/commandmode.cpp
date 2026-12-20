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

#include "commandmode.h"

#include <history.h>
#include <katevi/emulatedcommandbar.h>
#include <katevi/globalstate.h>
#include <katevi/inputmodemanager.h>
#include <katevi/interface/katevieditorinterface.h>
#include <modes/visualvimode.h>

#include <QLineEdit>
#include <QPointer>

using namespace KateVi;

CommandMode::CommandMode(EmulatedCommandBar *emulatedCommandBar,
                         InputModeManager *viInputModeManager, QLineEdit *edit)
    : ActiveMode(emulatedCommandBar, nullptr, viInputModeManager), m_edit(edit) {}

bool CommandMode::handleKeyPress(const QKeyEvent *) {
  // Leave ordinary editing keys to the command bar's line edit.
  return false;
}

void CommandMode::deactivate(bool wasAborted) {
  auto *manager = viInputModeManager();
  if (!wasAborted && !m_edit->text().isEmpty()) {
    manager->globalState()->commandHistory()->append(m_edit->text());
  }
  // Command-line keystrokes must not leak into the next dot-repeat recording.
  manager->clearCurrentChangeLog();
  // A Visual range stays selected until the command is submitted or cancelled.
  editorInterface()->clearSelection();
  if (manager->isAnyVisualMode()) {
    // Exit Visual mode without letting VisualViMode::reset() rewind the cursor
    // that the executed command just placed, while clearing m_start so the next
    // Visual entry starts at the new cursor position instead of the old anchor.
    manager->getViVisualMode()->setStart(KateViI::Cursor::invalid());
    manager->viEnterNormalMode();
  }
}

void CommandMode::completionChosen() {
  QPointer<EmulatedCommandBar> bar = emulatedCommandBar();
  const QString response = bar->executeCommand(m_edit->text());
  bar->m_wasAborted = false;
  emit bar->hideMe();
  if (bar && !bar->isActive() && !response.isEmpty()) {
    bar->showStatusMessage(response);
  }
}

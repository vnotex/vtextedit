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

#ifndef KATEVI_EMULATED_COMMAND_BAR_COMMANDMODE_H
#define KATEVI_EMULATED_COMMAND_BAR_COMMANDMODE_H

#include "activemode.h"

namespace KateVi {
class EmulatedCommandBar;
class InputModeManager;

class CommandMode : public ActiveMode {
public:
  CommandMode(EmulatedCommandBar *emulatedCommandBar, InputModeManager *viInputModeManager,
              QLineEdit *edit);

  bool handleKeyPress(const QKeyEvent *keyEvent) override;

  void completionChosen() override;

  void deactivate(bool wasAborted) override;

private:
  QLineEdit *m_edit = nullptr;
};
} // namespace KateVi

#endif

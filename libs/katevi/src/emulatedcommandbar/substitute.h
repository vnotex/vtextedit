/*  This file is part of the KDE libraries and the Kate part.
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

#ifndef KATEVI_EMULATED_COMMAND_BAR_SUBSTITUTE_H
#define KATEVI_EMULATED_COMMAND_BAR_SUBSTITUTE_H

#include <QString>

namespace KateVi {
class InputModeManager;

struct SubstituteResult {
  // True when the command was recognized as a substitute command (even if it
  // failed with a syntax, range, regex, read-only or pattern-not-found error).
  bool handled = false;
  QString message;
};

SubstituteResult executeSubstituteCommand(InputModeManager *manager, const QString &rawCommand);

} // namespace KateVi

#endif // KATEVI_EMULATED_COMMAND_BAR_SUBSTITUTE_H

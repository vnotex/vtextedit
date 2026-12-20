/* This file is part of the KDE libraries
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

#include "marks.h"
#include <katevi/global.h>
#include <katevi/inputmodemanager.h>
#include <katevi/interface/katevieditorinterface.h>

using namespace KateVi;

namespace {
const QChar BeginEditYanked = QLatin1Char('[');
const QChar EndEditYanked = QLatin1Char(']');
const QChar LastChange = QLatin1Char('.');
const QChar InsertStopped = QLatin1Char('^');
const QChar SelectionBegin = QLatin1Char('<');
const QChar SelectionEnd = QLatin1Char('>');
const QChar FirstUserMark = QLatin1Char('a');
const QChar LastUserMark = QLatin1Char('z');
const QChar LastJumpQuote = QLatin1Char('\'');
const QChar LastJumpBacktick = QLatin1Char('`');
bool isLastJumpMark(QChar mark) { return mark == LastJumpQuote || mark == LastJumpBacktick; }
bool isUserMark(QChar mark) { return FirstUserMark <= mark && mark <= LastUserMark; }
} // namespace

Marks::Marks(InputModeManager *imm) : m_interface(imm->editorInterface()) {}

Marks::~Marks() {}

void Marks::setMark(const QChar &mark, const KateViI::Cursor &pos) {
  m_editPositions.insert(mark, pos);
}

KateViI::Cursor Marks::getMarkPosition(const QChar &mark) const {
  if (isUserMark(mark)) {
    const auto it = m_userMarks.constFind(mark);
    return it == m_userMarks.cend() ? KateViI::Cursor::invalid() : m_interface->markPosition(*it);
  }
  if (isLastJumpMark(mark)) {
    return m_lastJump.isNull() ? KateViI::Cursor::invalid() : m_interface->markPosition(m_lastJump);
  }
  return m_editPositions.value(mark, KateViI::Cursor::invalid());
}

void Marks::setStartEditYanked(const KateViI::Cursor &pos) { setMark(BeginEditYanked, pos); }

void Marks::setFinishEditYanked(const KateViI::Cursor &pos) { setMark(EndEditYanked, pos); }

void Marks::setLastChange(const KateViI::Cursor &pos) { setMark(LastChange, pos); }

void Marks::setInsertStopped(const KateViI::Cursor &pos) { setMark(InsertStopped, pos); }

void Marks::setSelectionStart(const KateViI::Cursor &pos) { setMark(SelectionBegin, pos); }

void Marks::setSelectionFinish(const KateViI::Cursor &pos) { setMark(SelectionEnd, pos); }

void Marks::setUserMark(const QChar &mark, const KateViI::Cursor &pos) {
  if (isUserMark(mark) && pos == m_interface->cursorPosition()) {
    // QTextCursor follows insertions and deletions; never store a live selection as a mark.
    auto cursor = m_interface->textCursor();
    cursor.clearSelection();
    m_userMarks.insert(mark, cursor);
  }
}

void Marks::setLastJump() { setLastJump(m_interface->textCursor()); }

void Marks::setLastJump(const QTextCursor &cursor) {
  if (cursor.isNull()) {
    return;
  }
  QTextCursor tracked(cursor);
  tracked.clearSelection();
  const auto pos = m_interface->markPosition(tracked);
  m_lastJumpWasAtLineEnd = pos.isValid() && pos.column() >= m_interface->lineLength(pos.line());
  m_lastJump = tracked;
}

KateViI::Cursor Marks::getStartEditYanked() const { return getMarkPosition(BeginEditYanked); }

KateViI::Cursor Marks::getFinishEditYanked() const { return getMarkPosition(EndEditYanked); }

KateViI::Cursor Marks::getSelectionStart() const { return getMarkPosition(SelectionBegin); }

KateViI::Cursor Marks::getSelectionFinish() const { return getMarkPosition(SelectionEnd); }

KateViI::Cursor Marks::getLastChange() const { return getMarkPosition(LastChange); }

KateViI::Cursor Marks::getInsertStopped() const { return getMarkPosition(InsertStopped); }

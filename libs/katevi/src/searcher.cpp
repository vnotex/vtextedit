/*
 *  This file is part of the KDE libraries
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
 *
 */

#include "searcher.h"
#include "history.h"
#include <katevi/emulatedcommandbar.h>
#include <katevi/globalstate.h>
#include <katevi/inputmodemanager.h>
#include <katevi/interface/katevieditorinterface.h>
#include <katevi/interface/kateviinputmode.h>
#include <katevi/interface/range.h>

#include <QPointer>
#include <QRegularExpression>

#include <algorithm>

using namespace KateVi;

Searcher::Searcher(InputModeManager *manager)
    : m_viInputModeManager(manager), m_interface(manager->editorInterface()) {}

Searcher::~Searcher() {}

void Searcher::beginPreview() { m_interface->beginSearchPreview(); }

void Searcher::endPreview(bool accepted) { m_interface->endSearchPreview(accepted); }

void Searcher::clearHighlights() { m_interface->clearSearchHighlights(); }

Range Searcher::motionFindNext(int count) {
  return motion(m_lastSearchConfig, m_interface->cursorPosition(), count, false);
}

Range Searcher::motionFindPrev(int count) {
  auto reversed = m_lastSearchConfig;
  reversed.isBackwards = !reversed.isBackwards;
  return motion(reversed, m_interface->cursorPosition(), count, false);
}

Range Searcher::motion(const SearchParams &params, const KateViI::Cursor &origin, int count,
                       bool addToSearchHistory) {
  const auto match = findPattern(params, origin, count, addToSearchHistory);
  auto *bar = m_viInputModeManager->inputAdapter()->viModeEmulatedCommandBar();
  if (!match.isValid()) {
    bar->showStatusMessage(params.pattern.isEmpty()
                               ? EmulatedCommandBar::tr("No previous search pattern")
                               : EmulatedCommandBar::tr("Pattern not found"));
    return Range::invalid();
  }
  bar->showSearchResult(m_wrapped, params.isBackwards);
  Range r(match.start(), ExclusiveMotion);
  r.jump = true;
  return r;
}

namespace {
bool smartCase(const QString &text) {
  return std::any_of(text.cbegin(), text.cend(), [](QChar ch) { return ch.isUpper(); });
}
} // namespace

// Strip only unescaped Vi overrides. Preserve Qt regex escapes, including a literal
// backslash followed by c or C. The last override takes precedence.
QString Searcher::preparePattern(const QString &raw, bool &caseSensitive) {
  caseSensitive = smartCase(raw);
  QString expression;
  int from = 0;
  for (int i = 0; i + 1 < raw.size(); ++i) {
    if (raw.at(i) != QLatin1Char('\\')) {
      continue;
    }
    const auto next = raw.at(++i);
    if (next == QLatin1Char('c') || next == QLatin1Char('C')) {
      expression += QStringView(raw).mid(from, i - 1 - from);
      caseSensitive = next == QLatin1Char('C');
      from = i + 1;
    }
  }
  if (!from) {
    return raw;
  }
  expression += QStringView(raw).mid(from);
  return expression;
}

void Searcher::setLastSearchPattern(const QString &pattern) {
  if (m_lastSearchConfig.pattern != pattern) {
    clearHighlights();
  }
  m_lastSearchConfig.pattern = pattern;
}

Range Searcher::findWordForMotion(const QString &word, bool backwards,
                                  const KateViI::Cursor &startFrom, int count, bool wholeWord) {
  if (word.isEmpty()) {
    return Range::invalid();
  }
  auto origin = startFrom;
  // A backward search from inside a word must skip that occurrence, just as * does.
  const int start = m_interface->line(origin.line()).lastIndexOf(word, origin.column());
  if (start >= 0 && start + word.size() > origin.column()) {
    origin.setColumn(start);
  }
  QString pattern = QRegularExpression::escape(word);
  if (wholeWord) {
    // Match wordAt()'s Unicode categories. The generated regex has uppercase property
    // names, so record the word's own smart case explicitly for history and repeat.
    pattern = QStringLiteral("(?<![\\p{L}\\p{M}\\p{N}_])%1(?![\\p{L}\\p{M}\\p{N}_])%2")
                  .arg(pattern, smartCase(word) ? QStringLiteral("\\C") : QStringLiteral("\\c"));
  }
  return motion({pattern, backwards}, origin, count, true);
}

KateViI::Range Searcher::findPattern(const SearchParams &params, const KateViI::Cursor &origin,
                                     int count, bool addToSearchHistory) {
  m_wrapped = false;
  bool caseSensitive = false;
  const auto pattern = preparePattern(params.pattern, caseSensitive);
  m_invalidPattern =
      !params.pattern.isEmpty() && (pattern.isEmpty() || !QRegularExpression(pattern).isValid());
  if (m_invalidPattern || pattern.isEmpty() || count < 1 || !origin.isValid()) {
    clearHighlights();
    return KateViI::Range::invalid();
  }
  if (addToSearchHistory) {
    m_viInputModeManager->globalState()->searchHistory()->append(params.pattern);
    m_lastSearchConfig = params;
  }
  KateViI::SearchOptions flags = KateViI::Regex;
  if (params.isBackwards) {
    flags |= KateViI::Backwards;
  }
  if (!caseSensitive) {
    flags |= KateViI::CaseInsensitive;
  }
  const auto match = m_interface->searchText(origin, pattern, flags, count, m_wrapped);
  if (match.isValid()) {
    QPointer<EmulatedCommandBar> bar =
        m_viInputModeManager->inputAdapter()->viModeEmulatedCommandBar();
    m_interface->setSearchHighlights(pattern, flags, match, [bar](int index, int total) {
      if (bar) {
        bar->setSearchCount(index, total);
      }
    });
  } else {
    clearHighlights();
  }
  return match;
}

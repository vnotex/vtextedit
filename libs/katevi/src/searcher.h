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

#ifndef KATEVI_SEARCHER_H
#define KATEVI_SEARCHER_H

#include <range.h>

#include <QString>

namespace KateViI {
class Cursor;
class Range;
class KateViEditorInterface;
} // namespace KateViI

namespace KateVi {
class InputModeManager;

class Searcher {
public:
  explicit Searcher(InputModeManager *viInputModeManager);
  ~Searcher();

  void beginPreview();
  void endPreview(bool accepted);
  void clearHighlights();
  bool invalidPattern() const { return m_invalidPattern; }
  bool wrapped() const { return m_wrapped; }

  /** Simple searchers **/
  Range motionFindNext(int count = 1);
  Range motionFindPrev(int count = 1);
  Range findWordForMotion(const QString &pattern, bool backwards, const KateViI::Cursor &startFrom,
                          int count, bool wholeWord);

  /** Extended searcher for Emulated Command Bar. **/
  struct SearchParams {
    QString pattern; // Raw prompt text including any case overrides.
    bool isBackwards = false;
  };
  KateViI::Range findPattern(const SearchParams &searchParams, const KateViI::Cursor &startFrom,
                             int count, bool addToSearchHistory = true);

  QString getLastSearchPattern() const { return m_lastSearchConfig.pattern; }
  void setLastSearchPattern(const QString &pattern);

  static QString preparePattern(const QString &raw, bool &caseSensitive);

private:
  Range motion(const SearchParams &params, const KateViI::Cursor &origin, int count,
               bool addToSearchHistory);

  InputModeManager *m_viInputModeManager;

  KateViI::KateViEditorInterface *m_interface;

  SearchParams m_lastSearchConfig;
  bool m_invalidPattern = false;
  bool m_wrapped = false;
};
} // namespace KateVi

#endif // KATEVI_SEARCHER_H

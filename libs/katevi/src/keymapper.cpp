/*  This file is part of the KDE libraries and the Kate part.
 *
 *  Copyright (C) 2008-2009 Erlend Hamberg <ehamberg@gmail.com>
 *  Copyright (C) 2013 Simon St James <kdedevel@etotheipiplusone.com>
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

#include "mappings.h"
#include <katevi/globalstate.h>
#include <katevi/inputmodemanager.h>
#include <keymapper.h>

#include <QScopedValueRollback>
#include <QTimer>

using namespace KateVi;

KeyMapper::KeyMapper(InputModeManager *kateViInputModeManager,
                     KateViI::KateViEditorInterface *editorInterface)
    : m_viInputModeManager(kateViInputModeManager), m_interface(editorInterface) {
  m_mappingTimer = new QTimer(this);
  connect(m_mappingTimer, SIGNAL(timeout()), this, SLOT(mappingTimerTimeOut()));
}

void KeyMapper::executeMapping() {
  m_mappingKeys.clear();
  m_mappingTimer->stop();
  QScopedValueRollback<int> executing(m_numMappingsBeingExecuted, m_numMappingsBeingExecuted + 1);
  const auto mappings = m_viInputModeManager->globalState()->mappings();
  const auto mappingMode =
      Mappings::mappingModeForCurrentViMode(m_viInputModeManager->inputAdapter());
  const QString mappedKeyPresses = mappings->get(mappingMode, m_fullMappingMatch, false, true);
  QScopedValueRollback<bool> nonRecursive(m_doNotExpandFurtherMappings,
                                          !mappings->isRecursive(mappingMode, m_fullMappingMatch));
  m_fullMappingMatch.clear();

  m_interface->editBegin();
  m_viInputModeManager->feedKeyPresses(mappedKeyPresses);
  m_interface->editEnd();
}

void KeyMapper::playBackRejectedKeys() {
  QScopedValueRollback<bool> rejected(m_isPlayingBackRejectedKeys, true);
  m_mappingTimer->stop();
  const QString mappingKeys = m_mappingKeys;
  m_mappingKeys.clear();
  m_viInputModeManager->feedKeyPresses(mappingKeys);
}

void KeyMapper::setMappingTimeout(int timeoutMS) { m_timeoutlen = timeoutMS; }

void KeyMapper::finishPendingMapping() {
  if (!m_mappingKeys.isEmpty()) {
    mappingTimerTimeOut();
  }
}

void KeyMapper::reset() {
  m_mappingTimer->stop();
  m_mappingKeys.clear();
  m_fullMappingMatch.clear();
  m_doNotMapNextKeyPress = false;
}

void KeyMapper::mappingTimerTimeOut() {
  if (!m_fullMappingMatch.isNull()) {
    executeMapping();
  } else {
    playBackRejectedKeys();
  }
}

bool KeyMapper::handleKeyPress(QChar key) {
  if (!m_doNotExpandFurtherMappings && !m_doNotMapNextKeyPress && !m_isPlayingBackRejectedKeys) {
    m_mappingKeys.append(key);

    // Try to match through all the defined mappings.
    bool isPartialMapping = false;
    bool isFullMapping = false;
    m_fullMappingMatch.clear();
    const auto mappings = m_viInputModeManager->globalState()->mappings();
    const auto mappingMode =
        Mappings::mappingModeForCurrentViMode(m_viInputModeManager->inputAdapter());
    const auto allMappings = mappings->getAll(mappingMode, false, true);
    for (const QString &mapping : allMappings) {
      if (mapping.startsWith(m_mappingKeys)) {
        if (mapping == m_mappingKeys) {
          isFullMapping = true;
          m_fullMappingMatch = mapping;
        } else {
          isPartialMapping = true;
        }
      }
    }

    if (isFullMapping && !isPartialMapping) {
      // Great - m_mappingKeys is a mapping, and one that can't be extended to
      // a longer one - execute it immediately.
      executeMapping();
      return true;
    }

    if (isPartialMapping) {
      // Need to wait for more characters (or a timeout) before we decide what
      // to do with this.
      m_mappingTimer->start(m_timeoutlen);
      m_mappingTimer->setSingleShot(true);
      return true;
    }

    // We've been swallowing all the keypresses meant for m_keys for our mapping
    // keys; now that we know this cannot be a mapping, restore them.
    Q_ASSERT(!isPartialMapping && !isFullMapping);

    // A single unmatched key can be handled by its original event. Only
    // re-dispatch a sequence if earlier events were actually swallowed.
    if (m_mappingKeys.size() == 1) {
      m_mappingKeys.clear();
      return false;
    }
    playBackRejectedKeys();
    return true;
  }

  m_doNotMapNextKeyPress = false;
  return false;
}

void KeyMapper::setDoNotMapNextKeyPress() { m_doNotMapNextKeyPress = true; }

bool KeyMapper::isExecutingMapping() { return m_numMappingsBeingExecuted > 0; }

bool KeyMapper::isPlayingBackRejectedKeys() { return m_isPlayingBackRejectedKeys; }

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

#include "substitute.h"

#include <katevi/emulatedcommandbar.h>
#include <katevi/inputmodemanager.h>
#include <katevi/interface/katevieditorinterface.h>
#include <marks.h>
#include <searcher.h>

#include <QRegularExpression>
#include <QVector>

#include <algorithm>
#include <limits>

using namespace KateVi;

namespace {

enum class CaseOverride { None, Insensitive, Sensitive };

struct SubstituteSpec {
  int startLine = 0;
  int endLine = 0;
  QString pattern;
  QString replacement;
  bool global = false;
  bool countOnly = false;
  bool suppressNotFound = false;
  CaseOverride caseOverride = CaseOverride::None;
};

struct RangeResult {
  bool present = false;
  bool ok = true;
  int startLine = 0;
  int endLine = 0;
  QString error;
};

bool isDelimiter(QChar ch) {
  const ushort u = ch.unicode();
  if (u < 0x21 || u > 0x7e) {
    return false;
  }
  if (ch.isLetterOrNumber()) {
    return false;
  }
  return ch != QLatin1Char('\\') && ch != QLatin1Char('"') && ch != QLatin1Char('|');
}

void skipHorizontalSpaces(const QString &text, int &pos) {
  while (pos < text.size() && text.at(pos).isSpace()) {
    ++pos;
  }
}

bool parseNonNegativeInt(const QString &text, int &pos, int &value) {
  const int start = pos;
  qint64 acc = 0;
  while (pos < text.size() && text.at(pos).isDigit()) {
    acc = acc * 10 + (text.at(pos).unicode() - '0');
    if (acc > std::numeric_limits<int>::max()) {
      return false;
    }
    ++pos;
  }
  if (pos == start) {
    return false;
  }
  value = static_cast<int>(acc);
  return true;
}

bool parseAddress(const QString &text, int &pos, InputModeManager *manager, int &lineOut,
                  QString &errorOut) {
  auto *iface = manager->editorInterface();
  const int totalLines = iface->lines();
  const int lastLine = totalLines > 0 ? totalLines - 1 : 0;
  const int currentLine = qBound(0, iface->cursorPosition().line(), lastLine);

  if (pos >= text.size()) {
    return false;
  }

  bool hasBase = false;
  qint64 line = currentLine;
  const QChar ch = text.at(pos);

  if (ch == QLatin1Char('.')) {
    line = currentLine;
    ++pos;
    hasBase = true;
  } else if (ch == QLatin1Char('$')) {
    line = lastLine;
    ++pos;
    hasBase = true;
  } else if (ch.isDigit()) {
    int oneBased = 0;
    if (!parseNonNegativeInt(text, pos, oneBased)) {
      errorOut = EmulatedCommandBar::tr("Invalid range");
      return false;
    }
    if (oneBased < 1 || oneBased > totalLines) {
      errorOut = EmulatedCommandBar::tr("Invalid range");
      return false;
    }
    line = oneBased - 1;
    hasBase = true;
  } else if (ch == QLatin1Char('\'')) {
    if (pos + 1 >= text.size()) {
      errorOut = EmulatedCommandBar::tr("Invalid range");
      return false;
    }
    const QChar mark = text.at(pos + 1);
    const KateViI::Cursor markPos = manager->marks()->getMarkPosition(mark);
    if (!markPos.isValid() || markPos.line() < 0 || markPos.line() > lastLine) {
      errorOut = EmulatedCommandBar::tr("Mark not set");
      return false;
    }
    line = markPos.line();
    pos += 2;
    hasBase = true;
  } else if (ch == QLatin1Char('+') || ch == QLatin1Char('-')) {
    // Implicit current-line base for bare +N / -N.
    line = currentLine;
    hasBase = true;
  } else {
    return false;
  }

  while (pos < text.size() &&
         (text.at(pos) == QLatin1Char('+') || text.at(pos) == QLatin1Char('-'))) {
    const int sign = text.at(pos) == QLatin1Char('+') ? 1 : -1;
    ++pos;
    int delta = 1;
    if (pos < text.size() && text.at(pos).isDigit()) {
      if (!parseNonNegativeInt(text, pos, delta)) {
        errorOut = EmulatedCommandBar::tr("Invalid range");
        return false;
      }
    }
    line += static_cast<qint64>(sign) * delta;
  }

  if (!hasBase) {
    return false;
  }
  if (line < 0 || line > lastLine) {
    errorOut = EmulatedCommandBar::tr("Invalid range");
    return false;
  }
  lineOut = static_cast<int>(line);
  return true;
}

RangeResult parseRange(const QString &text, int &pos, InputModeManager *manager) {
  auto *iface = manager->editorInterface();
  const int totalLines = iface->lines();
  const int lastLine = totalLines > 0 ? totalLines - 1 : 0;
  const int currentLine = qBound(0, iface->cursorPosition().line(), lastLine);

  RangeResult result;
  result.startLine = currentLine;
  result.endLine = currentLine;

  if (pos >= text.size()) {
    return result;
  }

  if (text.at(pos) == QLatin1Char('%')) {
    ++pos;
    result.present = true;
    result.startLine = 0;
    result.endLine = lastLine;
    return result;
  }

  const int savedPos = pos;
  int first = 0;
  QString error;
  if (!parseAddress(text, pos, manager, first, error)) {
    if (!error.isEmpty()) {
      result.present = true;
      result.ok = false;
      result.error = error;
    } else {
      pos = savedPos;
    }
    return result;
  }

  result.present = true;
  result.startLine = first;
  result.endLine = first;

  if (pos < text.size() && text.at(pos) == QLatin1Char(',')) {
    ++pos;
    int second = 0;
    QString secondError;
    if (!parseAddress(text, pos, manager, second, secondError)) {
      result.ok = false;
      result.error = secondError.isEmpty() ? EmulatedCommandBar::tr("Invalid range") : secondError;
      return result;
    }
    result.endLine = second;
  }

  if (result.startLine > result.endLine) {
    std::swap(result.startLine, result.endLine);
  }
  return result;
}

// Match "s" or any prefix of "substitute" (s, su, sub, ..., substitute) followed
// immediately by a valid delimiter.
bool matchSubstituteCommandName(const QString &text, int &pos) {
  static const QString fullName = QStringLiteral("substitute");
  if (pos >= text.size() || text.at(pos) != QLatin1Char('s')) {
    return false;
  }
  int end = pos;
  while (end < text.size() && text.at(end).isLetter()) {
    ++end;
  }
  const int len = end - pos;
  if (len <= 0 || len > fullName.size() ||
      QStringView(text).mid(pos, len) != QStringView(fullName).left(len)) {
    return false;
  }
  if (end >= text.size() || !isDelimiter(text.at(end))) {
    return false;
  }
  pos = end;
  return true;
}

// Scan up to the next unescaped delimiter. Keep `\<delim>` intact when
// `keepDelimiterEscape` is true so callers can preserve regex metacharacters
// (e.g. `\.` in `:s.a\.b.x.`) and replacement escapes (e.g. `\&` in `:s&a&\&&`).
QString readDelimitedPart(const QString &text, int &pos, QChar delim, bool &closed,
                          bool keepDelimiterEscape) {
  QString out;
  closed = false;
  while (pos < text.size()) {
    const QChar ch = text.at(pos);
    if (ch == delim) {
      closed = true;
      ++pos;
      return out;
    }
    if (ch == QLatin1Char('\\') && pos + 1 < text.size()) {
      const QChar next = text.at(pos + 1);
      if (next == delim && !keepDelimiterEscape) {
        out.append(delim);
        pos += 2;
        continue;
      }
      out.append(ch);
      out.append(next);
      pos += 2;
      continue;
    }
    out.append(ch);
    ++pos;
  }
  return out;
}

bool isRegexMetachar(QChar ch) {
  switch (ch.unicode()) {
  case '.':
  case '-':
  case '^':
  case '$':
  case '*':
  case '+':
  case '?':
  case '(':
  case ')':
  case '[':
  case ']':
  case '{':
  case '}':
  case '|':
  case '\\':
    return true;
  default:
    return false;
  }
}

QString expandReplacement(const QString &tmpl, QChar delim, const QRegularExpressionMatch &match) {
  QString out;
  out.reserve(tmpl.size());
  for (int i = 0; i < tmpl.size(); ++i) {
    const QChar ch = tmpl.at(i);
    if (ch == QLatin1Char('&')) {
      out.append(match.captured(0));
      continue;
    }
    if (ch == QLatin1Char('\\') && i + 1 < tmpl.size()) {
      const QChar next = tmpl.at(++i);
      if (next >= QLatin1Char('0') && next <= QLatin1Char('9')) {
        const int group = next.unicode() - '0';
        if (group <= match.lastCapturedIndex()) {
          out.append(match.captured(group));
        }
      } else if (next == QLatin1Char('\\')) {
        out.append(QLatin1Char('\\'));
      } else if (next == QLatin1Char('&')) {
        out.append(QLatin1Char('&'));
      } else if (next == delim) {
        out.append(delim);
      } else if (next == QLatin1Char('t')) {
        out.append(QLatin1Char('\t'));
      } else if (next == QLatin1Char('r') || next == QLatin1Char('n')) {
        out.append(QLatin1Char('\n'));
      } else {
        out.append(QLatin1Char('\\'));
        out.append(next);
      }
      continue;
    }
    out.append(ch);
  }
  return out;
}

struct EditSessionGuard {
  explicit EditSessionGuard(KateViI::KateViEditorInterface *iface) : m_iface(iface) {
    m_iface->editStart();
  }
  ~EditSessionGuard() { m_iface->editEnd(); }
  KateViI::KateViEditorInterface *m_iface;
};

struct MatchEdit {
  int start = 0;
  int end = 0;
  QString replacement;
};

struct LineEdits {
  int line = 0;
  QVector<MatchEdit> edits;
};

} // namespace

SubstituteResult KateVi::executeSubstituteCommand(InputModeManager *manager,
                                                  const QString &rawCommand) {
  SubstituteResult result;
  auto *iface = manager->editorInterface();
  if (!iface) {
    return result;
  }

  // Strip only leading whitespace so trailing spaces in `:s/foo/ ` survive.
  int pos = 0;
  skipHorizontalSpaces(rawCommand, pos);
  if (pos >= rawCommand.size()) {
    return result;
  }

  // Probe range + command name before claiming the command. If range parsing
  // fails, still check whether the command after the range looks like `:s`
  // so invalid ranges like `:999s/a/b/` report "Invalid range" rather than
  // "Unsupported command".
  const int afterSpaces = pos;
  const RangeResult range = parseRange(rawCommand, pos, manager);
  skipHorizontalSpaces(rawCommand, pos);

  int cmdPos = pos;
  if (!range.ok) {
    // Advance past any remaining range characters to see if `:s<delim>` follows.
    int probe = afterSpaces;
    while (probe < rawCommand.size() &&
           (rawCommand.at(probe).isDigit() || rawCommand.at(probe) == QLatin1Char(',') ||
            rawCommand.at(probe) == QLatin1Char('.') || rawCommand.at(probe) == QLatin1Char('$') ||
            rawCommand.at(probe) == QLatin1Char('%') || rawCommand.at(probe) == QLatin1Char('+') ||
            rawCommand.at(probe) == QLatin1Char('-') || rawCommand.at(probe) == QLatin1Char('\'') ||
            rawCommand.at(probe) == QLatin1Char('<') || rawCommand.at(probe) == QLatin1Char('>') ||
            rawCommand.at(probe).isSpace() ||
            (probe > afterSpaces && rawCommand.at(probe - 1) == QLatin1Char('\'')))) {
      ++probe;
    }
    if (!matchSubstituteCommandName(rawCommand, probe)) {
      return result;
    }
    result.handled = true;
    result.message = range.error;
    return result;
  }

  if (!matchSubstituteCommandName(rawCommand, cmdPos)) {
    return result;
  }

  result.handled = true;
  const QChar delim = rawCommand.at(cmdPos);
  pos = cmdPos + 1;

  bool patternClosed = false;
  // Preserve `\<delim>` in patterns when `delim` is a regex metacharacter
  // (e.g. `:s.a\.b.x.`), and unescape non-metachar delimiters (e.g. `\/`, `\#`).
  const QString rawPattern =
      readDelimitedPart(rawCommand, pos, delim, patternClosed, isRegexMetachar(delim));
  if (!patternClosed) {
    result.message = EmulatedCommandBar::tr("Invalid substitute command");
    return result;
  }

  bool replacementClosed = false;
  // Keep `\<delim>` intact in replacement so expandReplacement() distinguishes
  // escaped `\&` (literal '&') from unescaped `&` (full match) when delim == '&'.
  const QString rawReplacement = readDelimitedPart(rawCommand, pos, delim, replacementClosed, true);

  SubstituteSpec spec;
  spec.startLine = range.startLine;
  spec.endLine = range.endLine;
  spec.pattern = rawPattern;
  spec.replacement = rawReplacement;

  if (replacementClosed) {
    const QString flags = rawCommand.mid(pos).trimmed();
    for (const QChar flag : flags) {
      if (flag == QLatin1Char('g')) {
        spec.global = true;
      } else if (flag == QLatin1Char('i')) {
        spec.caseOverride = CaseOverride::Insensitive;
      } else if (flag == QLatin1Char('I')) {
        spec.caseOverride = CaseOverride::Sensitive;
      } else if (flag == QLatin1Char('n')) {
        spec.countOnly = true;
      } else if (flag == QLatin1Char('e')) {
        spec.suppressNotFound = true;
      } else {
        result.message = EmulatedCommandBar::tr("Unsupported substitute flag: %1").arg(flag);
        return result;
      }
    }
  }

  auto *searcher = manager->searcher();
  const bool usedPreviousPattern = spec.pattern.isEmpty();
  const QString effectiveRawPattern =
      usedPreviousPattern ? searcher->getLastSearchPattern() : spec.pattern;
  if (effectiveRawPattern.isEmpty()) {
    result.message = EmulatedCommandBar::tr("No previous search pattern");
    return result;
  }

  bool caseSensitive = false;
  const QString regexPattern = Searcher::preparePattern(effectiveRawPattern, caseSensitive);
  if (spec.caseOverride == CaseOverride::Insensitive) {
    caseSensitive = false;
  } else if (spec.caseOverride == CaseOverride::Sensitive) {
    caseSensitive = true;
  }

  QRegularExpression::PatternOptions options = QRegularExpression::NoPatternOption;
  if (!caseSensitive) {
    options |= QRegularExpression::CaseInsensitiveOption;
  }
  const QRegularExpression regex(regexPattern, options);
  if (regexPattern.isEmpty() || !regex.isValid()) {
    result.message = EmulatedCommandBar::tr("Invalid regular expression");
    return result;
  }

  if (!spec.countOnly && iface->isReadOnly()) {
    result.message = EmulatedCommandBar::tr("Cannot modify read-only buffer");
    return result;
  }

  // Record explicit pattern as the last search pattern (Vim behavior) once
  // validated and authorized to run.
  if (!usedPreviousPattern) {
    searcher->setLastSearchPattern(spec.pattern);
  }

  QVector<LineEdits> plan;
  int totalMatches = 0;
  int matchedLines = 0;

  for (int lineNum = spec.startLine; lineNum <= spec.endLine; ++lineNum) {
    const QString lineText = iface->line(lineNum);
    auto it = regex.globalMatch(lineText);
    int emptyMatchStart = -1;
    int lineMatches = 0;
    LineEdits lineEdits;
    lineEdits.line = lineNum;

    while (it.hasNext()) {
      const QRegularExpressionMatch match = it.next();
      const int start = match.capturedStart();
      const int end = match.capturedEnd();
      if (start == emptyMatchStart) {
        // globalMatch may retry a nonempty alternative at this same position.
        continue;
      }
      if (start == end) {
        emptyMatchStart = start;
      }

      ++lineMatches;
      ++totalMatches;
      if (!spec.countOnly) {
        MatchEdit edit;
        edit.start = start;
        edit.end = end;
        edit.replacement = expandReplacement(spec.replacement, delim, match);
        lineEdits.edits.push_back(std::move(edit));
      }

      if (!spec.global) {
        break;
      }
    }

    if (lineMatches > 0) {
      ++matchedLines;
      if (!spec.countOnly) {
        plan.push_back(std::move(lineEdits));
      }
    }
  }

  if (totalMatches == 0) {
    if (!spec.suppressNotFound) {
      result.message = EmulatedCommandBar::tr("Pattern not found");
    }
    return result;
  }

  if (spec.countOnly) {
    result.message =
        EmulatedCommandBar::tr("%1 matches on %2 lines").arg(totalMatches).arg(matchedLines);
    return result;
  }

  // Apply edits in reverse line order and reverse column order within one undo
  // block. Track actual line-count deltas on lines strictly before the last
  // modified line so the final cursor lands on the real resulting line even
  // when replacements insert newlines or a projected buffer sanitizes them.
  int appliedMatches = 0;
  int appliedLines = 0;
  int lastModifiedInitialLine = -1;
  int linesAddedBeforeLastModified = 0;
  bool failed = false;

  {
    EditSessionGuard guard(iface);
    for (int i = plan.size() - 1; i >= 0 && !failed; --i) {
      const LineEdits &lineEdits = plan.at(i);
      const int linesBefore = iface->lines();
      bool lineApplied = false;
      for (int j = lineEdits.edits.size() - 1; j >= 0; --j) {
        const MatchEdit &edit = lineEdits.edits.at(j);
        if (!iface->replaceSourceText(
                KateViI::Range(lineEdits.line, edit.start, lineEdits.line, edit.end),
                edit.replacement)) {
          failed = true;
          break;
        }
        ++appliedMatches;
        lineApplied = true;
      }
      if (lineApplied) {
        ++appliedLines;
        if (lastModifiedInitialLine < 0) {
          lastModifiedInitialLine = lineEdits.line;
        } else if (lineEdits.line < lastModifiedInitialLine) {
          linesAddedBeforeLastModified += iface->lines() - linesBefore;
        }
      }
    }
  }

  if (lastModifiedInitialLine >= 0) {
    const int finalLastLine = qBound(0, lastModifiedInitialLine + linesAddedBeforeLastModified,
                                     qMax(0, iface->lines() - 1));
    const int col = qMax(0, iface->firstChar(finalLastLine));
    iface->setCursorPosition(KateViI::Cursor(finalLastLine, col));
  }

  if (failed) {
    result.message = appliedMatches > 0
                         ? EmulatedCommandBar::tr("Substitution incomplete (%1 of %2 applied)")
                               .arg(appliedMatches)
                               .arg(totalMatches)
                         : EmulatedCommandBar::tr("Substitution failed");
    return result;
  }

  result.message =
      EmulatedCommandBar::tr("%1 substitutions on %2 lines").arg(appliedMatches).arg(appliedLines);
  return result;
}

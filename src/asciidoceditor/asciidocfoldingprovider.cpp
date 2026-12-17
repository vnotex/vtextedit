#include "asciidocfoldingprovider.h"

#include <QHash>
#include <QTextDocument>

#include <algorithm>
#include <utility>

using namespace vte;

namespace {
bool canPreview(adoc::BlockKind p_kind) {
  using Kind = adoc::BlockKind;
  return p_kind == Kind::Source || p_kind == Kind::Table || p_kind == Kind::Stem ||
         p_kind == Kind::Admonition || p_kind == Kind::Image;
}

bool foldOrder(const adoc::Block *p_a, const adoc::Block *p_b) {
  if (p_a->m_firstLine != p_b->m_firstLine) {
    return p_a->m_firstLine < p_b->m_firstLine;
  }
  // TextFolding accepts only one range starting on a given line. Prefer
  // the preview's actual source over a wrapper with the same opening line.
  if (canPreview(p_a->m_kind) != canPreview(p_b->m_kind)) {
    return canPreview(p_a->m_kind);
  }
  if (p_a->m_lastLine != p_b->m_lastLine) {
    return p_a->m_lastLine > p_b->m_lastLine;
  }
  return p_a->m_kind < p_b->m_kind;
}
} // namespace

AsciiDocFoldingProvider::AsciiDocFoldingProvider(TextFolding *p_textFolding,
                                                 QTextDocument *p_document)
    : m_textFolding(p_textFolding), m_document(p_document) {
  // Observe manual toggles as they happen: an automatic fold opened and
  // reclosed by the user between preview passes now belongs to the user.
  connect(m_textFolding, &TextFolding::foldingRangesChanged, this, [this]() {
    m_hasAutomaticFolds = false;
    for (auto &entry : m_entries) {
      if (entry.m_state == FoldState::Settled || !canPreview(entry.m_kind)) {
        continue;
      }
      const bool automatic = entry.m_state == FoldState::Automatic;
      if (m_textFolding->isRangeFolded(entry.m_id) != automatic) {
        entry.m_state = FoldState::Settled;
      } else if (automatic) {
        m_hasAutomaticFolds = true;
      }
    }
  });
}

void AsciiDocFoldingProvider::clear() {
  m_entries.clear();
  m_hasAutomaticFolds = false;
  m_textFolding->clear();
}

bool AsciiDocFoldingProvider::liveRange(qint64 p_id, TextFolding::RangeSpec &p_range) const {
  if (!m_textFolding->foldingRangeBlocks(p_id, &p_range.m_first, &p_range.m_last)) {
    return false;
  }
  p_range.m_id = p_id;
  p_range.m_flags = TextFolding::Persistent;
  if (m_textFolding->isRangeFolded(p_id)) {
    p_range.m_flags |= TextFolding::Folded;
  }
  return true;
}

void AsciiDocFoldingProvider::update(const AsciiDocDocumentPtr &p_document,
                                     const QSet<int> &p_autoFoldLines, int p_cursorLine) {
  if (!p_document || !m_textFolding->isEnabled()) {
    clear();
    return;
  }

  QVector<const adoc::Block *> blocks;
  const int lineCount = m_document->blockCount();
  for (const auto &block : p_document->blocks()) {
    if (block.m_kind != adoc::BlockKind::Paragraph && block.m_firstLine >= 0 &&
        block.m_lastLine > block.m_firstLine && block.m_lastLine < lineCount) {
      blocks.append(&block);
    }
  }
  if (blocks.isEmpty()) {
    clear();
    return;
  }
  if (!std::is_sorted(blocks.cbegin(), blocks.cend(), foldOrder)) {
    std::sort(blocks.begin(), blocks.end(), foldOrder);
  }

  // Document edits move the live anchors. Match those, not the line numbers
  // from the preceding parse, and never transfer state from a destroyed id.
  struct Live {
    const Entry *m_entry;
    TextFolding::RangeSpec m_range;
  };
  QHash<int, Live> live;
  live.reserve(m_entries.size());
  for (const auto &entry : std::as_const(m_entries)) {
    TextFolding::RangeSpec range;
    if (liveRange(entry.m_id, range)) {
      live.insert(range.m_first, {&entry, range});
    }
  }

  QVector<TextFolding::RangeSpec> ranges;
  QVector<Entry> entries;
  ranges.reserve(blocks.size());
  entries.reserve(blocks.size());
  bool changed = false;
  for (const auto *block : std::as_const(blocks)) {
    if (!ranges.isEmpty() && ranges.constLast().m_first == block->m_firstLine) {
      continue;
    }
    TextFolding::RangeSpec range;
    range.m_first = block->m_firstLine;
    range.m_last = block->m_lastLine;
    range.m_flags = TextFolding::Persistent;
    Entry entry{block->m_kind, block->m_level};
    const auto previous = live.constFind(range.m_first);
    if (previous != live.cend() && previous->m_entry->m_kind == entry.m_kind &&
        previous->m_entry->m_level == entry.m_level) {
      const auto &old = previous->m_range;
      // Enter/Vi o after a folded section opens a line outside the fold even
      // when the parser includes it in the section. Delimiters, by contrast,
      // must remain part of their own ranges, including the closing line.
      const bool openEnded =
          block->m_kind == adoc::BlockKind::Section || block->m_kind == adoc::BlockKind::List;
      if (old.m_last == range.m_last ||
          (openEnded && old.m_flags.testFlag(TextFolding::Folded) && old.m_last < range.m_last)) {
        entry = *previous->m_entry;
        range = old;
      }
    }
    changed |= range.m_id == TextFolding::InvalidRangeId;
    ranges.append(range);
    entries.append(entry);
  }
  changed |= entries.size() != m_entries.size();
  m_entries.swap(entries);
  publish(ranges, changed, p_autoFoldLines.isEmpty() ? nullptr : &p_autoFoldLines, p_cursorLine);
}

void AsciiDocFoldingProvider::autoFold(const QSet<int> &p_autoFoldLines, int p_cursorLine) {
  if (!m_textFolding->isEnabled() || (p_autoFoldLines.isEmpty() && !m_hasAutomaticFolds)) {
    return;
  }
  QVector<TextFolding::RangeSpec> ranges(m_entries.size());
  for (qsizetype i = 0; i < ranges.size(); ++i) {
    if (!liveRange(m_entries.at(i).m_id, ranges[i])) {
      // The preview pass was interrupted by an edit or a folding reset.
      return;
    }
  }
  publish(ranges, false, &p_autoFoldLines, p_cursorLine);
}

void AsciiDocFoldingProvider::publish(QVector<TextFolding::RangeSpec> &p_ranges, bool p_changed,
                                      const QSet<int> *p_autoFoldLines, int p_cursorLine) {
  if (p_autoFoldLines) {
    for (qsizetype i = 0; i < p_ranges.size(); ++i) {
      auto &entry = m_entries[i];
      auto &range = p_ranges[i];
      if (entry.m_state == FoldState::Settled || !canPreview(entry.m_kind)) {
        continue;
      }
      if (!p_autoFoldLines->contains(range.m_first)) {
        if (entry.m_state == FoldState::Automatic) {
          range.m_flags.setFlag(TextFolding::Folded, false);
          entry.m_state = FoldState::Undecided;
          p_changed = true;
        }
        continue;
      }
      // Only the first line stays visible. Settle even a skipped fold so the
      // next preview refresh cannot surprise the user or undo a manual unfold.
      if (entry.m_state == FoldState::Automatic) {
        continue;
      }
      entry.m_state = FoldState::Settled;
      if (!range.m_flags.testFlag(TextFolding::Folded) &&
          !(p_cursorLine > range.m_first && p_cursorLine <= range.m_last)) {
        range.m_flags |= TextFolding::Folded;
        entry.m_state = FoldState::Automatic;
        p_changed = true;
      }
    }
  }
  if (!p_changed) {
    return;
  }

  // Install all accepted ids before the one synchronous observer notification.
  m_textFolding->replaceFoldingRanges(p_ranges);
  qsizetype kept = 0;
  for (qsizetype i = 0; i < p_ranges.size(); ++i) {
    const auto id = p_ranges.at(i).m_id;
    if (id != TextFolding::InvalidRangeId) {
      m_entries[i].m_id = id;
      if (kept != i) {
        m_entries[kept] = m_entries.at(i);
      }
      ++kept;
    }
  }
  m_entries.resize(kept);
  m_textFolding->notifyFoldingRangesChanged();
}

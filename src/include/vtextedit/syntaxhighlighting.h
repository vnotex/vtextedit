#ifndef VTEXTEDIT_SYNTAXHIGHLIGHTING_H
#define VTEXTEDIT_SYNTAXHIGHLIGHTING_H

#include "vtextedit_export.h"

#include <QColor>
#include <QPair>
#include <QString>
#include <QStringView>
#include <QTextCharFormat>
#include <QVector>

#include <atomic>
#include <memory>

namespace vte {
// A context belongs to its constructing thread. Reuse it for a batch/editor, not
// concurrently. Each highlight() starts fresh line state and borrows its source
// only until return; neither the context nor the result retains source text.
class VTEXTEDIT_EXPORT SyntaxHighlighting {
public:
  class VTEXTEDIT_EXPORT ThemeSnapshot {
  private:
    struct Data;
    std::shared_ptr<const Data> m_data;
    QString m_name;
    QString m_className;
    QString m_css;
    friend class SyntaxHighlighting;

  public:
    ThemeSnapshot();
    ThemeSnapshot(const ThemeSnapshot &p_other);
    ThemeSnapshot &operator=(const ThemeSnapshot &p_other);
    ~ThemeSnapshot();

    bool isValid() const;

    // Read-only metadata; whole snapshots may be copied/assigned across threads.
    // The fully loaded native theme is private and never shares a repository.
    const QString &name;
    const QString &className;
    const QString &css;
  };

  struct Token {
    qsizetype offset = 0;
    qsizetype length = 0;
    int styleIndex = 0;
  };

  // Selection colors are also carried in format's properties below: QTextCharFormat
  // has no standard per-token selected-color properties.
  enum FormatProperty {
    // 0x5654 and 0x5655 belong to concealment and cursor-line layout hints.
    // Native syntax metadata must survive removal of those transient formats.
    SelectedForeground = QTextFormat::UserProperty + 0x5656,
    SelectedBackground
  };

  struct Style {
    QString className;
    QTextCharFormat format;
  };

  struct Result {
    QVector<Token> tokens;
    QVector<Style> styles;
    QString css;
    QString error;
    bool cancelled = false;
  };

  // Resolve a native file/name now, before dispatching work. Selected files are
  // read afresh, including named/default themes, without rescanning the catalog.
  // Invalid/empty selectors use the deterministic light/dark native default.
  static ThemeSnapshot resolveTheme(const QString &p_selector, bool p_dark = false);

  // Display name / canonical identifier. Registration via
  // VTextEditor::addSyntaxCustomSearchPaths() must precede any catalog access.
  static QVector<QPair<QString, QString>> themes();
  static QVector<QPair<QString, QString>> languages();

  // Invalidate shared catalog metadata, not frozen search paths. The next catalog
  // access discovers additions/removals/metadata changes once. Existing editor and
  // worker contexts and immutable theme snapshots remain unchanged. Safe to call
  // from any thread; thread-local UI catalogs update lazily on their next access.
  static void refreshCatalog();

  explicit SyntaxHighlighting(const ThemeSnapshot &p_theme);
  ~SyntaxHighlighting();
  SyntaxHighlighting(const SyntaxHighlighting &) = delete;
  SyntaxHighlighting &operator=(const SyntaxHighlighting &) = delete;

  // Sorted, nonoverlapping UTF-16 ranges into the unchanged input. Unknown/empty
  // languages succeed with no tokens. Cancellation discards all partial output.
  Result highlight(QStringView p_source, const QString &p_language,
                   const std::atomic_bool *p_cancelled = nullptr);

  friend struct SyntaxHighlightingAccess;

private:
  class Impl;
  std::unique_ptr<Impl> m_impl;
};
} // namespace vte

#endif // VTEXTEDIT_SYNTAXHIGHLIGHTING_H

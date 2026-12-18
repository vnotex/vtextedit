#ifndef VTE_ASCIIDOCHIGHLIGHTER_H
#define VTE_ASCIIDOCHIGHLIGHTER_H

#include <texteditor/syntaxhighlighter.h>
#include <vtextedit/asciidocdocument.h>
#include <vtextedit/syntaxhighlighting.h>

namespace vte {
class AsciiDocHighlighter final : public SyntaxHighlighter {
  Q_OBJECT
public:
  AsciiDocHighlighter(QTextDocument *p_document, const QString &p_themeSelector);

  void sourceChanged(int p_position, int p_removed, int p_added, bool p_reset);
  void setSnapshot(const AsciiDocDocumentPtr &p_document, const QString &p_themeSelector);
  void setTheme(const KSyntaxHighlighting::Theme &p_theme) override;
  bool isSyntaxFoldingEnabled() const override;

protected:
  void highlightBlock(const QString &p_text) override;
  void applyFolding(int p_offset, int p_length,
                    KSyntaxHighlighting::FoldingRegion p_region) override;

private:
  struct SourceBlock {
    int m_start;
    int m_end;
    QString m_language;
    QString m_body;
    bool m_dirty = false;
    QVector<SyntaxHighlighting::Token> m_tokens;
    QVector<SyntaxHighlighting::Style> m_styles;
  };

  void tokenize(SourceBlock &p_block);

  QString m_themeSelector;
  std::unique_ptr<SyntaxHighlighting> m_context;
  QVector<SourceBlock> m_sources;
};
} // namespace vte

#endif // VTE_ASCIIDOCHIGHLIGHTER_H

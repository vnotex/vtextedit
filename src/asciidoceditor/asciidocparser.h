#ifndef ASCIIDOCPARSER_H
#define ASCIIDOCPARSER_H

#include <vtextedit/asciidocdocument.h>

#include <QObject>
#include <QTimer>

class QTextDocument;

namespace vte {
class AsciiDocParser final : public QObject {
  Q_OBJECT
public:
  explicit AsciiDocParser(QTextDocument *p_document);
  quint64 generation() const { return m_generation; }
  void request();

signals:
  void invalidated(int p_position, int p_removed, int p_added, bool p_reset);
  void parsed(const AsciiDocDocumentPtr &p_document, quint64 p_generation);

private:
  void startParse();

  QTextDocument *const m_document;
  // One metadata-only generation. Never retain a tree on behalf of this cache.
  AsciiDocDocumentPtr m_previous;
  QTimer m_debounce;
  quint64 m_generation = 1;
  bool m_running = false;
};
} // namespace vte

#endif

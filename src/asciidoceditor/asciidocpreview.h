#ifndef ASCIIDOCPREVIEW_H
#define ASCIIDOCPREVIEW_H

#include <QObject>
#include <QPointer>
#include <QSet>

#include <vtextedit/asciidocdocument.h>

class QWidget;

namespace vte {
class AsciiDocEditorConfig;
class TextDocumentLayout;
class VAsciiDocEditor;

class AsciiDocPreview : public QObject {
public:
  AsciiDocPreview(VAsciiDocEditor *p_editor, TextDocumentLayout *p_layout);

  void clear();
  QSet<int> update(const AsciiDocDocumentPtr &p_document, const AsciiDocEditorConfig &p_config);
  void reposition();

protected:
  bool eventFilter(QObject *p_object, QEvent *p_event) override;

private:
  // Always the original source extent. A folded reservation can be much shorter.
  struct Item {
    QPointer<QWidget> m_widget;
    int m_start;
    int m_end;
    bool m_inline;
  };

  void scheduleReposition();
  void placeWidgets();

  VAsciiDocEditor *m_editor;
  QPointer<TextDocumentLayout> m_layout;
  QVector<Item> m_items;
  quint64 m_generation = 0;
  bool m_repositionPending = false;
};
} // namespace vte

#endif // ASCIIDOCPREVIEW_H

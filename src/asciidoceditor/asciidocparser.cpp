#include "asciidocparser.h"

#include <QFutureWatcher>
#include <QPromise>
#include <QTextDocument>
#include <QThreadPool>

using namespace vte;

AsciiDocParser::AsciiDocParser(QTextDocument *p_document) : m_document(p_document) {
  m_debounce.setSingleShot(true);
  connect(&m_debounce, &QTimer::timeout, this, &AsciiDocParser::startParse);
  connect(p_document, &QTextDocument::contentsChange, this,
          [this](int p_position, int p_removed, int p_added) {
            if (p_removed || p_added) {
              // During clear(), Qt inserts a terminal paragraph while its cursor
              // registry is detached, then emits the real removal after restoring it.
              if (!p_position && !p_removed && p_added == 1 && m_document->isEmpty()) {
                return;
              }
              ++m_generation;
              m_debounce.start(80);
              const bool reset = !p_position && p_removed &&
                                 (m_document->isEmpty() || p_added >= m_document->characterCount());
              if (reset) {
                m_previous.clear();
              }
              emit invalidated(p_position, p_removed, p_added, reset);
            }
          });
  request();
}

void AsciiDocParser::request() {
  // If the worker is obsolete, its completion will service the latest source.
  if (!m_running) {
    m_debounce.start(0);
  }
}

void AsciiDocParser::startParse() {
  if (m_running) {
    return;
  }
  m_running = true;
  auto *watcher = new QFutureWatcher<AsciiDocDocumentPtr>(this);
  connect(watcher, &QFutureWatcherBase::finished, this,
          [this, watcher, generation = m_generation]() {
            m_running = false;
            watcher->deleteLater();
            if (generation != m_generation) {
              if (!m_debounce.isActive()) {
                request();
              }
              return;
            }
            const auto result = watcher->result();
            m_previous = result ? result->metadataOnly() : AsciiDocDocumentPtr();
            emit parsed(result, generation);
          });

  // The worker owns only values. Destroying the editor disconnects delivery without
  // waiting for the native parser or leaving a raw QObject pointer on another thread.
  QPromise<AsciiDocDocumentPtr> promise;
  promise.start();
  watcher->setFuture(promise.future());
  auto source = m_document->toRawText();
  source.replace(QChar::ParagraphSeparator, '\n');
  QThreadPool::globalInstance()->start(
      [source = std::move(source), previous = m_previous, promise = std::move(promise)]() mutable {
        promise.addResult(AsciiDocDocument::parseWithCache(std::move(source), previous));
        promise.finish();
      });
}

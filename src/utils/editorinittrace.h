#ifndef EDITORINITTRACE_H
#define EDITORINITTRACE_H

#include <QDebug>
#include <QElapsedTimer>
#include <QLoggingCategory>
#include <QThread>

#include <atomic>

namespace vte {
inline const QLoggingCategory &editorInitLog() {
  static const QLoggingCategory category("vte.perf.editorinit", QtWarningMsg);
  return category;
}

// Private, value-only timings. Labels must be static literals; no document or path data.
// Independent scopes can run on different threads and interleave in the same log.
class InitializationTrace {
public:
  explicit InitializationTrace(const char *p_scope) : m_scope(p_scope) {
    if (!editorInitLog().isInfoEnabled()) {
      return;
    }
    static std::atomic<quint64> nextId{0};
    m_span = nextId.fetch_add(1, std::memory_order_relaxed) + 1;
    m_timer.start();
    checkpoint("begin");
  }

  ~InitializationTrace() { checkpoint("end"); }
  Q_DISABLE_COPY_MOVE(InitializationTrace)

  void checkpoint(const char *p_stage) {
    if (!m_span || !editorInitLog().isInfoEnabled()) {
      return;
    }
    const auto now = m_timer.nsecsElapsed();
    qCInfo(editorInitLog).nospace()
        << "[editorinit] span=" << m_span << " thread=" << QThread::currentThreadId()
        << " scope=" << m_scope << " stage=" << p_stage << " elapsed_ms=" << now / 1000000.0
        << " step_ms=" << (now - m_lastNs) / 1000000.0;
    m_lastNs = now;
  }

private:
  const char *m_scope;
  QElapsedTimer m_timer;
  quint64 m_span = 0;
  qint64 m_lastNs = 0;
};
} // namespace vte

#endif // EDITORINITTRACE_H

#include <vtextedit/typstcompiler.h>

#include "typstcompilerbridge.h"
#include "typstruntime_p.h"

#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTimer>

#include <cmath>
#include <utility>

using namespace vte;

class TypstCompiler::Private {
public:
  enum class Format { Svg, Bitmap, Pdf, Html, Headings };

  Private(TypstCompiler *p_owner, const TypstEditorConfig &p_config)
      : q(p_owner), m_config(p_config), m_bridge(nullptr, TypstCompilerBridge::Mode::Export) {
    if (!m_config.m_memoryOnly || !m_config.m_projectRoot.isEmpty()) {
      m_config.m_projectRoot = QDir(m_config.m_projectRoot).absolutePath();
    }
    QObject::connect(&m_bridge, &TypstCompilerBridge::diagnosticsReady, q,
                     [this](const QVector<TypstDiagnostic> &p_diagnostics) {
                       if (!m_busy || m_finishing) {
                         return;
                       }
                       m_result.m_diagnostics.clear();
                       for (const auto &diagnostic : p_diagnostics) {
                         const auto message =
                             diagnostic.m_severity + QStringLiteral(": ") + diagnostic.m_message;
                         m_result.m_diagnostics.append(diagnostic.m_source.isValid()
                                                           ? QStringLiteral("%1:%2: %3")
                                                                 .arg(diagnostic.m_source.m_file)
                                                                 .arg(diagnostic.m_source.m_start)
                                                                 .arg(message)
                                                           : message);
                       }
                     });
    QObject::connect(&m_bridge, &TypstCompilerBridge::stateChanged, q,
                     [this](TypstCompilerBridge::State p_state, const QString &p_message) {
                       if (p_state == TypstCompilerBridge::State::Error ||
                           p_state == TypstCompilerBridge::State::Unavailable) {
                         finish(p_message);
                       }
                     });
    QObject::connect(&m_bridge, &TypstCompilerBridge::operationFailed, q,
                     [this](const QString &, const QString &p_message) { finish(p_message); });
    QObject::connect(&m_bridge, &TypstCompilerBridge::snapshotReady, q,
                     [this](const TypstSnapshot &p_snapshot) {
                       if (!m_busy || m_finishing || m_format == Format::Html ||
                           p_snapshot->m_epoch != m_bridge.epoch() ||
                           p_snapshot->m_generation != m_bridge.generation()) {
                         return;
                       }
                       m_snapshot = p_snapshot;
                       if (m_format == Format::Headings) {
                         m_result.m_headings.reserve(m_snapshot->m_headings.size());
                         for (const auto &heading : m_snapshot->m_headings) {
                           m_result.m_headings.append({heading.m_title, heading.m_level});
                         }
                         m_result.m_dependencies = m_snapshot->m_dependencies;
                         finish();
                         return;
                       }
                       if (m_format == Format::Pdf) {
                         m_bridge.requestPdf(m_snapshot->m_id);
                         return;
                       }
                       if (m_format == Format::Svg) {
                         m_result.m_svgPages.reserve(m_snapshot->m_pages.size());
                       } else {
                         m_result.m_bitmapPages.reserve(m_snapshot->m_pages.size());
                       }
                       requestPage();
                     });
    QObject::connect(
        &m_bridge, &TypstCompilerBridge::pageSvgReady, q,
        [this](quint64 p_epoch, quint64 p_snapshot, int p_page, const QByteArray &p_svg) {
          if (m_format != Format::Svg || !acceptsPage(p_epoch, p_snapshot, p_page)) {
            return;
          }
          if (p_svg.isEmpty()) {
            finish(TypstCompiler::tr("Could not render Typst SVG page."));
          } else if (admitBytes(p_svg.size())) {
            m_result.m_svgPages.append(p_svg);
            ++m_page;
            requestPage();
          }
        });
    QObject::connect(
        &m_bridge, &TypstCompilerBridge::pageImageReady, q,
        [this](quint64 p_epoch, quint64 p_snapshot, int p_page, qreal, const QImage &p_image) {
          if (m_format != Format::Bitmap || !acceptsPage(p_epoch, p_snapshot, p_page)) {
            return;
          }
          if (p_image.isNull()) {
            finish(TypstCompiler::tr("Could not render Typst bitmap page."));
          } else if (admitBytes(p_image.sizeInBytes())) {
            m_result.m_bitmapPages.append(p_image);
            ++m_page;
            requestPage();
          }
        });
    QObject::connect(&m_bridge, &TypstCompilerBridge::pdfReady, q,
                     [this](const TypstSnapshot &p_snapshot, const QByteArray &p_pdf) {
                       if (!m_busy || m_finishing || m_format != Format::Pdf || !m_snapshot ||
                           p_snapshot != m_snapshot || p_snapshot->m_epoch != m_bridge.epoch() ||
                           p_snapshot->m_generation != m_bridge.generation()) {
                         return;
                       }
                       if (p_pdf.isEmpty() || p_pdf.size() > m_config.m_maxPdfBytes) {
                         finish(TypstCompiler::tr("Typst PDF exceeds the configured size limit."));
                       } else if (admitBytes(p_pdf.size())) {
                         m_result.m_pdf = p_pdf;
                         finish();
                       }
                     });
    QObject::connect(&m_bridge, &TypstCompilerBridge::htmlReady, q,
                     [this](quint64 p_epoch, quint64 p_generation, const QByteArray &p_html) {
                       if (!m_busy || m_finishing || m_format != Format::Html ||
                           p_epoch != m_bridge.epoch() || p_generation != m_bridge.generation()) {
                         return;
                       }
                       if (p_html.isEmpty()) {
                         finish(TypstCompiler::tr("Could not export Typst HTML."));
                       } else if (admitBytes(p_html.size())) {
                         m_result.m_html = p_html;
                         finish();
                       }
                     });
    QObject::connect(&m_bridge, &TypstCompilerBridge::rasterCancelled, q,
                     [this](quint64 p_epoch, quint64 p_snapshot, int p_page, qreal) {
                       if (acceptsPage(p_epoch, p_snapshot, p_page)) {
                         finish(TypstCompiler::tr("Typst bitmap rendering was cancelled."));
                       }
                     });
  }

  ~Private() { QObject::disconnect(&m_bridge, nullptr, q, nullptr); }

  bool start(const QString &p_text, Format p_format, qreal p_pixelsPerPoint) {
    if (m_busy) {
      return false;
    }
    m_busy = true;
    m_format = p_format;
    m_scale = p_pixelsPerPoint;
    m_page = 0;
    m_bytes = 0;
    if (p_format == Format::Bitmap && (!std::isfinite(m_scale) || m_scale <= 0)) {
      finish(TypstCompiler::tr("Typst bitmap scale must be finite and positive."));
      return true;
    }
    auto text = p_text;
    text.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    text.replace(QLatin1Char('\r'), QLatin1Char('\n'));
    const auto output = p_format == Format::Html
                            ? TypstCompilerBridge::Output::Html
                            : (p_format == Format::Headings ? TypstCompilerBridge::Output::Headings
                                                            : TypstCompilerBridge::Output::Paged);
    m_bridge.updateProject(m_config, m_config.m_mainFile, {{m_config.m_mainFile, text}}, output);
    return true;
  }

  bool acceptsPage(quint64 p_epoch, quint64 p_snapshot, int p_page) const {
    return m_busy && !m_finishing && m_snapshot && p_epoch == m_snapshot->m_epoch &&
           p_snapshot == m_snapshot->m_id && p_page == m_page;
  }

  bool admitBytes(qint64 p_bytes) {
    if (p_bytes > m_config.m_maxCacheBytes - m_bytes) {
      finish(TypstCompiler::tr("Typst output exceeds the configured total output size limit."));
      return false;
    }
    m_bytes += p_bytes;
    return true;
  }

  void requestPage() {
    if (m_page == m_snapshot->m_pages.size()) {
      finish();
    } else if (m_format == Format::Svg) {
      m_bridge.requestSvg(m_snapshot->m_epoch, m_snapshot->m_id, m_page);
    } else {
      m_bridge.requestRaster(m_snapshot->m_epoch, m_snapshot->m_id, m_page, m_scale);
    }
  }

  void finish(const QString &p_error = QString()) {
    if (!m_busy) {
      return;
    }
    if (!p_error.isEmpty()) {
      // A native failure may first complete a page with empty data, then
      // supply its more specific error. Keep that error but publish only once.
      m_result.m_error = p_error;
      m_result.m_svgPages.clear();
      m_result.m_bitmapPages.clear();
      m_result.m_pdf.clear();
      m_result.m_html.clear();
      m_result.m_headings.clear();
      m_result.m_dependencies.clear();
    }
    if (m_finishing) {
      return;
    }
    m_finishing = true;
    QTimer::singleShot(0, q, [this]() {
      auto result = std::move(m_result);
      m_result = {};
      m_snapshot.clear();
      m_finishing = false;
      m_busy = false;
      // No access to this after emission: the slot may destroy the compiler.
      emit q->finished(result);
    });
  }

  TypstCompiler *q;
  TypstEditorConfig m_config;
  TypstCompilerBridge m_bridge;
  Result m_result;
  TypstSnapshot m_snapshot;
  Format m_format = Format::Svg;
  qreal m_scale = 1.0;
  qint64 m_bytes = 0;
  int m_page = 0;
  bool m_busy = false;
  bool m_finishing = false;
};

TypstCompiler::TypstCompiler(const TypstEditorConfig &p_config, QObject *p_parent)
    : QObject(p_parent), d(new Private(this, p_config)) {
  qRegisterMetaType<TypstCompiler::Result>();
}

TypstCompiler::~TypstCompiler() = default;

bool TypstCompiler::compileToSvg(const QString &p_text) {
  return d->start(p_text, Private::Format::Svg, 1.0);
}

bool TypstCompiler::compileToBitmap(const QString &p_text, qreal p_pixelsPerPoint) {
  return d->start(p_text, Private::Format::Bitmap, p_pixelsPerPoint);
}

bool TypstCompiler::compileToPdf(const QString &p_text) {
  return d->start(p_text, Private::Format::Pdf, 1.0);
}

bool TypstCompiler::compileToHtml(const QString &p_text) {
  return d->start(p_text, Private::Format::Html, 1.0);
}

bool TypstCompiler::compileHeadings(const QString &p_text) {
  return d->start(p_text, Private::Format::Headings, 1.0);
}
bool TypstCompiler::isCompiling() const { return d->m_busy; }

QVector<TypstCompiler::ImageReferences>
TypstCompiler::collectImageReferences(const QStringList &p_sources, TypstRuntime *p_runtime,
                                      QString *p_error) {
  if (p_error) {
    p_error->clear();
  }
  const auto fail = [p_error](const QString &p_message) {
    if (p_error) {
      *p_error = p_message;
    }
    return QVector<ImageReferences>();
  };
  constexpr qsizetype c_headerLimit = 16 * 1024 * 1024;
  if (!p_runtime || !p_runtime->isAvailable() || p_sources.isEmpty() || p_sources.size() > 3) {
    return fail(tr("Image reference scan requires 1–3 sources and an available Typst runtime."));
  }

  // Bound the encoded JSON before QJsonDocument allocates its serialized header.
  qsizetype size =
      QByteArrayLiteral("{\"v\":1,\"op\":\"scanImageReferences\",\"sources\":[]}").size() +
      3 * p_sources.size() - 1;
  for (const auto &source : p_sources) {
    for (qsizetype idx = 0; idx < source.size(); ++idx) {
      const auto ch = source.at(idx);
      const auto code = ch.unicode();
      if (ch.isNull()) {
        return fail(tr("Image reference source contains a NUL"));
      }
      if (ch.isHighSurrogate() && idx + 1 < source.size() && source.at(idx + 1).isLowSurrogate()) {
        size += 4;
        ++idx;
      } else if (ch.isSurrogate()) {
        return fail(tr("Image reference source contains invalid Unicode"));
      } else if (code == '"' || code == '\\' || code == '\b' || code == '\f' || code == '\n' ||
                 code == '\r' || code == '\t') {
        size += 2;
      } else {
        size += code < 0x20 ? 6 : code < 0x80 ? 1 : code < 0x800 ? 2 : 3;
      }
      if (size > c_headerLimit) {
        return fail(tr("Image reference request exceeds 16 MiB"));
      }
    }
  }
  const auto header =
      QJsonDocument(QJsonObject{{QStringLiteral("v"), 1},
                                {QStringLiteral("op"), QStringLiteral("scanImageReferences")},
                                {QStringLiteral("sources"), QJsonArray::fromStringList(p_sources)}})
          .toJson(QJsonDocument::Compact);
  if (header.size() > c_headerLimit) {
    return fail(tr("Image reference request exceeds 16 MiB"));
  }
  const auto reply = TypstRuntimePrivate::get(p_runtime)->scan(header, p_error);
  if (!reply)
    return {};
  size_t headerSize = 0;
  size_t payloadSize = 0;
  const auto *bytes = reply.header(&headerSize);
  reply.payload(&payloadSize);
  if (!bytes || headerSize == 0 || headerSize > size_t(c_headerLimit) || payloadSize != 0)
    return fail(tr("Invalid image reference response lengths"));
  QJsonParseError parseError;
  const auto document = QJsonDocument::fromJson(
      QByteArray::fromRawData(reinterpret_cast<const char *>(bytes), qsizetype(headerSize)),
      &parseError);
  const auto object = document.object();
  const auto sources = object.value(QStringLiteral("sources"));
  if (parseError.error != QJsonParseError::NoError || !document.isObject() ||
      object.value(QStringLiteral("v")) != QJsonValue(1) ||
      object.value(QStringLiteral("op")) != QJsonValue(QStringLiteral("imageReferences")) ||
      !sources.isArray() || sources.toArray().size() != p_sources.size()) {
    return fail(tr("Invalid image reference response"));
  }
  const auto strings = [](const QJsonValue &p_value, QStringList &p_output) {
    if (!p_value.isArray()) {
      return false;
    }
    const auto array = p_value.toArray();
    p_output.reserve(array.size());
    for (const auto &entry : array) {
      if (!entry.isString() || entry.toString().contains(QChar::Null)) {
        return false;
      }
      p_output.append(entry.toString());
    }
    return true;
  };
  QVector<ImageReferences> result;
  result.reserve(p_sources.size());
  for (const auto &entry : sources.toArray()) {
    const auto source = entry.toObject();
    ImageReferences references;
    if (!entry.isObject() || !source.value(QStringLiteral("complete")).isBool() ||
        !strings(source.value(QStringLiteral("images")), references.m_images) ||
        !strings(source.value(QStringLiteral("strings")), references.m_strings)) {
      return fail(tr("Invalid image reference result fields"));
    }
    references.m_complete = source.value(QStringLiteral("complete")).toBool();
    result.append(std::move(references));
  }
  return result;
}

QVector<TypstCompiler::LinkReference> TypstCompiler::collectLinkReferences(const QByteArray &p_utf8,
                                                                           QString *p_error) {
  if (p_error) {
    p_error->clear();
  }
  const auto fail = [p_error](const QString &p_message) {
    if (p_error) {
      *p_error = p_message;
    }
    return QVector<LinkReference>();
  };
  constexpr qsizetype c_headerLimit = 16 * 1024 * 1024;
  if (p_utf8.size() > c_headerLimit) {
    return fail(tr("Link reference source exceeds 16 MiB"));
  }
  if (p_utf8.contains('\0')) {
    return fail(tr("Link reference source contains a NUL"));
  }
  const QString source = QString::fromUtf8(p_utf8);
  const auto header =
      QJsonDocument(QJsonObject{{QStringLiteral("v"), 1},
                                {QStringLiteral("op"), QStringLiteral("scanLinkReferences")},
                                {QStringLiteral("source"), source}})
          .toJson(QJsonDocument::Compact);
  if (header.size() > c_headerLimit) {
    return fail(tr("Link reference request exceeds 16 MiB"));
  }
  if (vte_typst_abi_version() != 1) {
    return fail(tr("Incompatible Typst backend ABI"));
  }
  struct CollectContext {
    TypstRuntimeReply reply;
    bool duplicate = false;
  } ctx;
  const auto callback = [](void *p_context, VteTypstReply *p_reply) noexcept -> int32_t {
    try {
      TypstRuntimeReply owned(p_reply);
      auto *state = static_cast<CollectContext *>(p_context);
      if (state->reply) {
        state->duplicate = true;
        return 1;
      }
      state->reply = std::move(owned);
      return 0;
    } catch (...) {
      return 1;
    }
  };
  const int32_t status = vte_typst_scan_link_references_v1(
      reinterpret_cast<const uint8_t *>(header.constData()), size_t(header.size()), callback, &ctx);
  if (status != VTE_TYPST_OK || ctx.duplicate || !ctx.reply) {
    QString nativeError;
    if (ctx.reply) {
      size_t headerSize = 0;
      const auto *bytes = ctx.reply.header(&headerSize);
      if (bytes && headerSize > 0 && headerSize <= size_t(c_headerLimit)) {
        const auto doc = QJsonDocument::fromJson(
            QByteArray::fromRawData(reinterpret_cast<const char *>(bytes), qsizetype(headerSize)));
        nativeError = doc.object().value(QStringLiteral("message")).toString();
      }
    }
    return fail(nativeError.isEmpty()
                    ? tr("Link reference scan failed (native status %1).").arg(status)
                    : nativeError);
  }
  size_t headerSize = 0;
  size_t payloadSize = 0;
  const auto *bytes = ctx.reply.header(&headerSize);
  ctx.reply.payload(&payloadSize);
  if (!bytes || headerSize == 0 || headerSize > size_t(c_headerLimit) || payloadSize != 0) {
    return fail(tr("Invalid link reference response lengths"));
  }
  QJsonParseError parseError;
  const auto document = QJsonDocument::fromJson(
      QByteArray::fromRawData(reinterpret_cast<const char *>(bytes), qsizetype(headerSize)),
      &parseError);
  const auto object = document.object();
  const auto linksValue = object.value(QStringLiteral("links"));
  if (parseError.error != QJsonParseError::NoError || !document.isObject() ||
      object.value(QStringLiteral("v")) != QJsonValue(1) ||
      object.value(QStringLiteral("op")) != QJsonValue(QStringLiteral("linkReferences")) ||
      !linksValue.isArray()) {
    return fail(tr("Invalid link reference response"));
  }
  const auto links = linksValue.toArray();
  QVector<LinkReference> result;
  result.reserve(links.size());
  const size_t sourceBytes = static_cast<size_t>(p_utf8.size());
  for (const auto &entry : links) {
    const auto item = entry.toObject();
    const auto urlValue = item.value(QStringLiteral("url"));
    const auto sStart = item.value(QStringLiteral("sourceStart")).toDouble(-1.0);
    const auto sEnd = item.value(QStringLiteral("sourceEnd")).toDouble(-1.0);
    const auto dStart = item.value(QStringLiteral("destinationStart")).toDouble(-1.0);
    const auto dEnd = item.value(QStringLiteral("destinationEnd")).toDouble(-1.0);
    const auto line = item.value(QStringLiteral("lineNumber")).toDouble(-1.0);
    if (!entry.isObject() || !urlValue.isString() || sStart < 0 || sEnd < sStart || dStart < 0 ||
        dEnd < dStart || line < 0 || static_cast<size_t>(sEnd) > sourceBytes ||
        static_cast<size_t>(dEnd) > sourceBytes) {
      return fail(tr("Invalid link reference result fields"));
    }
    LinkReference ref;
    ref.m_url = urlValue.toString();
    ref.m_sourceStart = static_cast<size_t>(sStart);
    ref.m_sourceEnd = static_cast<size_t>(sEnd);
    ref.m_destinationStart = static_cast<size_t>(dStart);
    ref.m_destinationEnd = static_cast<size_t>(dEnd);
    ref.m_lineNumber = static_cast<int>(line);
    result.append(std::move(ref));
  }
  return result;
}

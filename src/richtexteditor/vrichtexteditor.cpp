#include <QAbstractTextDocumentLayout>
#include <QPainter>
#include <vtextedit/vrichtexteditor.h>

#include <QAbstractItemView>
#include <QActionGroup>
#include <QApplication>
#include <QBuffer>
#include <QByteArray>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QCompleter>
#include <QContextMenuEvent>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QEvent>
#include <QFontMetricsF>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QImageReader>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMimeData>
#include <QMouseEvent>
#include <QPagedPaintDevice>
#include <QPixmap>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QSvgRenderer>
#include <QTextBlock>
#include <QTextBlockFormat>
#include <QTextDocument>
#include <QTextDocumentFragment>
#include <QTextImageFormat>
#include <QTextLayout>
#include <QTextList>
#include <QTextObjectInterface>
#include <QTextTable>
#include <QTextTableCell>
#include <QTimer>
#include <QToolButton>
#include <QUrl>
#include <algorithm>
#include <cmath>

#include <private/qtextdocumentlayout_p.h>

#include "blockfloatingwidgetmgr.h"
#include <katevi/interface/kateviconfig.h>

#include "richtextformatops.h"
#include "richtexthighlighter.h"
#include "richtexthtmlcodec.h"
#include "richtextproperties.h"
#include <inputmode/abstractinputmode.h>
#include <inputmode/abstractinputmodefactory.h>
#include <inputmode/inputmodemgr.h>
#include <inputmode/texteditinputmode.h>
#include <inputmode/viinputmode.h>
#include <inputmode/viinputmodefactory.h>
#include <texteditor/extraselectionmgr.h>
#include <texteditor/findreplacehelper.h>
#include <texteditor/inputmodestatuswidget.h>
#include <texteditor/syntaxhighlighting_p.h>
#include <texteditor/texteditextraselection.h>
#include <vtextedit/spellchecker.h>
#include <vtextedit/syntaxhighlighting.h>
#include <vtextedit/texteditutils.h>
#include <vtextedit/theme.h>
#include <vtextedit/viconfig.h>
#include <vtextedit/vtextedit.h>

using namespace vte;

namespace {
QColor blendColors(const QColor &p_color1, const QColor &p_color2, int p_ratio) {
  const int r = (p_color1.red() * (255 - p_ratio) + p_color2.red() * p_ratio) / 255;
  const int g = (p_color1.green() * (255 - p_ratio) + p_color2.green() * p_ratio) / 255;
  const int b = (p_color1.blue() * (255 - p_ratio) + p_color2.blue() * p_ratio) / 255;
  return QColor(r, g, b);
}

bool isDarkPalette(const QPalette &p_palette) {
  const QColor bg = p_palette.color(QPalette::Base);
  return bg.isValid() && bg.value() < 128;
}

constexpr qint64 c_maxDataUriBytes = 32LL * 1024 * 1024;
constexpr int c_maxImageDimension = 16384;

bool isAllowedPassiveRasterFormat(const QByteArray &p_format) {
  const QByteArray fmt = p_format.toLower();
  // Explicitly exclude SVG/SVGZ (Qt's SVG handler can load nested local files via
  // QImage(filename)).
  return fmt == "png" || fmt == "jpeg" || fmt == "jpg" || fmt == "gif" || fmt == "bmp" ||
         fmt == "webp" || fmt == "ico" || fmt == "cur" || fmt == "pbm" || fmt == "pgm" ||
         fmt == "ppm" || fmt == "xbm" || fmt == "xpm";
}

QImage decodeBoundedImageBytes(const QByteArray &p_bytes) {
  if (p_bytes.isEmpty() || p_bytes.size() > c_maxDataUriBytes) {
    return QImage();
  }
  QBuffer buffer;
  buffer.setData(p_bytes);
  if (!buffer.open(QIODevice::ReadOnly)) {
    return QImage();
  }
  QImageReader reader(&buffer);
  // Probe format BEFORE calling size() or read() so SVG/SVGZ handlers are never invoked.
  const QByteArray format = reader.format();
  if (!isAllowedPassiveRasterFormat(format)) {
    return QImage();
  }
  reader.setAutoTransform(true);
  const QSize size = reader.size();
  if (size.isValid() &&
      (size.width() > c_maxImageDimension || size.height() > c_maxImageDimension)) {
    return QImage();
  }
  QImage image = reader.read();
  if (image.isNull() || image.width() > c_maxImageDimension ||
      image.height() > c_maxImageDimension) {
    return QImage();
  }
  return image;
}

QImage decodeDataUriImage(const QUrl &p_url) {
  if (p_url.scheme().compare(QLatin1String("data"), Qt::CaseInsensitive) != 0) {
    return QImage();
  }
  const QString raw = p_url.toString(QUrl::FullyEncoded);
  const int commaIdx = raw.indexOf(QLatin1Char(','));
  if (commaIdx < 0) {
    return QImage();
  }
  const QString meta = raw.mid(5, commaIdx - 5);
  if (!meta.startsWith(QLatin1String("image/"), Qt::CaseInsensitive)) {
    return QImage();
  }
  const QByteArray payload = raw.mid(commaIdx + 1).toLatin1();
  if (payload.size() > (c_maxDataUriBytes * 4) / 3 + 16) {
    return QImage();
  }
  QByteArray decoded;
  if (meta.contains(QLatin1String(";base64"), Qt::CaseInsensitive)) {
    decoded = QByteArray::fromBase64(payload);
  } else {
    decoded = QByteArray::fromPercentEncoding(payload);
  }
  return decodeBoundedImageBytes(decoded);
}

// Lucide icons (ISC license): copy, check, chevrons-down-up (collapse), chevrons-up-down (expand).
constexpr const char *c_lucideCopySvg =
    "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"24\" height=\"24\" viewBox=\"0 0 24 24\" "
    "fill=\"none\" stroke=\"currentColor\" stroke-width=\"2\" stroke-linecap=\"round\" "
    "stroke-linejoin=\"round\">"
    "<rect width=\"14\" height=\"14\" x=\"8\" y=\"8\" rx=\"2\" ry=\"2\"/>"
    "<path d=\"M4 16c-1.1 0-2-.9-2-2V4c0-1.1.9-2 2-2h10c1.1 0 2 .9 2 2\"/>"
    "</svg>";

constexpr const char *c_lucideCheckSvg =
    "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"24\" height=\"24\" viewBox=\"0 0 24 24\" "
    "fill=\"none\" stroke=\"currentColor\" stroke-width=\"2\" stroke-linecap=\"round\" "
    "stroke-linejoin=\"round\">"
    "<path d=\"M20 6 9 17l-5-5\"/>"
    "</svg>";

constexpr const char *c_lucideCollapseSvg =
    "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"24\" height=\"24\" viewBox=\"0 0 24 24\" "
    "fill=\"none\" stroke=\"currentColor\" stroke-width=\"2\" stroke-linecap=\"round\" "
    "stroke-linejoin=\"round\">"
    "<path d=\"m7 20 5-5 5 5\"/>"
    "<path d=\"m7 4 5 5 5-5\"/>"
    "</svg>";

constexpr const char *c_lucideExpandSvg =
    "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"24\" height=\"24\" viewBox=\"0 0 24 24\" "
    "fill=\"none\" stroke=\"currentColor\" stroke-width=\"2\" stroke-linecap=\"round\" "
    "stroke-linejoin=\"round\">"
    "<path d=\"m7 15 5 5 5-5\"/>"
    "<path d=\"m7 9 5-5 5 5\"/>"
    "</svg>";

QIcon renderLucideSvgIcon(const char *p_svgTemplate, const QColor &p_color) {
  const QColor fg = p_color.isValid() ? p_color : QColor(Qt::black);
  QByteArray svg(p_svgTemplate);
  svg.replace("currentColor", fg.name(QColor::HexRgb).toLatin1());
  QSvgRenderer renderer(svg);
  QIcon icon;
  for (const int px : {16, 24, 32}) {
    QPixmap pm(px, px);
    pm.fill(Qt::transparent);
    QPainter painter(&pm);
    renderer.render(&painter, QRectF(0, 0, px, px));
    icon.addPixmap(pm);
  }
  return icon;
}
constexpr int c_codeBlockCollapsedVisibleLines = 3;

// Input mode interface for VRichTextEditor that mirrors EditorInputMode's
// folding contract for collapsed code blocks: lineToVisibleLine/visibleLineToLine
// map visible lines (O(1) identity fast path when nothing is collapsed), and
// updateCursor() reveals any collapsed code group before installing the cursor.
class RichTextInputMode : public TextEditInputMode {
public:
  RichTextInputMode(VTextEdit *p_textEdit, std::function<bool()> p_hasCollapsed,
                    std::function<void(const QTextBlock &)> p_revealBlock)
      : TextEditInputMode(p_textEdit), m_hasCollapsed(std::move(p_hasCollapsed)),
        m_revealBlock(std::move(p_revealBlock)) {}

  void updateCursor(int p_line, int p_column) Q_DECL_OVERRIDE {
    auto *doc = document();
    if (!doc) {
      return;
    }
    QTextBlock block = doc->findBlockByNumber(p_line);
    if (!block.isValid()) {
      return;
    }
    if (!block.isVisible() && m_revealBlock) {
      m_revealBlock(block);
      block = doc->findBlockByNumber(p_line);
    }
    if (!block.isValid() || !block.isVisible()) {
      return;
    }
    TextEditInputMode::updateCursor(p_line, p_column);
  }

  int lineToVisibleLine(int p_line) const Q_DECL_OVERRIDE {
    if (!m_hasCollapsed || !m_hasCollapsed()) {
      return p_line;
    }
    auto *doc = document();
    if (!doc || p_line <= 0) {
      return qMax(0, p_line);
    }
    int visible = 0;
    for (QTextBlock b = doc->firstBlock(); b.isValid() && b.blockNumber() < p_line; b = b.next()) {
      if (b.isVisible()) {
        ++visible;
      }
    }
    return visible;
  }

  int visibleLineToLine(int p_visibleLine) const Q_DECL_OVERRIDE {
    if (!m_hasCollapsed || !m_hasCollapsed()) {
      return p_visibleLine;
    }
    auto *doc = document();
    if (!doc || p_visibleLine <= 0) {
      return 0;
    }
    int seen = 0;
    int lastVisibleNum = 0;
    for (QTextBlock b = doc->firstBlock(); b.isValid(); b = b.next()) {
      if (b.isVisible()) {
        lastVisibleNum = b.blockNumber();
        if (seen == p_visibleLine) {
          return lastVisibleNum;
        }
        ++seen;
      }
    }
    return lastVisibleNum;
  }

private:
  std::function<bool()> m_hasCollapsed;
  std::function<void(const QTextBlock &)> m_revealBlock;
};

bool isAtTrailingLinkBoundary(const QTextCursor &p_cursor) {
  if (p_cursor.isNull() || p_cursor.hasSelection()) {
    return false;
  }
  const QTextCharFormat curFmt = p_cursor.charFormat();
  if (!curFmt.isAnchor() || curFmt.anchorHref().isEmpty()) {
    return false;
  }
  const QTextBlock block = p_cursor.block();
  if (!block.isValid()) {
    return false;
  }
  const int pos = p_cursor.position();
  if (pos <= block.position()) {
    return false;
  }
  const int blockEnd = block.position() + block.length() - 1;
  if (pos >= blockEnd) {
    return true;
  }
  const QString href = curFmt.anchorHref();
  for (auto it = block.begin(); !it.atEnd(); ++it) {
    const QTextFragment frag = it.fragment();
    if (!frag.isValid() || frag.length() <= 0) {
      continue;
    }
    const int fStart = frag.position();
    const int fEnd = fStart + frag.length();
    if (pos >= fStart && pos < fEnd) {
      const QTextCharFormat nextFmt = frag.charFormat();
      return !(nextFmt.isAnchor() && nextFmt.anchorHref() == href);
    }
  }
  return true;
}

bool exitTrailingLinkFormat(VTextEdit *p_textEdit, const Theme *p_theme) {
  if (!p_textEdit || p_textEdit->isReadOnly()) {
    return false;
  }
  if (!isAtTrailingLinkBoundary(p_textEdit->textCursor())) {
    return false;
  }
  QTextCharFormat fmt = p_textEdit->currentCharFormat();
  const bool hadFgProvenance = fmt.hasProperty(c_richTextThemeOwnedFgProperty);
  RichTextFormatOps::stripLinkFormatting(fmt, p_theme);
  if (!hadFgProvenance && fmt.hasProperty(QTextFormat::ForegroundBrush)) {
    const QColor fg = fmt.foreground().color();
    if (fg == p_textEdit->palette().color(QPalette::Link) ||
        fg == QApplication::palette().color(QPalette::Link)) {
      fmt.clearProperty(QTextFormat::ForegroundBrush);
    }
  }
  p_textEdit->setCurrentCharFormat(fmt);
  return true;
}
} // namespace

// Non-destructive QTextObjectInterface for QTextFormat::ImageObject that clamps
// wide images proportionally to the available content width and/or configured
// pixel cap without mutating QTextImageFormat, toHtml(), dirty flag, or undo.
// Fail-closed QTextDocument subclass.
// When a ResourceLoader is installed:
// 1. baseUrl() is set to VRichTextEditor::opaqueResourceBaseUrl() ("vxnote://note/").
// 2. A document-level resourceProvider is installed so QTextDocument::resource()
//    NEVER falls through to the global default QTextDocument::defaultResourceProvider().
// 3. loadResource() never calls QTextDocument::loadResource() (no QFile fallback).
// 4. RichTextImageHandler skips local-file fallback when hasResourceLoader() is true.
class vte::RichTextDocument : public QTextDocument {
  Q_OBJECT
public:
  explicit RichTextDocument(QObject *p_parent = nullptr) : QTextDocument(p_parent) {}

  void setResourceLoader(VRichTextEditor::ResourceLoader p_loader) {
    m_loader = std::move(p_loader);
    if (m_loader) {
      setResourceProvider([](const QUrl &) -> QVariant { return QVariant(); });
      setBaseUrl(VRichTextEditor::opaqueResourceBaseUrl());
    } else {
      setResourceProvider(QTextDocument::ResourceProvider());
      setBaseUrl(QUrl());
    }
    clearResourceCache();
  }

  bool hasResourceLoader() const { return static_cast<bool>(m_loader); }

  const VRichTextEditor::ResourceLoader &resourceLoader() const { return m_loader; }

  void clearResourceCache() {
    m_cache.clear();
    for (const auto &key : m_cachedUrls) {
      addResource(key.first, key.second, QVariant());
    }
    m_cachedUrls.clear();
    markContentsDirty(0, characterCount());
  }

  struct LineStartFormatSnapshot {
    int m_lineStartPosition = -1;
    int m_lineTextLength = 0;
    int m_documentRevision = -1;
    const Theme *m_theme = nullptr;
    QTextCharFormat m_charFormat;
    bool m_valid = false;
  };

  void observeHistory() {
    m_undoSteps = availableUndoSteps();
    m_redoSteps = availableRedoSteps();
    m_redoAvailable = isRedoAvailable();
  }

  void resetHistoryIfCleared() {
    if (!isUndoAvailable() && !isRedoAvailable()) {
      m_undoSteps = 0;
      m_redoSteps = 0;
      m_redoAvailable = false;
    }
  }

  bool isHistoryReplay(bool p_fromNewCommand) const {
    if (!isUndoRedoEnabled() || p_fromNewCommand) {
      return false;
    }
    const int undo = availableUndoSteps();
    const int redo = availableRedoSteps();
    return undo < m_undoSteps || (undo > m_undoSteps && (redo < m_redoSteps || m_redoAvailable));
  }

  void updateLineStartFormatSnapshot(const QTextCursor &p_cursor, const Theme *p_theme) {
    if (m_lineStartFormatSnapshot.m_valid && !p_cursor.isNull() &&
        !p_cursor.hasComplexSelection() &&
        m_lineStartFormatSnapshot.m_documentRevision == revision() &&
        m_lineStartFormatSnapshot.m_theme == p_theme) {
      const int selStart = p_cursor.selectionStart();
      const int lineStart = m_lineStartFormatSnapshot.m_lineStartPosition;
      const int lineEnd = lineStart + m_lineStartFormatSnapshot.m_lineTextLength;
      if (selStart >= lineStart && selStart <= lineEnd) {
        return;
      }
    }
    m_lineStartFormatSnapshot = {};
    if (p_cursor.isNull() || p_cursor.hasComplexSelection()) {
      return;
    }
    const int selStart = p_cursor.selectionStart();
    const QTextBlock block = findBlock(selStart);
    if (!block.isValid() || VRichTextEditor::isCodeBlockFormat(block.blockFormat())) {
      return;
    }
    const QString blockText = block.text();
    if (blockText.isEmpty()) {
      return;
    }
    const int blockPos = block.position();
    const int relPos = qBound(0, selStart - blockPos, blockText.length());
    const int prevSep = relPos > 0 ? blockText.lastIndexOf(QChar::LineSeparator, relPos - 1) : -1;
    const int lineStartRel = prevSep >= 0 ? (prevSep + 1) : 0;
    const int nextSep = blockText.indexOf(QChar::LineSeparator, lineStartRel);
    const int lineEndRel = nextSep >= 0 ? nextSep : blockText.length();
    const int lineTextLen = lineEndRel - lineStartRel;
    if (lineTextLen <= 0) {
      return;
    }
    const int lineStartPos = blockPos + lineStartRel;
    if (characterAt(lineStartPos) == QChar::ObjectReplacementCharacter) {
      return;
    }
    QTextCharFormat fmt;
    bool foundFragment = false;
    for (auto it = block.begin(); !it.atEnd(); ++it) {
      const QTextFragment frag = it.fragment();
      if (!frag.isValid() || frag.length() <= 0) {
        continue;
      }
      if (frag.position() <= lineStartPos && lineStartPos < frag.position() + frag.length()) {
        fmt = frag.charFormat();
        foundFragment = true;
        break;
      }
    }
    if (!foundFragment || fmt.objectType() != QTextFormat::NoObject || fmt.isImageFormat()) {
      return;
    }
    if (fmt.isAnchor() || !fmt.anchorHref().isEmpty()) {
      if (!fmt.anchorHref().isEmpty()) {
        RichTextFormatOps::stripLinkFormatting(fmt, p_theme);
      } else {
        fmt.setAnchor(false);
        fmt.clearProperty(QTextFormat::AnchorName);
      }
    }
    m_lineStartFormatSnapshot.m_lineStartPosition = lineStartPos;
    m_lineStartFormatSnapshot.m_lineTextLength = lineTextLen;
    m_lineStartFormatSnapshot.m_documentRevision = revision();
    m_lineStartFormatSnapshot.m_theme = p_theme;
    m_lineStartFormatSnapshot.m_charFormat = fmt;
    m_lineStartFormatSnapshot.m_valid = true;
  }

  const LineStartFormatSnapshot &lineStartFormatSnapshot() const {
    return m_lineStartFormatSnapshot;
  }

protected:
  QVariant loadResource(int p_type, const QUrl &p_name) override {
    const QUrl resolved = baseUrl().isValid() ? baseUrl().resolved(p_name) : p_name;
    const QString cacheKey = resolved.toString(QUrl::FullyEncoded);
    auto it = m_cache.constFind(cacheKey);
    if (it != m_cache.constEnd()) {
      return it.value();
    }

    QVariant result;
    if (p_type == QTextDocument::ImageResource) {
      if (resolved.scheme().compare(QLatin1String("data"), Qt::CaseInsensitive) == 0) {
        const QImage img = decodeDataUriImage(resolved);
        if (!img.isNull()) {
          result = QVariant::fromValue(img);
        }
      } else if (!m_loader) {
        QString localPath;
        if (resolved.isLocalFile()) {
          localPath = resolved.toLocalFile();
        } else if (p_name.scheme().isEmpty() && !p_name.toString().isEmpty()) {
          localPath = p_name.toString();
        }
        if (!localPath.isEmpty()) {
          QImage img(localPath);
          if (!img.isNull()) {
            result = QVariant::fromValue(img);
          }
        }
      } else {
        const QVariant loaded = m_loader(p_type, resolved);
        if (loaded.userType() == QMetaType::QImage) {
          const QImage img = qvariant_cast<QImage>(loaded);
          if (!img.isNull()) {
            result = QVariant::fromValue(img);
          }
        } else if (loaded.userType() == QMetaType::QPixmap) {
          const QPixmap pm = qvariant_cast<QPixmap>(loaded);
          if (!pm.isNull()) {
            result = QVariant::fromValue(pm.toImage());
          }
        }
      }
    }

    m_cache.insert(cacheKey, result);
    m_cachedUrls.append(qMakePair(p_type, p_name));
    if (resolved != p_name) {
      m_cachedUrls.append(qMakePair(p_type, resolved));
    }
    return result;
  }

private:
  VRichTextEditor::ResourceLoader m_loader;
  QHash<QString, QVariant> m_cache;
  QVector<QPair<int, QUrl>> m_cachedUrls;
  LineStartFormatSnapshot m_lineStartFormatSnapshot;
  int m_undoSteps = 0;
  int m_redoSteps = 0;
  bool m_redoAvailable = false;
};

class vte::RichTextImageHandler : public QObject, public QTextObjectInterface {
  Q_OBJECT
  Q_INTERFACES(QTextObjectInterface)
public:
  explicit RichTextImageHandler(VTextEdit *p_textEdit, QObject *p_parent = nullptr)
      : QObject(p_parent), m_textEdit(p_textEdit) {}
  void setClamping(bool p_constrainToViewport, int p_maxWidth) {
    m_constrainToViewport = p_constrainToViewport;
    m_maxImageWidth = p_maxWidth;
  }

  bool hasImages() const { return m_hasImages; }
  void resetHasImages() { m_hasImages = false; }

  static QImage resolveImage(QTextDocument *p_doc, const QTextImageFormat &p_fmt) {
    if (!p_doc) {
      return QImage();
    }
    const QString name = p_fmt.name();
    if (name.isEmpty()) {
      return QImage();
    }

    auto extractImage = [](const QVariant &p_var) -> QImage {
      if (p_var.userType() == QMetaType::QImage) {
        return qvariant_cast<QImage>(p_var);
      }
      if (p_var.userType() == QMetaType::QPixmap) {
        return qvariant_cast<QPixmap>(p_var).toImage();
      }
      if (p_var.userType() == QMetaType::QByteArray) {
        QImage img;
        img.loadFromData(p_var.toByteArray());
        return img;
      }
      return QImage();
    };

    // 1. Query QTextDocument::resource() first (covers addResource(), data: URIs,
    //    relative paths resolved via baseUrl(), file:// URLs, and qrc:/ URLs).
    QImage img = extractImage(p_doc->resource(QTextDocument::ImageResource, QUrl(name)));
    if (!img.isNull()) {
      return img;
    }
    if (!p_doc->baseUrl().isEmpty()) {
      const QUrl resolved = p_doc->baseUrl().resolved(QUrl(name));
      img = extractImage(p_doc->resource(QTextDocument::ImageResource, resolved));
      if (!img.isNull()) {
        return img;
      }
    }

    // Fail-closed: when a ResourceLoader is active on RichTextDocument, never
    // fall back to QImage::load(filename) or qrc paths.
    if (auto *richDoc = qobject_cast<RichTextDocument *>(p_doc);
        richDoc && richDoc->hasResourceLoader()) {
      return QImage();
    }

    // 2. Qt resource shorthand ":/..." or local file path fallback.
    if (name.startsWith(QLatin1String(":/"))) {
      img.load(name);
      if (!img.isNull()) {
        return img;
      }
    }
    const QUrl url(name);
    if (url.isLocalFile()) {
      img.load(url.toLocalFile());
      if (!img.isNull()) {
        return img;
      }
    }
    if (!p_doc->baseUrl().isEmpty()) {
      const QUrl resolved = p_doc->baseUrl().resolved(url);
      if (resolved.isLocalFile()) {
        img.load(resolved.toLocalFile());
      }
    }
    return img;
  }

  static QSizeF unclampedLogicalSize(const QTextImageFormat &p_fmt, const QImage &p_img) {
    QSizeF naturalSize;
    if (!p_img.isNull()) {
      const qreal dpr = p_img.devicePixelRatio() > 0.0 ? p_img.devicePixelRatio() : 1.0;
      naturalSize = QSizeF(p_img.width() / dpr, p_img.height() / dpr);
    }

    const bool hasW = p_fmt.hasProperty(QTextFormat::ImageWidth) && p_fmt.width() > 0.0;
    const bool hasH = p_fmt.hasProperty(QTextFormat::ImageHeight) && p_fmt.height() > 0.0;
    if (hasW && hasH) {
      return QSizeF(p_fmt.width(), p_fmt.height());
    }
    if (hasW) {
      const qreal h = (!naturalSize.isEmpty() && naturalSize.width() > 0.0)
                          ? (p_fmt.width() * naturalSize.height() / naturalSize.width())
                          : p_fmt.width();
      return QSizeF(p_fmt.width(), h);
    }
    if (hasH) {
      const qreal w = (!naturalSize.isEmpty() && naturalSize.height() > 0.0)
                          ? (p_fmt.height() * naturalSize.width() / naturalSize.height())
                          : p_fmt.height();
      return QSizeF(w, p_fmt.height());
    }
    if (!naturalSize.isEmpty()) {
      return naturalSize;
    }
    return QSizeF(24.0, 24.0);
  }

  QSizeF intrinsicSize(QTextDocument *p_doc, int p_posInDocument,
                       const QTextFormat &p_format) Q_DECL_OVERRIDE {
    m_hasImages = true;
    const QTextImageFormat imgFmt = p_format.toImageFormat();
    const QImage img = resolveImage(p_doc, imgFmt);
    QSizeF sz = unclampedLogicalSize(imgFmt, img);

    const qreal cap = effectiveMaxWidth(p_doc, p_posInDocument);
    if (cap > 0.0 && sz.width() > cap) {
      const qreal scale = cap / sz.width();
      sz = QSizeF(cap, qMax(1.0, sz.height() * scale));
    }

    if (!m_textEdit && p_doc && p_doc->documentLayout()) {
      if (QPaintDevice *pd = p_doc->documentLayout()->paintDevice()) {
        const qreal dpiX = pd->logicalDpiX() > 0 ? static_cast<qreal>(pd->logicalDpiX()) : 96.0;
        const qreal dpiY = pd->logicalDpiY() > 0 ? static_cast<qreal>(pd->logicalDpiY()) : 96.0;
        sz.setWidth(sz.width() * dpiX / 96.0);
        sz.setHeight(sz.height() * dpiY / 96.0);
      }
    }
    return sz;
  }

  void drawObject(QPainter *p_painter, const QRectF &p_rect, QTextDocument *p_doc,
                  int p_posInDocument, const QTextFormat &p_format) Q_DECL_OVERRIDE {
    Q_UNUSED(p_posInDocument);
    const QTextImageFormat imgFmt = p_format.toImageFormat();
    const QImage img = resolveImage(p_doc, imgFmt);
    if (!img.isNull()) {
      p_painter->save();
      p_painter->setRenderHint(QPainter::SmoothPixmapTransform, true);
      p_painter->drawImage(p_rect, img);
      p_painter->restore();
    } else {
      p_painter->save();
      p_painter->setPen(QColor(0x99, 0x99, 0x99));
      p_painter->drawRect(p_rect.adjusted(0.5, 0.5, -0.5, -0.5));
      p_painter->restore();
    }
  }

private:
  qreal effectiveMaxWidth(QTextDocument *p_doc, int p_posInDocument) const {
    qreal cap = -1.0;
    if (m_constrainToViewport && m_textEdit && m_textEdit->viewport() && p_doc) {
      qreal avail = static_cast<qreal>(m_textEdit->viewport()->width());
      avail -= 2.0 * p_doc->documentMargin();

      QTextBlock blk = p_doc->findBlock(p_posInDocument);
      if (blk.isValid()) {
        QTextCursor c(blk);
        // Walk enclosing frame chain outermost -> innermost without recursive layout queries.
        QVector<QTextFrame *> chain;
        for (QTextFrame *f = c.currentFrame(); f && f != p_doc->rootFrame(); f = f->parentFrame()) {
          chain.append(f);
        }
        for (int i = chain.size() - 1; i >= 0; --i) {
          QTextFrame *f = chain[i];
          const QTextFrameFormat ff = f->frameFormat();
          const QTextLength fw = ff.width();
          if (fw.type() == QTextLength::FixedLength && fw.rawValue() > 0.0) {
            avail = qMin(avail, fw.rawValue());
          } else if (fw.type() == QTextLength::PercentageLength && fw.rawValue() > 0.0) {
            avail = qMin(avail, avail * (fw.rawValue() / 100.0));
          }
          if (auto *table = qobject_cast<QTextTable *>(f)) {
            const QTextTableFormat tf = table->format();
            const int cols = qMax(1, table->columns());
            // Use position-based cellAt(int) instead of constructing a QTextCursor
            // inside intrinsicSize(), which can trigger recursive document layout.
            const QTextTableCell cell = table->cellAt(p_posInDocument);
            const int col = cell.isValid() ? cell.column() : 0;
            const int span = cell.isValid() ? qMax(1, cell.columnSpan()) : 1;
            const qreal tableInner =
                qMax(1.0, avail - tf.leftMargin() - tf.rightMargin() - 2.0 * tf.border());
            const qreal spacing = tf.cellSpacing();
            const qreal defaultPad = tf.cellPadding();
            // Deduct total inter-cell spacing before distributing percentage/variable columns.
            const qreal usable = qMax(1.0, tableInner - (cols + 1) * spacing);
            const auto constraints = tf.columnWidthConstraints();
            qreal cellOuter = 0.0;
            if (constraints.size() == cols) {
              qreal fixedSum = 0.0;
              qreal pctSum = 0.0;
              int varCols = 0;
              for (int k = 0; k < cols; ++k) {
                if (constraints[k].type() == QTextLength::FixedLength) {
                  fixedSum += constraints[k].rawValue();
                } else if (constraints[k].type() == QTextLength::PercentageLength) {
                  pctSum += constraints[k].rawValue();
                } else {
                  ++varCols;
                }
              }
              const qreal pctPx = usable * (pctSum / 100.0);
              const qreal remForVar = qMax(1.0, usable - fixedSum - pctPx);
              for (int k = col; k < qMin(cols, col + span); ++k) {
                if (constraints[k].type() == QTextLength::FixedLength) {
                  cellOuter += constraints[k].rawValue();
                } else if (constraints[k].type() == QTextLength::PercentageLength) {
                  cellOuter += usable * (constraints[k].rawValue() / 100.0);
                } else {
                  cellOuter += remForVar / static_cast<qreal>(qMax(1, varCols));
                }
              }
            } else {
              cellOuter = (usable / static_cast<qreal>(cols)) * static_cast<qreal>(span);
            }
            qreal padL = defaultPad;
            qreal padR = defaultPad;
            if (cell.isValid()) {
              const QTextTableCellFormat cf = cell.format().toTableCellFormat();
              if (cf.hasProperty(QTextFormat::TableCellLeftPadding)) {
                padL = cf.leftPadding();
              }
              if (cf.hasProperty(QTextFormat::TableCellRightPadding)) {
                padR = cf.rightPadding();
              }
            }
            avail = qMax(1.0, cellOuter - padL - padR);
          } else {
            avail -= (ff.leftMargin() + ff.rightMargin() + 2.0 * ff.padding() + 2.0 * ff.border());
          }
        }

        if (QTextList *list = c.currentList()) {
          avail -= list->format().indent() * p_doc->indentWidth();
        }
        const QTextBlockFormat bf = blk.blockFormat();
        avail -= (bf.leftMargin() + bf.rightMargin() + bf.indent() * p_doc->indentWidth());
      }
      // Small safety margin so images never graze the right edge or trigger horizontal scroll.
      avail -= 2.0;
      cap = qMax(1.0, avail);
    }

    if (m_maxImageWidth > 0) {
      const qreal fixedCap = static_cast<qreal>(m_maxImageWidth);
      cap = (cap > 0.0) ? qMin(cap, fixedCap) : fixedCap;
    }
    return cap;
  }

  QPointer<VTextEdit> m_textEdit;
  bool m_constrainToViewport = true;
  int m_maxImageWidth = 0;
  mutable bool m_hasImages = false;
};

bool RichTextFormatState::operator==(const RichTextFormatState &p_other) const {
  return m_bold == p_other.m_bold && m_italic == p_other.m_italic &&
         m_underline == p_other.m_underline && m_strikethrough == p_other.m_strikethrough &&
         m_inlineCode == p_other.m_inlineCode && m_textColor == p_other.m_textColor &&
         m_backgroundColor == p_other.m_backgroundColor && m_fontFamily == p_other.m_fontFamily &&
         qFuzzyCompare(m_fontPointSize + 1.0, p_other.m_fontPointSize + 1.0) &&
         m_headingLevel == p_other.m_headingLevel && m_alignment == p_other.m_alignment &&
         m_listStyle == p_other.m_listStyle && m_taskList == p_other.m_taskList &&
         m_checkedTaskList == p_other.m_checkedTaskList &&
         m_inBlockquote == p_other.m_inBlockquote && m_inCodeBlock == p_other.m_inCodeBlock &&
         m_codeBlockLanguage == p_other.m_codeBlockLanguage && m_linkHref == p_other.m_linkHref &&
         m_inTable == p_other.m_inTable && m_canMergeTableCells == p_other.m_canMergeTableCells &&
         m_canSplitTableCell == p_other.m_canSplitTableCell;
}

VRichTextEditor::VRichTextEditor(const QSharedPointer<RichTextEditorConfig> &p_config,
                                 QWidget *p_parent)
    : VRichTextEditor(p_config, nullptr, p_parent) {}

VRichTextEditor::VRichTextEditor(const QSharedPointer<RichTextEditorConfig> &p_config,
                                 const QSharedPointer<TextEditorParameters> &p_paras,
                                 QWidget *p_parent)
    : QWidget(p_parent), m_config(p_config), m_parameters(p_paras) {
  init();
}

void VRichTextEditor::init() {
  if (!m_config) {
    m_config = QSharedPointer<RichTextEditorConfig>::create();
  }
  if (!m_parameters) {
    m_parameters = QSharedPointer<TextEditorParameters>::create();
  }

  setupUI();
  setupExtraSelection();
  setupHighlighter();
  m_imageHandler = new RichTextImageHandler(m_textEdit, this);
  if (auto *layout = m_textEdit->document()->documentLayout()) {
    layout->registerHandler(QTextFormat::ImageObject, m_imageHandler);
  }
  connect(m_textEdit, &VTextEdit::resized, this, [this]() {
    relayoutImages();
    updateCodeBlockBackgroundSelections();
  });
  m_floatingWidgetMgr = new BlockFloatingWidgetMgr(m_textEdit, this);
  setupCodeBlockLanguageSelector();

  // Install all permanent connections before the input mode is created, so that
  // a widget constructed directly in Vi mode is fully consistent.
  connect(this, &VRichTextEditor::modeChanged, this, &VRichTextEditor::updateInputMethodEnabled);
  connect(m_textEdit, &VTextEdit::contentsChanged, this, &VRichTextEditor::clearFindResultCache);

  connect(m_textEdit, &VTextEdit::canInsertFromMimeDataRequested, this,
          &VRichTextEditor::canInsertFromMimeDataRequested);
  connect(m_textEdit, &VTextEdit::insertFromMimeDataRequested, this,
          [this](const QMimeData *p_source, bool *p_handled) {
            emit insertFromMimeDataRequested(p_source, p_handled);
            if (!*p_handled && handleCodeBlockMimeInsertion(p_source)) {
              *p_handled = true;
            }
            if (!*p_handled && p_source && p_source->hasHtml()) {
              const QString origHtml = p_source->html();
              const QString normalizedHtml = RichTextHtmlCodec::normalizePastedHtml(origHtml);
              if (handleCodeBlockHtmlMimeInsertion(normalizedHtml)) {
                *p_handled = true;
              } else if (normalizedHtml != origHtml) {
                QMimeData normalizedMime;
                normalizedMime.setHtml(normalizedHtml);
                if (p_source->hasText()) {
                  normalizedMime.setText(p_source->text());
                }
                m_textEdit->insertFromMimeDataOfBase(&normalizedMime);
                *p_handled = true;
              }
            }
          });
  connect(m_textEdit, &VTextEdit::createMimeDataFromSelectionRequested, this,
          [this](QMimeData *p_mimeData) {
            normalizeSelectionMimeData(p_mimeData);
            emit createMimeDataFromSelectionRequested(p_mimeData);
          });

  m_formatStateTimer = new QTimer(this);
  m_formatStateTimer->setSingleShot(true);
  m_formatStateTimer->setInterval(0);
  connect(m_formatStateTimer, &QTimer::timeout, this, &VRichTextEditor::emitFormatStateIfChanged);
  connect(m_textEdit, &QTextEdit::cursorPositionChanged, this,
          &VRichTextEditor::scheduleFormatStateUpdate);
  connect(m_textEdit, &QTextEdit::cursorPositionChanged, this,
          &VRichTextEditor::updateCodeBlockLanguageSelector);
  connect(m_textEdit, &QTextEdit::selectionChanged, this,
          &VRichTextEditor::scheduleFormatStateUpdate);
  connect(m_textEdit, &QTextEdit::currentCharFormatChanged, this,
          &VRichTextEditor::scheduleFormatStateUpdate);
  connect(m_textEdit, &VTextEdit::contentsChanged, this,
          &VRichTextEditor::scheduleFormatStateUpdate);
  auto refreshLineStartSnapshot = [this]() {
    if (m_document && m_textEdit) {
      m_document->updateLineStartFormatSnapshot(m_textEdit->textCursor(), m_config->m_theme.data());
    }
  };
  connect(m_textEdit, &QTextEdit::cursorPositionChanged, this, refreshLineStartSnapshot);
  connect(m_textEdit, &QTextEdit::selectionChanged, this, refreshLineStartSnapshot);
  connect(m_textEdit, &VTextEdit::contentsChanged, this, refreshLineStartSnapshot);
  auto clearTrailingLink = [this]() {
    if (exitTrailingLinkFormat(m_textEdit, m_config->m_theme.data())) {
      scheduleFormatStateUpdate();
    }
  };
  connect(m_textEdit, &QTextEdit::cursorPositionChanged, this, clearTrailingLink);
  connect(m_textEdit, &QTextEdit::selectionChanged, this, clearTrailingLink);
  connect(m_textEdit, &QTextEdit::currentCharFormatChanged, this, clearTrailingLink);
  connect(m_textEdit, &VTextEdit::contentsChanged, this, clearTrailingLink);
  connect(m_textEdit, &VTextEdit::contentsChanged, this, [this]() {
    if (m_hasCollapsedCodeBlocks) {
      ensureHiddenBlocksConsistent();
    }
    if (!isCodeBlockSelectorInteracting()) {
      // only re-hit-test if the pointer is actively inside the viewport.
      m_hasHoveredCodeBlock = false;
      m_hoveredCodeBlockNum = -1;
    }
    updateCodeBlockBackgroundSelections();
    updateCodeBlockLanguageSelector();
  });
  connect(m_textEdit->document(), &QTextDocument::contentsChange, this,
          &VRichTextEditor::handleContentsChange);
  connect(m_textEdit->document(), &QTextDocument::undoCommandAdded, this,
          &VRichTextEditor::handleUndoCommandAdded);
  auto syncClearedHistory = [this]() {
    if (m_document) {
      m_document->resetHistoryIfCleared();
    }
  };
  connect(m_textEdit->document(), &QTextDocument::undoAvailable, this, syncClearedHistory);
  connect(m_textEdit->document(), &QTextDocument::redoAvailable, this, syncClearedHistory);
  if (auto *vsb = m_textEdit->verticalScrollBar()) {
    connect(vsb, &QScrollBar::valueChanged, this, [this]() {
      if (m_pointerInsideViewport && !isCodeBlockSelectorInteracting()) {
        updateHoveredCodeBlock(m_lastHoverViewportPos);
      }
    });
  }
  if (auto *hsb = m_textEdit->horizontalScrollBar()) {
    connect(hsb, &QScrollBar::valueChanged, this, [this]() {
      if (m_pointerInsideViewport && !isCodeBlockSelectorInteracting()) {
        updateHoveredCodeBlock(m_lastHoverViewportPos);
      }
    });
  }
  updateFromConfig();
  updateSpellCheck();

  m_lastFormatState = formatState();
  m_extraSelectionMgr->updateAllExtraSelections();
  if (m_document) {
    m_document->observeHistory();
    m_document->updateLineStartFormatSnapshot(m_textEdit->textCursor(), m_config->m_theme.data());
  }
}

VRichTextEditor::~VRichTextEditor() {
  // AbstractInputMode holds a raw pointer to the interface, so the mode must be
  // torn down while the interface is still alive.
  detachInputModeStatusWidget();

  if (m_textEdit) {
    m_textEdit->setInputMode(QSharedPointer<AbstractInputMode>());
  }
}

namespace {
// A clip edge can land midway through a cell. Include its siblings as well:
// block order within a table is not necessarily top-to-bottom on screen.
QTextBlock markerBoundary(const VTextEdit *p_edit, const QRect &p_clip, bool p_first) {
  const auto cursor = p_edit->cursorForPosition(
      p_first ? QPoint(0, p_clip.top()) : QPoint(p_edit->viewport()->width() - 1, p_clip.bottom()));
  if (auto *table = cursor.currentTable()) {
    const auto cell = table->cellAt(cursor);
    if (cell.isValid()) {
      return p_first ? table->cellAt(cell.row(), 0).firstCursorPosition().block()
                     : table->cellAt(cell.row() + cell.rowSpan() - 1, table->columns() - 1)
                           .lastCursorPosition()
                           .block();
    }
  }
  return cursor.block();
}

void paintTaskMarkers(VTextEdit *p_edit, QPainter &p_painter, const QRect &p_clip,
                      const QPalette &p_palette) {
  auto *doc = p_edit->document();
  auto *layout = doc->documentLayout();
  const auto *bar = p_edit->horizontalScrollBar();
  const QPoint scroll(p_edit->isRightToLeft() ? bar->maximum() - bar->value() : bar->value(),
                      p_edit->verticalScrollBar()->value());
  const auto first = markerBoundary(p_edit, p_clip, true);
  const auto last = markerBoundary(p_edit, p_clip, false);
  const auto cursor = p_edit->textCursor();
  const auto base = p_palette.color(QPalette::Base);
  const auto border = blendColors(base, p_palette.color(QPalette::Text), 145);
  const auto accent = p_edit->palette().color(QPalette::Active, QPalette::Accent);
  const auto tick = qGray(accent.rgb()) > 160 ? Qt::black : Qt::white;

  p_painter.save();
  p_painter.setRenderHint(QPainter::Antialiasing);
  for (auto block = first; block.isValid() && block.position() <= last.position();
       block = block.next()) {
    if (!block.isVisible() || !block.textList()) {
      continue;
    }
    const auto format = block.blockFormat();
    const auto marker = format.marker();
    if (marker != QTextBlockFormat::MarkerType::Checked &&
        marker != QTextBlockFormat::MarkerType::Unchecked) {
      continue;
    }
    const auto origin = layout->blockBoundingRect(block).topLeft().toPoint() - scroll;
    const auto *lines = block.layout();
    if (!lines || !lines->lineCount()) {
      continue;
    }
    // Match Qt 6 QTextDocumentLayout::drawListItem: the native square and X
    // are drawn directly, not through QStyle. Keep the underlying marker and
    // its native click, keyboard, undo and serialization behavior intact.
    const auto line = lines->lineAt(0).naturalTextRect();
    const auto pos = origin + line.topLeft().toPoint();
    const QFontMetrics fm(block.charFormat().font(), layout->paintDevice());
    const int gap = fm.horizontalAdvance(QLatin1Char(' '));
    const int bullet = fm.lineSpacing() / 3;
    const int pad = fm.lineSpacing() / 6;
    const int nativeSide = bullet + 2 * pad;
    const bool rtl = block.textDirection() == Qt::RightToLeft;
    const qreal edge = pos.x() + (rtl ? line.width() : 0);
    const qreal centerY = pos.y() + fm.height() / 2;
    const QRectF native(rtl ? edge + gap - 2 * pad : edge - gap - nativeSide,
                        centerY - nativeSide / 2.0, nativeSide, nativeSide);
    const int side = qMax(nativeSide + 1, qRound(fm.height() * 0.78));
    const QRectF box(rtl ? edge + gap : edge - gap - side, qRound(centerY - side / 2.0), side,
                     side);
    QRectF erase = native.adjusted(-1, -1, 1, 1);
    if (rtl) {
      erase.setLeft(qMax(erase.left(), edge));
    }
    if (!box.united(erase).intersects(p_clip)) {
      continue;
    }

    QColor background = base;
    const auto applyBrush = [&](const QBrush &p_brush) {
      if (p_brush.style() == Qt::SolidPattern) {
        background = blendColors(background, p_brush.color(), p_brush.color().alpha());
      }
    };
    applyBrush(doc->rootFrame()->frameFormat().background());
    if (auto *table = QTextCursor(block).currentTable()) {
      applyBrush(table->cellAt(block.position()).format().background());
    }
    applyBrush(format.background());
    // Qt's cursor-line selection starts at the text, not in the list gutter.
    // A selection spanning the paragraph break shades only the marker itself.
    p_painter.fillRect(erase, background);
    if (cursor.selectionStart() < block.position() && cursor.selectionEnd() > block.position()) {
      p_painter.fillRect(box, p_palette.highlight());
    }

    const bool checked = marker == QTextBlockFormat::MarkerType::Checked;
    const qreal stroke = qMax(1.0, side * 0.065);
    const qreal inset = checked ? 0 : stroke / 2;
    p_painter.setPen(checked ? QPen(Qt::NoPen) : QPen(border, stroke));
    p_painter.setBrush(checked ? accent : base);
    p_painter.drawRoundedRect(box.adjusted(inset, inset, -inset, -inset), side * 0.16, side * 0.16);
    if (checked) {
      const QPointF points[] = {box.topLeft() + QPointF(0.21 * side, 0.51 * side),
                                box.topLeft() + QPointF(0.42 * side, 0.72 * side),
                                box.topLeft() + QPointF(0.80 * side, 0.27 * side)};
      p_painter.setPen(
          QPen(tick, qMax(1.0, side * 0.13), Qt::SolidLine, Qt::SquareCap, Qt::MiterJoin));
      p_painter.drawPolyline(points, 3);
    }
  }
  p_painter.restore();
}

enum class CellEdge { Top, Bottom, Left, Right };

bool hasAnyCellBorderWidth(const QTextTableCellFormat &p_fmt) {
  return p_fmt.hasProperty(QTextFormat::TableCellLeftBorder) ||
         p_fmt.hasProperty(QTextFormat::TableCellTopBorder) ||
         p_fmt.hasProperty(QTextFormat::TableCellRightBorder) ||
         p_fmt.hasProperty(QTextFormat::TableCellBottomBorder);
}

bool hasExplicitCellEdgeBorder(const QTextTableCellFormat &p_fmt, CellEdge p_edge) {
  QTextFormat::Property widthProp = QTextFormat::TableCellTopBorder;
  QTextFormat::Property styleProp = QTextFormat::TableCellTopBorderStyle;
  switch (p_edge) {
  case CellEdge::Top:
    widthProp = QTextFormat::TableCellTopBorder;
    styleProp = QTextFormat::TableCellTopBorderStyle;
    break;
  case CellEdge::Bottom:
    widthProp = QTextFormat::TableCellBottomBorder;
    styleProp = QTextFormat::TableCellBottomBorderStyle;
    break;
  case CellEdge::Left:
    widthProp = QTextFormat::TableCellLeftBorder;
    styleProp = QTextFormat::TableCellLeftBorderStyle;
    break;
  case CellEdge::Right:
    widthProp = QTextFormat::TableCellRightBorder;
    styleProp = QTextFormat::TableCellRightBorderStyle;
    break;
  }
  const auto style = p_fmt.hasProperty(styleProp)
                         ? static_cast<QTextFrameFormat::BorderStyle>(p_fmt.intProperty(styleProp))
                         : QTextFrameFormat::BorderStyle_None;
  if (style == QTextFrameFormat::BorderStyle_None) {
    return false;
  }
  if (!p_fmt.hasProperty(widthProp)) {
    return true;
  }
  return p_fmt.doubleProperty(widthProp) > 0.0;
}

CellEdge oppositeCellEdge(CellEdge p_edge) {
  switch (p_edge) {
  case CellEdge::Top:
    return CellEdge::Bottom;
  case CellEdge::Bottom:
    return CellEdge::Top;
  case CellEdge::Left:
    return CellEdge::Right;
  case CellEdge::Right:
    return CellEdge::Left;
  }
  return CellEdge::Top;
}

QTextTableCell adjacentCellForEdge(QTextTable *p_table, const QTextTableCell &p_cell,
                                   CellEdge p_edge) {
  if (!p_table || !p_cell.isValid()) {
    return QTextTableCell();
  }
  const int r = p_cell.row();
  const int c = p_cell.column();
  switch (p_edge) {
  case CellEdge::Top:
    return r > 0 ? p_table->cellAt(r - 1, c) : QTextTableCell();
  case CellEdge::Bottom:
    return (r + p_cell.rowSpan() < p_table->rows()) ? p_table->cellAt(r + p_cell.rowSpan(), c)
                                                    : QTextTableCell();
  case CellEdge::Left:
    return c > 0 ? p_table->cellAt(r, c - 1) : QTextTableCell();
  case CellEdge::Right:
    return (c + p_cell.columnSpan() < p_table->columns())
               ? p_table->cellAt(r, c + p_cell.columnSpan())
               : QTextTableCell();
  }
  return QTextTableCell();
}

// Mirrors Qt 6 QTextDocumentLayoutPrivate::drawTableCell + axisEdgeData for border == 0 tables.
bool cellPaintsAuthoredEdge(QTextTable *p_table, const QTextTableCell &p_cell, CellEdge p_edge,
                            bool p_borderCollapse) {
  if (!p_table || !p_cell.isValid()) {
    return false;
  }
  const QTextTableCellFormat cf = p_cell.format().toTableCellFormat();
  if (!hasAnyCellBorderWidth(cf)) {
    return false;
  }
  if (hasExplicitCellEdgeBorder(cf, p_edge)) {
    return true;
  }
  if (!p_borderCollapse) {
    return false;
  }
  const CellEdge opp = oppositeCellEdge(p_edge);
  const QTextTableCell ac = adjacentCellForEdge(p_table, p_cell, p_edge);
  if (!ac.isValid()) {
    return false;
  }
  if (hasExplicitCellEdgeBorder(ac.format().toTableCellFormat(), opp)) {
    return true;
  }
  const bool sharesStartAxis = (p_edge == CellEdge::Top || p_edge == CellEdge::Bottom)
                                   ? (p_cell.column() == ac.column())
                                   : (p_cell.row() == ac.row());
  if (!sharesStartAxis) {
    const QTextTableCell third = adjacentCellForEdge(p_table, ac, opp);
    if (third.isValid() && hasExplicitCellEdgeBorder(third.format().toTableCellFormat(), p_edge)) {
      return true;
    }
  }
  return false;
}

qreal normalizeDashOffset(qreal p_docCoord, qreal p_period) {
  qreal offset = std::fmod(p_docCoord, p_period);
  if (offset < 0.0) {
    offset += p_period;
  }
  return offset;
}

void paintBorderlessTableGridlines(VTextEdit *p_edit, QPainter &p_painter, const QRect &p_clipRect,
                                   const QPalette &p_palette) {
  if (!p_edit || !p_edit->viewport()) {
    return;
  }
  auto *doc = p_edit->document();
  auto *docLayout = doc ? qobject_cast<QTextDocumentLayout *>(doc->documentLayout()) : nullptr;
  if (!docLayout) {
    return;
  }

  const QRect drawBounds = p_clipRect.intersected(p_edit->viewport()->rect());
  if (drawBounds.isEmpty()) {
    return;
  }

  const auto *hBar = p_edit->horizontalScrollBar();
  const qreal xOffset =
      hBar ? (p_edit->isRightToLeft() ? hBar->maximum() - hBar->value() : hBar->value()) : 0.0;
  const qreal yOffset = p_edit->verticalScrollBar() ? p_edit->verticalScrollBar()->value() : 0.0;
  const QRect clipExpanded = drawBounds.adjusted(-2, -2, 2, 2);
  const qreal clipDocTop = std::floor(drawBounds.top() + yOffset);
  const qreal clipDocBottom = std::floor(drawBounds.bottom() + yOffset) + 1.0;
  const qreal clipDocLeft = std::floor(drawBounds.left() + xOffset);
  const qreal clipDocRight = std::floor(drawBounds.right() + xOffset) + 1.0;

  constexpr qreal c_dashPeriod = 4.0;
  bool painterSaved = false;
  QPen pen;

  auto ensurePainterReady = [&]() {
    if (painterSaved) {
      return;
    }
    painterSaved = true;
    const QColor base = p_palette.color(QPalette::Base);
    const QColor text = p_palette.color(QPalette::Text);
    const QColor gridColor = blendColors(base, text, isDarkPalette(p_palette) ? 55 : 45);
    pen = QPen(gridColor, 1.0, Qt::CustomDashLine);
    pen.setDashPattern({2.0, 2.0});
    p_painter.save();
    p_painter.setRenderHint(QPainter::Antialiasing, false);
    p_painter.setBrush(Qt::NoBrush);
  };

  auto paintTable = [&](QTextTable *p_table, const QRectF &p_tableDocRect) {
    const int rows = p_table->rows();
    const int cols = p_table->columns();
    if (rows <= 0 || cols <= 0) {
      return;
    }

    ensurePainterReady();

    const QTextTableFormat tf = p_table->format();
    const bool borderCollapse = tf.borderCollapse();
    const bool dedupShared = borderCollapse || tf.cellSpacing() <= 0.0;

    const qreal minX = std::floor(p_tableDocRect.left());
    const qreal maxX = qMax(minX, std::floor(p_tableDocRect.right()) - 1.0);
    const qreal minY = std::floor(p_tableDocRect.top());
    const qreal maxY = qMax(minY, std::floor(p_tableDocRect.bottom()) - 1.0);

    auto drawHSeg = [&](qreal p_x1, qreal p_x2, qreal p_y) {
      const qreal y = qBound(minY, std::floor(p_y), maxY);
      if (y < clipDocTop - 1.0 || y > clipDocBottom) {
        return;
      }
      const qreal x1 = qMax(qMax(minX, std::floor(p_x1)), clipDocLeft);
      const qreal x2 = qMin(qMin(maxX, std::floor(p_x2)), clipDocRight);
      if (x2 < x1) {
        return;
      }
      const qreal endX = (x2 == x1) ? (x1 + 1.0) : x2;
      pen.setDashOffset(normalizeDashOffset(x1, c_dashPeriod));
      p_painter.setPen(pen);
      p_painter.drawLine(QPointF(x1 - xOffset, y - yOffset), QPointF(endX - xOffset, y - yOffset));
    };

    auto drawVSeg = [&](qreal p_x, qreal p_y1, qreal p_y2) {
      const qreal x = qBound(minX, std::floor(p_x), maxX);
      if (x < clipDocLeft - 1.0 || x > clipDocRight) {
        return;
      }
      const qreal y1 = qMax(qMax(minY, std::floor(p_y1)), clipDocTop);
      const qreal y2 = qMin(qMin(maxY, std::floor(p_y2)), clipDocBottom);
      if (y2 < y1) {
        return;
      }
      const qreal endY = (y2 == y1) ? (y1 + 1.0) : y2;
      pen.setDashOffset(normalizeDashOffset(y1, c_dashPeriod));
      p_painter.setPen(pen);
      p_painter.drawLine(QPointF(x - xOffset, y1 - yOffset), QPointF(x - xOffset, endY - yOffset));
    };
    auto rowMinBottom = [&](int p_row) -> qreal {
      qreal result = p_tableDocRect.bottom();
      bool found = false;
      for (int c = 0; c < cols;) {
        const QTextTableCell cell = p_table->cellAt(p_row, c);
        if (!cell.isValid()) {
          ++c;
          continue;
        }
        const QRectF r = docLayout->tableCellBoundingRect(p_table, cell);
        if (r.isValid()) {
          result = found ? qMin(result, r.bottom()) : r.bottom();
          found = true;
        }
        c = qMax(c + 1, cell.column() + cell.columnSpan());
      }
      return result;
    };

    auto rowMaxTop = [&](int p_row) -> qreal {
      qreal result = p_tableDocRect.top();
      bool found = false;
      for (int c = 0; c < cols;) {
        const QTextTableCell cell = p_table->cellAt(p_row, c);
        if (!cell.isValid()) {
          ++c;
          continue;
        }
        const QRectF r = docLayout->tableCellBoundingRect(p_table, cell);
        if (r.isValid()) {
          result = found ? qMax(result, r.top()) : r.top();
          found = true;
        }
        c = qMax(c + 1, cell.column() + cell.columnSpan());
      }
      return result;
    };

    // Binary search for the visible row range [firstRow, lastRow).
    int firstRow = 0;
    int hi = rows;
    while (firstRow < hi) {
      const int mid = firstRow + (hi - firstRow) / 2;
      if (rowMinBottom(mid) < clipDocTop - 2.0) {
        firstRow = mid + 1;
      } else {
        hi = mid;
      }
    }

    int lastRow = firstRow;
    hi = rows;
    while (lastRow < hi) {
      const int mid = lastRow + (hi - lastRow) / 2;
      if (rowMaxTop(mid) <= clipDocBottom + 2.0) {
        lastRow = mid + 1;
      } else {
        hi = mid;
      }
    }

    for (int r = firstRow; r < lastRow; ++r) {
      for (int c = 0; c < cols;) {
        const QTextTableCell cell = p_table->cellAt(r, c);
        if (!cell.isValid()) {
          ++c;
          continue;
        }
        const int cr = cell.row();
        const int cc = cell.column();
        const int rs = cell.rowSpan();
        const int cs = cell.columnSpan();
        const int nextC = qMax(c + 1, cc + cs);

        // Visit each merged cell once: at its origin row (or at firstRow if it spans from above).
        if (cc != c || (cr < r && r > firstRow)) {
          c = nextC;
          continue;
        }

        const QRectF cellRect = docLayout->tableCellBoundingRect(p_table, cell);
        if (!cellRect.isValid() ||
            !cellRect.translated(-xOffset, -yOffset).intersects(clipExpanded)) {
          c = nextC;
          continue;
        }

        // Top edge: draw for outer top row (or always when cells are separated by spacing).
        if ((!dedupShared || cr == 0) &&
            !cellPaintsAuthoredEdge(p_table, cell, CellEdge::Top, borderCollapse)) {
          drawHSeg(cellRect.left(), cellRect.right(), cellRect.top());
        }

        // Left edge: draw for outer left column (or always when cells are separated by spacing).
        if ((!dedupShared || cc == 0) &&
            !cellPaintsAuthoredEdge(p_table, cell, CellEdge::Left, borderCollapse)) {
          drawVSeg(cellRect.left(), cellRect.top(), cellRect.bottom());
        }

        // Bottom edge: check both sides of each shared segment using Qt's exact border rules.
        if (!cellPaintsAuthoredEdge(p_table, cell, CellEdge::Bottom, borderCollapse)) {
          if (!dedupShared || cr + rs >= rows) {
            drawHSeg(cellRect.left(), cellRect.right(), cellRect.bottom());
          } else {
            for (int bc = cc; bc < cc + cs;) {
              const QTextTableCell below = p_table->cellAt(cr + rs, bc);
              const int nextBc =
                  below.isValid() ? qMax(bc + 1, below.column() + below.columnSpan()) : bc + 1;
              if (below.isValid() &&
                  !cellPaintsAuthoredEdge(p_table, below, CellEdge::Top, borderCollapse)) {
                const QRectF br = docLayout->tableCellBoundingRect(p_table, below);
                if (br.isValid()) {
                  drawHSeg(qMax(cellRect.left(), br.left()), qMin(cellRect.right(), br.right()),
                           cellRect.bottom());
                }
              }
              bc = nextBc;
            }
          }
        }

        // Right edge: check both sides of each shared segment (visible rows only).
        if (!cellPaintsAuthoredEdge(p_table, cell, CellEdge::Right, borderCollapse)) {
          if (!dedupShared || cc + cs >= cols) {
            drawVSeg(cellRect.right(), cellRect.top(), cellRect.bottom());
          } else {
            const int rrStart = qMax(cr, firstRow);
            const int rrEnd = qMin(cr + rs, lastRow);
            for (int rr = rrStart; rr < rrEnd;) {
              const QTextTableCell right = p_table->cellAt(rr, cc + cs);
              const int nextRr =
                  right.isValid() ? qMax(rr + 1, right.row() + right.rowSpan()) : rr + 1;
              if (right.isValid() &&
                  !cellPaintsAuthoredEdge(p_table, right, CellEdge::Left, borderCollapse)) {
                const QRectF rRect = docLayout->tableCellBoundingRect(p_table, right);
                if (rRect.isValid()) {
                  drawVSeg(cellRect.right(), qMax(cellRect.top(), rRect.top()),
                           qMin(cellRect.bottom(), rRect.bottom()));
                }
              }
              rr = nextRr;
            }
          }
        }

        c = nextC;
      }
    }
  };

  // Pre-filter frames by visible document positions before querying bounding rects, so offscreen
  // frames never trigger QTextDocumentLayout::ensureLayoutFinished() during viewport repaints.
  const QTextBlock firstVisBlock = markerBoundary(p_edit, drawBounds, true);
  const QTextBlock lastVisBlock = markerBoundary(p_edit, drawBounds, false);
  const int visStart = firstVisBlock.isValid() ? firstVisBlock.position() : 0;
  const int visEnd = lastVisBlock.isValid() ? (lastVisBlock.position() + lastVisBlock.length())
                                            : doc->characterCount();

  std::function<void(QTextFrame *, bool)> visitFrame = [&](QTextFrame *p_frame, bool p_isRoot) {
    if (!p_frame) {
      return;
    }
    const auto children = p_frame->childFrames();
    for (QTextFrame *child : children) {
      if (p_isRoot && child->frameFormat().position() == QTextFrameFormat::InFlow &&
          (child->lastPosition() < visStart || child->firstPosition() >= visEnd)) {
        continue;
      }
      auto *table = qobject_cast<QTextTable *>(child);
      const bool wantsPaint = table && table->format().border() <= 0.0;
      const bool hasNested = !child->childFrames().isEmpty();
      if (!wantsPaint && !hasNested) {
        continue;
      }
      const QRectF frameDocRect =
          table ? docLayout->tableBoundingRect(table) : docLayout->frameBoundingRect(child);
      if (!frameDocRect.isValid() ||
          !frameDocRect.translated(-xOffset, -yOffset).intersects(clipExpanded)) {
        continue;
      }
      if (wantsPaint) {
        paintTable(table, frameDocRect);
      }
      if (hasNested) {
        visitFrame(child, false);
      }
    }
  };

  visitFrame(doc->rootFrame(), true);
  if (painterSaved) {
    p_painter.restore();
  }
}
} // namespace

void VRichTextEditor::setupUI() {
  auto mainLayout = new QHBoxLayout(this);
  mainLayout->setContentsMargins(0, 0, 0, 0);
  mainLayout->setSpacing(0);

  m_textEdit = new VTextEdit(this);
  m_document = new RichTextDocument(m_textEdit);
  m_textEdit->setDocument(m_document);
  // Keep rich text enabled: this is exactly what distinguishes this widget.
  m_textEdit->setFrameStyle(QFrame::NoFrame);
  m_textEdit->setExpandTab(false);
  m_textEdit->setAutoBracketsEnabled(false);
  m_textEdit->viewport()->setMouseTracking(true);
  m_textEdit->installEventFilter(this);
  m_textEdit->viewport()->installEventFilter(this);
  m_textEdit->setAfterPaintCallback([this](QPainter &p_painter, const QRect &p_clipRect) {
    paintCodeBlockPadding(p_painter, p_clipRect);
    paintBlockquoteBorders(p_painter, p_clipRect);
    paintBorderlessTableGridlines(m_textEdit, p_painter, p_clipRect, m_themePalette);
    paintTaskMarkers(m_textEdit, p_painter, p_clipRect, m_themePalette);
    paintImageResizeOverlay(p_painter, p_clipRect);
  });

  mainLayout->addWidget(m_textEdit);

  setFocusProxy(m_textEdit);

  auto *sb = m_textEdit->verticalScrollBar();
  if (sb) {
    m_topLineChangedTimer = new QTimer(this);
    m_topLineChangedTimer->setSingleShot(true);
    m_topLineChangedTimer->setInterval(300);
    connect(m_topLineChangedTimer, &QTimer::timeout, this, &VRichTextEditor::topLineChanged);
    connect(sb, &QScrollBar::valueChanged, m_topLineChangedTimer, QOverload<>::of(&QTimer::start));
  }
}

void VRichTextEditor::setupExtraSelection() {
  m_extraSelectionInterface.reset(new TextEditExtraSelection(m_textEdit));
  m_extraSelectionMgr = new ExtraSelectionMgr(m_extraSelectionInterface.data(), this);
  connect(m_textEdit, &QTextEdit::cursorPositionChanged, m_extraSelectionMgr,
          &ExtraSelectionMgr::handleCursorPositionChange);
  connect(m_textEdit, &VTextEdit::contentsChanged, m_extraSelectionMgr,
          &ExtraSelectionMgr::handleContentsChange);
  connect(m_textEdit, &VTextEdit::selectionChanged, m_extraSelectionMgr,
          &ExtraSelectionMgr::handleSelectionChange);

  m_extraSelectionMgr->setExtraSelectionEnabled(ExtraSelectionMgr::TrailingSpace, false);
  m_extraSelectionMgr->setExtraSelectionEnabled(ExtraSelectionMgr::Tab, false);

  m_codeBlockBgExtraSelection = m_extraSelectionMgr->registerExtraSelection();
  m_extraSelectionMgr->setExtraSelectionEnabled(m_codeBlockBgExtraSelection, true);

  m_incrementalSearchExtraSelection = m_extraSelectionMgr->registerExtraSelection();
  m_extraSelectionMgr->setExtraSelectionEnabled(m_incrementalSearchExtraSelection, true);

  m_searchExtraSelection = m_extraSelectionMgr->registerExtraSelection();
  m_extraSelectionMgr->setExtraSelectionEnabled(m_searchExtraSelection, true);

  m_searchUnderCursorExtraSelection = m_extraSelectionMgr->registerExtraSelection();
  m_extraSelectionMgr->setExtraSelectionEnabled(m_searchUnderCursorExtraSelection, true);

  m_findReplaceHelper.reset(
      new FindReplaceHelper(m_textEdit, m_extraSelectionMgr, m_incrementalSearchExtraSelection,
                            m_searchExtraSelection, m_searchUnderCursorExtraSelection));
  m_findReplaceHelper->setRevealBlockCallback(
      [this](const QTextBlock &p_block) { expandCodeGroupContaining(p_block); });
}

void VRichTextEditor::setupHighlighter() {
  m_highlighter = new RichTextHighlighter(m_textEdit->document(), m_config->m_syntaxTheme, false);
}

void VRichTextEditor::updateFromConfig() {
  Q_ASSERT(m_config);
  auto &theme = m_config->m_theme;
  if (!theme) {
    theme = TextEditorConfig::defaultTheme();
  }

  static const int baseFontPointSize = qMax(1, m_textEdit->font().pointSize());

  {
    const auto &fmt = theme->editorStyle(Theme::Text);
    m_themeFont = m_textEdit->font();
    m_themePalette = m_textEdit->palette();

    if (!fmt.m_fontFamily.isEmpty()) {
      m_themeFont.setFamily(fmt.m_fontFamily);
    }
    if (fmt.m_fontPointSize > 0) {
      m_themeFont.setPointSize(fmt.m_fontPointSize);
    } else {
      m_themeFont.setPointSize(baseFontPointSize);
    }

    const auto textColor = fmt.textColor();
    if (textColor.isValid()) {
      m_themePalette.setColor(QPalette::Text, textColor);
    }
    const auto bgColor = fmt.backgroundColor();
    if (bgColor.isValid()) {
      m_themePalette.setColor(QPalette::Base, bgColor);
    }
    const auto selColor = fmt.selectedTextColor();
    if (selColor.isValid()) {
      m_themePalette.setColor(QPalette::HighlightedText, selColor);
    }
    const auto selBgColor = fmt.selectedBackgroundColor();
    if (selBgColor.isValid()) {
      m_themePalette.setColor(QPalette::Highlight, selBgColor);
    }

    m_editorFontPointSize = qMax(2, m_themeFont.pointSize() + m_zoomDelta);
    applyThemeAndFont();
  }

  updateExtraSelectionMgrFromConfig();

  setInputMode(m_config->m_inputMode);
  if (m_config->m_inputMode == InputMode::ViMode && m_config->m_viConfig) {
    auto kateViConfig = m_config->m_viConfig->toKateViConfig();
    kateViConfig->setTabWidth(qMax(1, m_config->m_tabStopWidth));
    auto viFactory = InputModeMgr::getInst().getFactory(InputMode::ViMode);
    static_cast<ViInputModeFactory *>(viFactory.data())->updateViConfig(kateViConfig);
  }

  m_textEdit->setCenterCursor(m_config->m_centerCursor);

  QTextOption::WrapMode wrapMode = QTextOption::WordWrap;
  switch (m_config->m_wrapMode) {
  case WrapMode::NoWrap:
    wrapMode = QTextOption::NoWrap;
    break;
  case WrapMode::WordWrap:
    wrapMode = QTextOption::WordWrap;
    break;
  case WrapMode::WrapAnywhere:
    wrapMode = QTextOption::WrapAnywhere;
    break;
  case WrapMode::WordWrapOrAnywhere:
    wrapMode = QTextOption::WrapAtWordBoundaryOrAnywhere;
    break;
  }
  m_textEdit->setWordWrapMode(wrapMode);

  if (m_config->m_tabStopWidth < 1) {
    m_config->m_tabStopWidth = 4;
  }
  updateSpaceWidth();
  m_textEdit->setTabStopWidthInSpaces(m_config->m_tabStopWidth);

  m_textEdit->setMaxContentWidth(m_config->m_maxContentWidth);
  if (m_imageHandler) {
    m_imageHandler->setClamping(m_config->m_constrainImageWidthToViewport,
                                m_config->m_maxImageWidth);
    relayoutImages();
  }

  // Load-only block-format contract: only apply on setConfig() when the document
  // has no undo or redo history so live config changes never corrupt undo/redo.
  if (!document()->isUndoAvailable() && !document()->isRedoAvailable()) {
    const bool prevNormalizing = m_normalizingCodeBlockMargins;
    m_normalizingCodeBlockMargins = true;
    applyLineSpacingOnLoad();
    applyCodeBlockLineWrapOnLoad();
    m_normalizingCodeBlockMargins = prevNormalizing;
  }
  if (m_highlighter) {
    m_highlighter->setSyntaxTheme(m_config->m_syntaxTheme, isDarkPalette(m_themePalette));
    m_highlighter->setRichTextTheme(m_config->m_theme.data(), m_themePalette.color(QPalette::Base),
                                    m_themePalette.color(QPalette::Text));
  }
  updateCodeBlockBackgroundSelections();
}

void VRichTextEditor::updateCodeBlockBackgroundSelections() {
  if (!m_extraSelectionMgr || m_codeBlockBgExtraSelection < 0 || !m_config || !m_config->m_theme) {
    return;
  }
  auto *doc = document();
  if (!doc) {
    return;
  }
  const auto &cbStyle = m_config->m_theme->richTextStyle(Theme::CodeBlock);
  QColor bg = cbStyle.backgroundColor();
  if (!bg.isValid()) {
    const QColor base = m_themePalette.color(QPalette::Base);
    bg = (base.value() > 128) ? QColor(0xF2, 0xF3, 0xF5) : QColor(0x2B, 0x2F, 0x36);
  }
  if (!m_baseCodeBlockBg.isValid()) {
    m_baseCodeBlockBg = bg;
  }
  m_extraSelectionMgr->setExtraSelectionFormat(m_codeBlockBgExtraSelection, QColor(), bg, true);

  QList<QTextCursor> cursors;
  if (bg != m_baseCodeBlockBg) {
    for (QTextBlock b = doc->firstBlock(); b.isValid(); b = b.next()) {
      if (!b.blockFormat().boolProperty(c_richTextCodeBlockProperty)) {
        continue;
      }
      const auto &bf = b.blockFormat();
      const bool hasBg =
          bf.hasProperty(QTextFormat::BackgroundBrush) && bf.background().style() != Qt::NoBrush;
      // Preserve explicitly authored code-block backgrounds that differ from the loaded theme.
      if (hasBg && bf.background().color() != m_baseCodeBlockBg) {
        continue;
      }
      // Cover every visual line in the block (including soft line breaks <br>).
      QTextCursor cur(b);
      const int blockEnd = b.position() + b.length();
      int lastPos = -1;
      while (cur.position() < blockEnd && lastPos != cur.position()) {
        cursors.append(cur);
        lastPos = cur.position();
        if (!cur.movePosition(QTextCursor::Down)) {
          break;
        }
      }
    }
  }
  m_extraSelectionMgr->setSelections(m_codeBlockBgExtraSelection, cursors);
  m_extraSelectionMgr->applyExtraSelections();
}

void VRichTextEditor::updateExtraSelectionMgrFromConfig() {
  auto &theme = m_config->m_theme;
  {
    const auto &fmt = theme->editorStyle(Theme::CursorLine);
    m_extraSelectionMgr->setExtraSelectionFormat(ExtraSelectionMgr::CursorLine, fmt.textColor(),
                                                 fmt.backgroundColor(), true);
    m_extraSelectionMgr->setExtraSelectionEnabled(ExtraSelectionMgr::CursorLine,
                                                  m_config->m_highlightCursorLine);
  }
  {
    const auto &fmt = theme->editorStyle(Theme::SelectedText);
    m_extraSelectionMgr->setExtraSelectionFormat(ExtraSelectionMgr::SelectedText, fmt.textColor(),
                                                 fmt.backgroundColor(), false);
  }
  {
    const auto &fmt = theme->editorStyle(Theme::IncrementalSearch);
    m_extraSelectionMgr->setExtraSelectionFormat(m_incrementalSearchExtraSelection, fmt.textColor(),
                                                 fmt.backgroundColor(), false);
  }
  {
    const auto &fmt = theme->editorStyle(Theme::Search);
    m_extraSelectionMgr->setExtraSelectionFormat(m_searchExtraSelection, fmt.textColor(),
                                                 fmt.backgroundColor(), false);
  }
  {
    const auto &fmt = theme->editorStyle(Theme::SearchUnderCursor);
    m_extraSelectionMgr->setExtraSelectionFormat(m_searchUnderCursorExtraSelection, fmt.textColor(),
                                                 fmt.backgroundColor(), false);
  }
}

void VRichTextEditor::applyThemeAndFont() {
  // Install the new theme on the floating widget manager BEFORE any font/layout
  // changes that can synchronously emit documentSizeChanged().
  if (m_floatingWidgetMgr) {
    m_floatingWidgetMgr->setTheme(m_config->m_theme.data());
  }

  // Apply base font via QTextDocument::setDefaultFont() (not QSS font-size) so
  // rich-text relative heading sizes (FontSizeAdjustment) and zoom() work cleanly
  // while explicitly authored inline sizes stay pinned.
  QFont effectiveFont = m_themeFont;
  effectiveFont.setPointSize(m_editorFontPointSize);
  m_textEdit->setFont(effectiveFont);
  m_textEdit->document()->setDefaultFont(effectiveFont);
  // Colors via stylesheet on margin/viewport without overriding font-size.
  const auto &marginFmt = m_config->m_theme->editorStyle(Theme::ContentMargin);
  QColor marginBg = marginFmt.backgroundColor();
  if (!marginBg.isValid()) {
    const auto baseBg = m_themePalette.color(QPalette::Base);
    const auto target = (baseBg.value() > 128) ? Qt::black : Qt::white;
    marginBg = blendColors(baseBg, target, 10);
  }

  m_textEdit->setPalette(m_themePalette);
  setStyleSheet(QStringLiteral("vte--VTextEdit {"
                               "color: %1;"
                               "background-color: %2;"
                               "selection-color: %3;"
                               "selection-background-color: %4; }")
                    .arg(m_themePalette.color(QPalette::Text).name(), marginBg.name(),
                         m_themePalette.color(QPalette::HighlightedText).name(),
                         m_themePalette.color(QPalette::Highlight).name()));

  QColor placeholderColor = m_themePalette.color(QPalette::Text);
  placeholderColor.setAlpha(128);
  m_textEdit->viewport()->setStyleSheet(QStringLiteral(".QWidget {"
                                                       "background-color: %1;"
                                                       "placeholder-text-color: %2; }")
                                            .arg(m_themePalette.color(QPalette::Base).name(),
                                                 placeholderColor.name(QColor::HexArgb)));
  refreshCodeBlockToolbarIcons();
  if (m_floatingWidgetMgr) {
    m_floatingWidgetMgr->updatePositions();
  }
  updateCodeBlockLanguageSelector();
  m_textEdit->viewport()->update();
}

void VRichTextEditor::applyLineSpacingOnLoad() {
  const qreal lineSpacing = qMax(m_config->m_lineSpacing, 1.0);
  QTextBlockFormat format;
  if (lineSpacing == 1.0) {
    format.setLineHeight(0, QTextBlockFormat::SingleHeight);
  } else {
    format.setLineHeight(lineSpacing * 100.0, QTextBlockFormat::ProportionalHeight);
  }

  auto *doc = document();
  bool needsApply = false;
  for (QTextBlock b = doc->begin(); b.isValid(); b = b.next()) {
    const auto cur = b.blockFormat();
    if (cur.lineHeight() != format.lineHeight() ||
        cur.lineHeightType() != format.lineHeightType()) {
      needsApply = true;
      break;
    }
  }
  if (!needsApply) {
    return;
  }

  const bool modified = doc->isModified();
  const bool wasUndoEnabled = doc->isUndoRedoEnabled();
  doc->setUndoRedoEnabled(false);

  QTextCursor cursor(doc);
  cursor.select(QTextCursor::Document);
  cursor.mergeBlockFormat(format);

  doc->setUndoRedoEnabled(wasUndoEnabled);
  doc->clearUndoRedoStacks();
  doc->setModified(modified);
}

void VRichTextEditor::applyCodeBlockLineWrapOnLoad() {
  const bool nonBreakable = !m_config->m_codeBlockLineWrapEnabled;
  auto *doc = document();
  bool needsApply = false;
  for (QTextBlock b = doc->begin(); b.isValid(); b = b.next()) {
    const auto cur = b.blockFormat();
    if (cur.boolProperty(c_richTextCodeBlockProperty) && cur.nonBreakableLines() != nonBreakable) {
      needsApply = true;
      break;
    }
  }
  if (!needsApply) {
    return;
  }

  const bool modified = doc->isModified();
  const bool wasUndoEnabled = doc->isUndoRedoEnabled();
  doc->setUndoRedoEnabled(false);

  QTextBlockFormat format;
  format.setNonBreakableLines(nonBreakable);
  QTextCursor cursor(doc);
  for (QTextBlock b = doc->begin(); b.isValid(); b = b.next()) {
    const auto cur = b.blockFormat();
    if (cur.boolProperty(c_richTextCodeBlockProperty) && cur.nonBreakableLines() != nonBreakable) {
      cursor.setPosition(b.position());
      cursor.mergeBlockFormat(format);
    }
  }

  doc->setUndoRedoEnabled(wasUndoEnabled);
  doc->clearUndoRedoStacks();
  doc->setModified(modified);
}

void VRichTextEditor::normalizeSelectionMimeData(QMimeData *p_mimeData) const {
  if (!p_mimeData || !m_textEdit) {
    return;
  }
  auto *doc = m_textEdit->document();
  if (!doc) {
    return;
  }
  // Match VTextEdit::createMimeDataFromSelection() exactly:
  // prioritize an active overridden selection (e.g. Vi inclusive visual selection),
  // otherwise use the live QTextCursor (preserving table cell selections).
  QTextCursor selCursor;
  const auto &overridden = m_textEdit->getSelections().getOverriddenSelection();
  if (overridden.isValid()) {
    selCursor = QTextCursor(doc);
    selCursor.setPosition(overridden.start());
    selCursor.setPosition(overridden.end(), QTextCursor::KeepAnchor);
  } else {
    selCursor = m_textEdit->textCursor();
    if (!selCursor.hasSelection()) {
      return;
    }
  }
  const int lo = selCursor.selectionStart();
  const int hi = selCursor.selectionEnd();
  if (lo >= hi) {
    return;
  }
  bool needsCanonicalHtml = false;
  const QTextBlock endBlock = doc->findBlock(hi - 1);
  for (QTextBlock b = doc->findBlock(lo); b.isValid(); b = b.next()) {
    const auto bfmt = b.blockFormat();
    if (bfmt.boolProperty(c_richTextCodeBlockProperty)) {
      needsCanonicalHtml = true;
      break;
    }
    for (auto it = b.begin(); !it.atEnd(); ++it) {
      const QTextFragment frag = it.fragment();
      if (!frag.isValid()) {
        continue;
      }
      const int fStart = frag.position();
      const int fEnd = fStart + frag.length();
      if (fEnd <= lo || fStart >= hi) {
        continue;
      }
      const QTextCharFormat cfmt = frag.charFormat();
      if (cfmt.isAnchor() && !cfmt.anchorHref().isEmpty() &&
          cfmt.boolProperty(c_richTextThemeOwnedFgProperty)) {
        needsCanonicalHtml = true;
        break;
      }
    }
    if (needsCanonicalHtml || b == endBlock) {
      break;
    }
  }
  if (!needsCanonicalHtml) {
    return;
  }
  const QString canonicalHtml = RichTextHtmlCodec::selectionToHtml(selCursor);
  if (!canonicalHtml.isEmpty()) {
    // Replace HTML while preserving plain-text and other MIME formats.
    const QString plainText = p_mimeData->text();
    p_mimeData->setHtml(canonicalHtml);
    if (!plainText.isEmpty()) {
      p_mimeData->setText(plainText);
    }
  }
}

bool VRichTextEditor::handleCodeBlockMimeInsertion(const QMimeData *p_source) {
  if (!p_source || !m_textEdit || m_textEdit->isReadOnly()) {
    return false;
  }
  auto *doc = m_textEdit->document();
  if (!doc) {
    return false;
  }

  QTextCursor cursor = m_textEdit->textCursor();
  if (cursor.hasComplexSelection()) {
    return false;
  }

  const QTextBlock startBlock = doc->findBlock(cursor.selectionStart());
  if (!startBlock.isValid() ||
      !startBlock.blockFormat().boolProperty(c_richTextCodeBlockProperty)) {
    return false;
  }

  if (cursor.hasSelection()) {
    const int selEnd = cursor.selectionEnd();
    const QTextBlock endBlock = doc->findBlock(selEnd);
    if (!endBlock.isValid()) {
      return false;
    }
    for (QTextBlock b = startBlock; b != endBlock; b = b.next()) {
      const QTextBlock next = b.next();
      if (!next.isValid() || !BlockFloatingWidgetMgr::isSameCodeGroup(b, next)) {
        return false;
      }
    }
  }

  QString text;
  bool hasTextPayload = false;
  if (p_source->hasText()) {
    text = p_source->text();
    hasTextPayload = !text.isEmpty();
  }
  if (p_source->hasHtml()) {
    const QString html = p_source->html();
    if (!html.isEmpty()) {
      // Leave object-bearing rich payloads (e.g. embedded images) to native handling
      // so object formats/sources are never stripped into bare U+FFFC placeholders.
      if (hasTextPayload && text.contains(QChar::ObjectReplacementCharacter)) {
        return false;
      }
      if (!hasTextPayload || html.contains(QLatin1String("<img"), Qt::CaseInsensitive)) {
        auto tmpDoc = RichTextHtmlCodec::documentFromHtml(html);
        if (tmpDoc) {
          const QString htmlPlain = tmpDoc->toPlainText();
          if (htmlPlain.contains(QChar::ObjectReplacementCharacter)) {
            return false;
          }
          if (!hasTextPayload && !htmlPlain.isEmpty()) {
            text = htmlPlain;
            hasTextPayload = true;
          }
        }
      }
    }
  }
  if (!hasTextPayload) {
    return false;
  }

  // Normalize line separators to LF and insert each line with insertBlock() so
  // Qt creates one QTextBlock per code line with the target code-block format.
  text.replace(QLatin1String("\r\n"), QLatin1String("\n"));
  text.replace(QLatin1Char('\r'), QLatin1Char('\n'));
  text.replace(QChar(QChar::LineSeparator), QLatin1Char('\n'));
  text.replace(QChar(QChar::ParagraphSeparator), QLatin1Char('\n'));

  if (m_hasCollapsedCodeBlocks) {
    expandCodeGroupContaining(startBlock);
  }

  const QTextBlockFormat codeBlockFmt = startBlock.blockFormat();
  const QTextCharFormat codeCharFmt = startBlock.charFormat();
  const QStringList lines = text.split(QLatin1Char('\n'));
  cursor.beginEditBlock();
  if (cursor.hasSelection()) {
    cursor.removeSelectedText();
  }
  for (int i = 0; i < lines.size(); ++i) {
    if (i > 0) {
      cursor.insertBlock(codeBlockFmt, codeCharFmt);
    }
    if (!lines[i].isEmpty()) {
      cursor.insertText(lines[i], codeCharFmt);
    }
  }
  cursor.endEditBlock();
  m_textEdit->setTextCursor(cursor);
  m_textEdit->ensureCursorVisible();
  return true;
}

bool VRichTextEditor::handleCodeBlockHtmlMimeInsertion(const QString &p_normalizedHtml) {
  if (p_normalizedHtml.isEmpty() || !m_textEdit || m_textEdit->isReadOnly()) {
    return false;
  }
  auto *doc = m_textEdit->document();
  if (!doc) {
    return false;
  }

  QTextCursor cursor = m_textEdit->textCursor();
  if (cursor.hasComplexSelection()) {
    return false;
  }

  const QTextBlock selStartBlock = doc->findBlock(cursor.selectionStart());
  const QTextBlock selEndBlock = doc->findBlock(cursor.selectionEnd());
  if (!selStartBlock.isValid() || !selEndBlock.isValid()) {
    return false;
  }
  // Only handle prose targets; code-block targets are owned by handleCodeBlockMimeInsertion()
  // (and its intentional fallbacks such as embedded images).
  if (selStartBlock.blockFormat().boolProperty(c_richTextCodeBlockProperty)) {
    return false;
  }

  static const QRegularExpression preTagRe(QStringLiteral("<pre(?=\\s|>|/)"),
                                           QRegularExpression::CaseInsensitiveOption);
  if (!preTagRe.match(p_normalizedHtml).hasMatch()) {
    return false;
  }

  const Theme *theme = m_config ? m_config->m_theme.data() : nullptr;
  auto tmpDoc =
      RichTextHtmlCodec::documentFromHtmlForEditor(p_normalizedHtml, doc->defaultFont(), theme);
  if (!tmpDoc || tmpDoc->isEmpty()) {
    return false;
  }

  bool hasCodeBlock = false;
  const bool lineWrap = m_config && m_config->m_codeBlockLineWrapEnabled;
  QTextCursor tmpCur(tmpDoc.data());
  for (QTextBlock b = tmpDoc->firstBlock(); b.isValid(); b = b.next()) {
    QTextBlockFormat bfmt = b.blockFormat();
    if (bfmt.boolProperty(c_richTextCodeBlockProperty)) {
      hasCodeBlock = true;
      if (lineWrap && bfmt.nonBreakableLines()) {
        bfmt.setNonBreakableLines(false);
        tmpCur.setPosition(b.position());
        tmpCur.setBlockFormat(bfmt);
      }
    }
  }
  if (!hasCodeBlock) {
    return false;
  }

  const QTextBlock firstSrcBlock = tmpDoc->firstBlock();
  const QTextBlock lastSrcBlock = tmpDoc->lastBlock();
  const bool firstIsCode = firstSrcBlock.isValid() &&
                           firstSrcBlock.blockFormat().boolProperty(c_richTextCodeBlockProperty);
  const bool lastIsCode = lastSrcBlock.isValid() &&
                          lastSrcBlock.blockFormat().boolProperty(c_richTextCodeBlockProperty);
  const bool noChildFrames = tmpDoc->rootFrame()->childFrames().isEmpty();

  const bool hasLeadingText = (cursor.selectionStart() > selStartBlock.position());
  const bool hasTrailingText =
      (cursor.selectionEnd() < selEndBlock.position() + selEndBlock.text().size());
  const bool targetBlockWillBeEmpty = !hasLeadingText && !hasTrailingText;

  // Capture trailing paragraph formatting before any selection removal or block split.
  const QTextBlockFormat origTrailingBfmt = selEndBlock.blockFormat();
  const QTextCharFormat origTrailingCfmt = selEndBlock.charFormat();

  // Single-line, object-free code selection pasted inline into a non-empty prose paragraph:
  // insert as plain text inheriting the target paragraph's format.
  if (firstIsCode && noChildFrames && tmpDoc->blockCount() == 1 && !targetBlockWillBeEmpty) {
    const QString firstText = firstSrcBlock.text();
    const bool isSingleLine = !firstText.contains(QChar::LineSeparator) &&
                              !firstText.contains(QLatin1Char('\n')) &&
                              !firstText.contains(QLatin1Char('\r'));
    const bool hasObject = firstText.contains(QChar::ObjectReplacementCharacter);
    if (isSingleLine && !hasObject) {
      cursor.beginEditBlock();
      if (cursor.hasSelection()) {
        cursor.removeSelectedText();
      }
      if (!firstText.isEmpty()) {
        cursor.insertText(firstText);
      }
      cursor.endEditBlock();
      m_textEdit->setTextCursor(cursor);
      m_textEdit->ensureCursorVisible();
      return true;
    }
  }

  const QTextDocumentFragment frag(tmpDoc.data());
  if (frag.isEmpty()) {
    return false;
  }
  cursor.beginEditBlock();
  if (cursor.hasSelection()) {
    cursor.removeSelectedText();
  }

  // Isolate leading boundary when fragment begins with a code block after existing prose.
  if (firstIsCode && hasLeadingText) {
    if (hasTrailingText) {
      cursor.insertBlock(origTrailingBfmt, origTrailingCfmt);
    } else {
      cursor.insertBlock(QTextBlockFormat(), QTextCharFormat());
    }
  }

  // Isolate trailing boundary when fragment ends with a code block before existing prose.
  if (lastIsCode && hasTrailingText) {
    cursor.insertBlock(origTrailingBfmt, origTrailingCfmt);
    cursor.movePosition(QTextCursor::PreviousBlock);
    cursor.movePosition(QTextCursor::EndOfBlock);
  }

  // When fragment starts with a code block, apply its block/char format onto the target
  // block (Qt's insertFragment() merges block 0 into the current block without replacing
  // its QTextBlockFormat) and detach from any enclosing QTextList.
  if (firstIsCode) {
    if (auto *list = cursor.currentList()) {
      list->remove(cursor.block());
    }
    QTextBlockFormat firstBfmt = firstSrcBlock.blockFormat();
    firstBfmt.clearProperty(QTextFormat::ObjectIndex);
    cursor.setBlockFormat(firstBfmt);
    cursor.setBlockCharFormat(firstSrcBlock.charFormat());
  }

  cursor.insertFragment(frag);
  if (!lastIsCode && hasTrailingText &&
      !origTrailingBfmt.boolProperty(c_richTextCodeBlockProperty)) {
    QTextBlockFormat mergedBfmt = origTrailingBfmt;
    if (!cursor.currentList()) {
      mergedBfmt.clearProperty(QTextFormat::ObjectIndex);
    }
    cursor.setBlockFormat(mergedBfmt);
    cursor.setBlockCharFormat(origTrailingCfmt);
  }
  cursor.endEditBlock();
  m_textEdit->setTextCursor(cursor);
  m_textEdit->ensureCursorVisible();
  return true;
}

void VRichTextEditor::updateSpaceWidth() {
  QFont font(m_themeFont);
  font.setPointSize(m_editorFontPointSize);
  m_textEdit->setSpaceWidth(QFontMetricsF(font).horizontalAdvance(QLatin1Char(' ')));
}

VTextEdit *VRichTextEditor::getTextEdit() const { return m_textEdit; }

QTextDocument *VRichTextEditor::document() const { return m_textEdit->document(); }

QSharedPointer<Theme> VRichTextEditor::theme() const { return m_config->m_theme; }

const RichTextEditorConfig &VRichTextEditor::getConfig() const { return *m_config; }

void VRichTextEditor::setConfig(const QSharedPointer<RichTextEditorConfig> &p_config) {
  if (!p_config) {
    return;
  }
  // Keep the previous config/theme alive across updateFromConfig() so any
  // synchronous layout callback during reconfiguration cannot see a freed theme.
  const auto previousConfig = m_config;
  m_config = p_config;
  updateFromConfig();
}

void VRichTextEditor::setInputMode(InputMode p_mode) {
  {
    auto currentMode = m_textEdit->getInputMode();
    if (currentMode && currentMode->mode() == p_mode) {
      return;
    }
  }

  detachInputModeStatusWidget();

  QScopedPointer<TextEditInputMode> newInterface(new RichTextInputMode(
      m_textEdit, [this]() { return m_hasCollapsedCodeBlocks; },
      [this](const QTextBlock &p_block) { expandCodeGroupContaining(p_block); }));

  connect(newInterface.data(), &TextEditInputMode::editorModeChanged, this,
          &VRichTextEditor::modeChanged);
  connect(newInterface.data(), &TextEditInputMode::textEditFocusIn, this, [this]() {
    auto mode = getInputMode();
    if (mode) {
      mode->focusIn();
    }
    emit focusIn();
  });
  connect(newInterface.data(), &TextEditInputMode::textEditFocusOut, this, [this]() {
    auto mode = getInputMode();
    if (mode) {
      mode->focusOut();
    }
    emit focusOut();
  });

  if (p_mode == InputMode::ViMode && m_config->m_viConfig) {
    auto kateViConfig = m_config->m_viConfig->toKateViConfig();
    kateViConfig->setTabWidth(qMax(1, m_config->m_tabStopWidth));
    auto viFactory = InputModeMgr::getInst().getFactory(InputMode::ViMode);
    static_cast<ViInputModeFactory *>(viFactory.data())->updateViConfig(kateViConfig);
  }

  auto modeFactory = InputModeMgr::getInst().getFactory(p_mode);
  Q_ASSERT(modeFactory);
  auto mode = modeFactory->createInputMode(newInterface.data());
  m_textEdit->setInputMode(mode);

  m_inputModeInterface.swap(newInterface);

  updateInputModeStatusWidget();

  emit modeChanged();
}

QSharedPointer<AbstractInputMode> VRichTextEditor::getInputMode() const {
  return m_textEdit->getInputMode();
}

QSharedPointer<QWidget> VRichTextEditor::inputModeStatusWidget() const {
  return m_inputModeStatusWidget ? m_inputModeStatusWidget->widget() : QSharedPointer<QWidget>();
}

void VRichTextEditor::updateInputModeStatusWidget() {
  auto mode = getInputMode();
  auto widget = mode ? mode->statusWidget() : QSharedPointer<InputModeStatusWidget>();
  if (widget == m_inputModeStatusWidget) {
    return;
  }

  m_inputModeStatusWidget = widget;

  disconnect(m_inputModeFocusConnection);
  if (widget) {
    m_inputModeFocusConnection = connect(widget.data(), &InputModeStatusWidget::focusOut, this,
                                         [this]() { m_textEdit->setFocus(); });
  }

  emit inputModeStatusWidgetChanged(widget ? widget->widget() : QSharedPointer<QWidget>());
}

void VRichTextEditor::detachInputModeStatusWidget() {
  if (!m_inputModeStatusWidget) {
    return;
  }

  auto widget = m_inputModeStatusWidget->widget();
  m_inputModeStatusWidget.clear();

  disconnect(m_inputModeFocusConnection);

  emit inputModeStatusWidgetChanged(QSharedPointer<QWidget>());

  if (widget) {
    widget->hide();
    widget->setParent(nullptr);
  }
}

EditorMode VRichTextEditor::getEditorMode() const {
  auto inputMode = getInputMode();
  Q_ASSERT(inputMode);
  return inputMode->editorMode();
}

bool VRichTextEditor::isReadOnly() const { return m_textEdit->isReadOnly(); }

void VRichTextEditor::setReadOnly(bool p_enabled) {
  m_textEdit->setReadOnly(p_enabled);
  if (p_enabled) {
    cancelImageResize();
    if (!m_hoveredImageSpan.isNull()) {
      m_hoveredImageSpan = QTextCursor();
      m_hoveredImageSrc.clear();
      m_textEdit->viewport()->update();
    }
  } else if (exitTrailingLinkFormat(m_textEdit, m_config->m_theme.data())) {
    scheduleFormatStateUpdate();
  }
  updateCodeBlockLanguageSelector();
}

void VRichTextEditor::setHtml(const QString &p_html) {
  cancelImageResize();
  m_hoveredImageSpan = QTextCursor();
  m_hoveredImageSrc.clear();
  m_normalizingCodeBlockMargins = true;
  m_undoCommandJustAdded = false;
  m_hasHoveredCodeBlock = false;
  m_hoveredCodeBlockNum = -1;
  if (m_floatingWidgetMgr) {
    m_floatingWidgetMgr->clearSlot(BlockFloatingWidgetMgr::CodeBlockSelectorSlot);
    m_floatingWidgetMgr->clearSlot(BlockFloatingWidgetMgr::HostWidgetSlot);
  }
  if (m_imageHandler) {
    m_imageHandler->resetHasImages();
  }
  RichTextHtmlCodec::setHtml(m_textEdit, p_html, m_config->m_theme.data());
  applyLineSpacingOnLoad();
  applyCodeBlockLineWrapOnLoad();
  m_normalizingCodeBlockMargins = false;
  m_baseCodeBlockBg = QColor();
  if (m_highlighter) {
    m_highlighter->resetBaseRichTextTheme();
    m_highlighter->invalidateCodeGroups();
  }
  updateCodeBlockBackgroundSelections();
  updateCodeBlockLanguageSelector();
  emitFormatStateIfChanged();
  if (m_document) {
    m_document->observeHistory();
    m_document->updateLineStartFormatSnapshot(m_textEdit->textCursor(), m_config->m_theme.data());
  }
}

QString VRichTextEditor::toHtml() const {
  return RichTextHtmlCodec::toHtml(m_textEdit->document());
}

bool VRichTextEditor::isModified() const { return m_textEdit->document()->isModified(); }

void VRichTextEditor::setModified(bool p_modified) {
  m_textEdit->document()->setModified(p_modified);
}

QUrl VRichTextEditor::opaqueResourceBaseUrl() { return QUrl(QStringLiteral("vxnote://note/")); }

QSharedPointer<QTextDocument> VRichTextEditor::documentFromHtml(const QString &p_html) {
  return RichTextHtmlCodec::documentFromHtml(p_html);
}

bool VRichTextEditor::isInlineCodeFormat(const QTextCharFormat &p_format) {
  return p_format.boolProperty(c_richTextInlineCodeProperty);
}

bool VRichTextEditor::isBlockquoteFormat(const QTextBlockFormat &p_format) {
  return p_format.boolProperty(c_richTextBlockquoteProperty);
}

QString VRichTextEditor::codeBlockLanguage(const QTextBlockFormat &p_format) {
  return p_format.stringProperty(c_richTextCodeBlockLanguageProperty);
}

bool VRichTextEditor::isCodeBlockFormat(const QTextBlockFormat &p_format) {
  return p_format.boolProperty(c_richTextCodeBlockProperty);
}

void VRichTextEditor::setResourceLoader(ResourceLoader p_loader) {
  m_resourceLoader = p_loader;
  if (m_document) {
    m_document->setResourceLoader(std::move(p_loader));
    if (m_textEdit) {
      m_textEdit->viewport()->update();
    }
  }
}

void VRichTextEditor::clearResourceCache() {
  if (m_document) {
    m_document->clearResourceCache();
    if (m_textEdit) {
      m_textEdit->viewport()->update();
    }
  }
}

void VRichTextEditor::print(QPagedPaintDevice *p_printer) const {
  if (!p_printer || !m_document) {
    return;
  }
  if (!m_resourceLoader) {
    m_document->print(p_printer);
    return;
  }
  // Build a paginated fail-closed RichTextDocument with the active ResourceLoader
  // and RichTextImageHandler installed BEFORE importing HTML. Setting finite
  // pageSize + paintDevice avoids QTextDocument::print() creating an internal
  // plain-QTextDocument clone (which would lose our RichTextDocument subclass).
  RichTextDocument copy;
  auto *imgHandler = new RichTextImageHandler(nullptr, &copy);
  imgHandler->setClamping(false, 0);
  if (auto *layout = copy.documentLayout()) {
    layout->registerHandler(QTextFormat::ImageObject, imgHandler);
    layout->setPaintDevice(p_printer);
  }
  copy.setDefaultFont(m_document->defaultFont());
  copy.setResourceLoader(m_resourceLoader);
  const QSizeF pageSize(p_printer->width(), p_printer->height());
  if (pageSize.width() > 0 && pageSize.height() > 0) {
    copy.setPageSize(pageSize);
  }
  copy.setHtml(m_document->toHtml());
  copy.print(p_printer);
}

const QString &VRichTextEditor::getBasePath() const { return m_basePath; }

void VRichTextEditor::setBasePath(const QString &p_basePath) {
  m_basePath = p_basePath;
  if (m_basePath.isEmpty()) {
    document()->setBaseUrl(QUrl());
  } else {
    QString dirPath = QDir::cleanPath(m_basePath);
    if (!dirPath.endsWith(QLatin1Char('/'))) {
      dirPath.append(QLatin1Char('/'));
    }
    document()->setBaseUrl(QUrl::fromLocalFile(dirPath));
  }
}

QPair<int, int> VRichTextEditor::getCursorPosition() const {
  const auto cursor = m_textEdit->textCursor();
  return qMakePair(cursor.block().blockNumber(), cursor.positionInBlock());
}

int VRichTextEditor::getTopLine() const {
  return TextEditUtils::firstVisibleBlock(m_textEdit).blockNumber();
}

void VRichTextEditor::scrollToLine(int p_lineNumber, bool p_forceCursor) {
  if (p_lineNumber < 0) {
    return;
  }
  if (p_lineNumber >= document()->blockCount()) {
    p_lineNumber = document()->blockCount() - 1;
  }
  auto targetBlock = document()->findBlockByNumber(p_lineNumber);
  if (targetBlock.isValid() && !targetBlock.isVisible()) {
    expandCodeGroupContaining(targetBlock);
  }
  TextEditUtils::scrollBlockInPage(m_textEdit, p_lineNumber, TextEditUtils::PagePosition::Top, 0);

  const auto rect = m_textEdit->cursorRect();
  if (p_forceCursor || rect.y() < 0 || rect.y() > m_textEdit->viewport()->rect().height()) {
    auto cursor = m_textEdit->textCursor();
    auto block = document()->findBlockByNumber(p_lineNumber);
    cursor.setPosition(block.position() + block.length() - 1);
    m_textEdit->setTextCursor(cursor);
  }
}

void VRichTextEditor::enterInsertModeIfApplicable() {
  auto inputMode = getInputMode();
  Q_ASSERT(inputMode);
  if (inputMode->mode() == InputMode::ViMode) {
    auto *viInputMode = dynamic_cast<ViInputMode *>(inputMode.data());
    if (viInputMode) {
      viInputMode->changeViInputMode(KateVi::ViMode::InsertMode);
    }
  }
}

void VRichTextEditor::insertText(const QString &p_text) { m_textEdit->insertPlainText(p_text); }

void VRichTextEditor::setLeaderKeyToSkip(int p_key, Qt::KeyboardModifiers p_modifiers) {
  m_textEdit->setLeaderKeyToSkip(p_key, p_modifiers);
}

int VRichTextEditor::zoomDelta() const { return m_zoomDelta; }

int VRichTextEditor::editorFontPointSize() const { return m_editorFontPointSize; }

int VRichTextEditor::baseEditorFontPointSize() const { return m_themeFont.pointSize(); }

void VRichTextEditor::zoom(int p_delta) {
  if (p_delta == m_zoomDelta) {
    return;
  }

  const int minSize = 2;
  const int step = p_delta - m_zoomDelta;
  if (m_editorFontPointSize <= minSize && step < 0) {
    return;
  }

  const int ptSz = qMax(m_editorFontPointSize + step, minSize);
  if (m_editorFontPointSize == ptSz) {
    return;
  }

  m_zoomDelta = p_delta;
  m_editorFontPointSize = ptSz;

  QFont ft = m_themeFont;
  ft.setPointSize(ptSz);
  m_textEdit->setFont(ft);
  m_textEdit->document()->setDefaultFont(ft);
  updateSpaceWidth();
}

void VRichTextEditor::peekText(const QString &p_text, FindFlags p_flags) {
  m_findReplaceHelper->peekText(p_text, p_flags);
}

VRichTextEditor::FindResult VRichTextEditor::findText(const QStringList &p_texts, FindFlags p_flags,
                                                      int p_start, int p_end,
                                                      int p_currentMatchLine) {
  return m_findReplaceHelper->findText(p_texts, p_flags, p_start, p_end, p_currentMatchLine);
}

VRichTextEditor::FindResult VRichTextEditor::replaceText(const QString &p_text, FindFlags p_flags,
                                                         const QString &p_replaceText, int p_start,
                                                         int p_end) {
  return m_findReplaceHelper->replaceText(p_text, p_flags, p_replaceText, p_start, p_end);
}

VRichTextEditor::FindResult VRichTextEditor::replaceAll(const QString &p_text, FindFlags p_flags,
                                                        const QString &p_replaceText, int p_start,
                                                        int p_end) {
  return m_findReplaceHelper->replaceAll(p_text, p_flags, p_replaceText, p_start, p_end);
}

void VRichTextEditor::clearIncrementalSearchHighlight() {
  m_findReplaceHelper->clearIncrementalSearchHighlight();
}

void VRichTextEditor::clearSearchHighlight() { m_findReplaceHelper->clearSearchHighlight(); }

void VRichTextEditor::clearFindResultCache() { m_findReplaceHelper->clearCache(); }

bool VRichTextEditor::isSpellCheckEnabled() const { return m_parameters->m_spellCheckEnabled; }

bool VRichTextEditor::isAutoDetectLanguageEnabled() const {
  return m_parameters->m_autoDetectLanguageEnabled;
}

QString VRichTextEditor::currentSpellCheckLanguage() const {
  return m_parameters->m_defaultSpellCheckLanguage;
}

QMap<QString, QString> VRichTextEditor::availableSpellCheckDictionaries() const {
  return SpellChecker::getInst().availableDictionaries();
}

void VRichTextEditor::setSpellCheckEnabled(bool p_enabled) {
  m_parameters->m_spellCheckEnabled = p_enabled;
  updateSpellCheck();
  emit spellCheckStateChanged();
}

void VRichTextEditor::setAutoDetectLanguageEnabled(bool p_enabled) {
  m_parameters->m_autoDetectLanguageEnabled = p_enabled;
  updateSpellCheck();
  emit spellCheckStateChanged();
}

void VRichTextEditor::setSpellCheckLanguage(const QString &p_language) {
  const bool changed = (m_parameters->m_defaultSpellCheckLanguage != p_language);
  m_parameters->m_defaultSpellCheckLanguage = p_language;
  updateSpellCheck();
  if (changed && m_parameters->m_spellCheckEnabled && m_highlighter) {
    m_highlighter->refreshSpellCheck();
  }
  emit spellCheckStateChanged();
}

void VRichTextEditor::updateSpellCheck() {
  if (m_parameters->m_spellCheckEnabled) {
    SpellChecker::getInst().setCurrentLanguage(m_parameters->m_defaultSpellCheckLanguage);
  }
  if (m_highlighter) {
    m_highlighter->setSpellCheckEnabled(m_parameters->m_spellCheckEnabled);
    m_highlighter->setAutoDetectLanguageEnabled(m_parameters->m_autoDetectLanguageEnabled);
  }
}

bool VRichTextEditor::appendSpellCheckMenu(QContextMenuEvent *p_event, QMenu *p_menu) {
  if (!m_highlighter || !m_parameters->m_spellCheckEnabled) {
    return false;
  }

  auto &spellChecker = SpellChecker::getInst();
  if (!spellChecker.isValid()) {
    return false;
  }

  auto mouseCursor = m_textEdit->cursorForPosition(p_event->pos());
  const int mouseCursorPos = mouseCursor.position();
  mouseCursor.select(QTextCursor::WordUnderCursor);
  if (mouseCursor.selectionStart() > mouseCursorPos ||
      mouseCursor.selectionEnd() <= mouseCursorPos) {
    return false;
  }

  const auto selectedWord = mouseCursor.selectedText();
  if (selectedWord.isEmpty() || !spellChecker.isMisspelled(selectedWord)) {
    return false;
  }

  p_menu->addSeparator();
  auto *subMenu = p_menu->addMenu(tr("Spelling \"%1\"").arg(selectedWord));

  subMenu->addAction(tr("Ignore Word"), this, [this, selectedWord, mouseCursorPos]() {
    SpellChecker::getInst().ignoreWord(selectedWord);
    auto block = document()->findBlock(mouseCursorPos);
    m_highlighter->refreshBlockSpellCheck(block);
  });

  subMenu->addAction(tr("Add To Dictionary"), this, [this, selectedWord, mouseCursorPos]() {
    SpellChecker::getInst().addToDictionary(selectedWord);
    auto block = document()->findBlock(mouseCursorPos);
    m_highlighter->refreshBlockSpellCheck(block);
  });

  if (!isReadOnly()) {
    subMenu->addSeparator();

    const auto suggestions =
        spellChecker.suggest(selectedWord, m_parameters->m_autoDetectLanguageEnabled);
    if (suggestions.isEmpty()) {
      auto *act = subMenu->addAction(tr("No Suggestions"));
      act->setEnabled(false);
    } else {
      const int magic = 0x133;
      const int maxSuggestions = 8;
      int added = 0;
      for (const auto &sug : suggestions) {
        if (sug.isEmpty()) {
          continue;
        }
        auto *act = subMenu->addAction(sug);
        act->setData(magic);
        if (++added >= maxSuggestions) {
          break;
        }
      }

      connect(p_menu, &QMenu::triggered, this, [this, mouseCursor, magic](QAction *p_act) {
        if (p_act->data().toInt() == magic && !isReadOnly()) {
          Q_ASSERT(mouseCursor.hasSelection());
          auto cursor = mouseCursor;
          cursor.insertText(p_act->text());
          m_textEdit->setTextCursor(cursor);
        }
      });
    }
  }

  return true;
}

void VRichTextEditor::prepareTableContextMenuCursor(QContextMenuEvent *p_event) {
  if (!p_event || !m_textEdit) {
    return;
  }
  // Keyboard-invoked context menus (Menu key / Shift+F10) keep the current caret/selection.
  if (p_event->reason() == QContextMenuEvent::Keyboard) {
    return;
  }
  const QTextCursor clicked = m_textEdit->cursorForPosition(p_event->pos());
  QTextTable *table = clicked.currentTable();
  if (!table) {
    return;
  }
  const QTextTableCell clickedCell = table->cellAt(clicked);
  if (!clickedCell.isValid()) {
    return;
  }

  // Preserve an existing selection in the same table when the right-click lands
  // inside it (so Merge Cells, Cut, and Copy operate on the selection).
  const QTextCursor caret = m_textEdit->textCursor();
  if (caret.hasSelection() && caret.currentTable() == table) {
    int firstRow = -1, numRows = -1, firstCol = -1, numCols = -1;
    caret.selectedTableCells(&firstRow, &numRows, &firstCol, &numCols);
    if (firstRow >= 0 && numRows > 0 && numCols > 0) {
      const int r = clickedCell.row();
      const int c = clickedCell.column();
      if (r >= firstRow && r < firstRow + numRows && c >= firstCol && c < firstCol + numCols) {
        return;
      }
    } else {
      const int clickPos = clicked.position();
      if (clickPos >= caret.selectionStart() && clickPos <= caret.selectionEnd()) {
        return;
      }
    }
  }

  m_textEdit->setTextCursor(clicked);
}

bool VRichTextEditor::prependTableMenu(QContextMenuEvent *p_event, QMenu *p_menu) {
  if (!p_event || !p_menu || !m_textEdit) {
    return false;
  }
  const QTextCursor targetCursor = (p_event->reason() == QContextMenuEvent::Keyboard)
                                       ? m_textEdit->textCursor()
                                       : m_textEdit->cursorForPosition(p_event->pos());
  QPointer<QTextTable> table(targetCursor.currentTable());
  if (!table) {
    return false;
  }
  const QTextTableCell clickedCell = table->cellAt(targetCursor);
  if (!clickedCell.isValid()) {
    return false;
  }

  const int clickedRow = clickedCell.row();
  const int clickedCol = clickedCell.column();
  const bool writable = !isReadOnly();

  // Evaluate merge eligibility from the live selection (which may span multiple cells),
  // and split eligibility from the clicked cell specifically.
  const RichTextFormatState state = formatState();
  const bool canMerge = writable && state.m_canMergeTableCells;
  const bool canSplit = writable && (clickedCell.rowSpan() > 1 || clickedCell.columnSpan() > 1);

  auto *tableMenu = new QMenu(tr("Table"), p_menu);
  tableMenu->setObjectName(QStringLiteral("vteRichTextTableMenu"));

  // Helper to target the exact clicked cell at trigger time (even if a multi-cell
  // selection was preserved for Merge/Cut/Copy) and revalidate table lifetime.
  auto withClickedCell = [this, table, clickedRow, clickedCol](std::function<void()> p_op) {
    return [this, table, clickedRow, clickedCol, op = std::move(p_op)]() {
      if (!table || isReadOnly()) {
        return;
      }
      if (clickedRow < 0 || clickedRow >= table->rows() || clickedCol < 0 ||
          clickedCol >= table->columns()) {
        return;
      }
      const QTextTableCell cell = table->cellAt(clickedRow, clickedCol);
      if (!cell.isValid()) {
        return;
      }
      m_textEdit->setTextCursor(cell.firstCursorPosition());
      op();
    };
  };

  const QTextCursor selectionCursor =
      (m_textEdit->textCursor().currentTable() == table) ? m_textEdit->textCursor() : targetCursor;
  const QPair<int, int> rowRange = RichTextFormatOps::selectedTableRowRange(table, selectionCursor);
  const QPair<int, int> colRange =
      RichTextFormatOps::selectedTableColumnRange(table, selectionCursor);
  const int clipRowCount = RichTextFormatOps::clipboardTableRowCount();
  const int clipColCount = RichTextFormatOps::clipboardTableColumnCount();

  auto withTableSelection = [this, table, clickedRow, clickedCol](bool p_requireWritable,
                                                                  std::function<void()> p_op) {
    return [this, table, clickedRow, clickedCol, p_requireWritable, op = std::move(p_op)]() {
      if (!table || (p_requireWritable && isReadOnly())) {
        return;
      }
      if (m_textEdit->textCursor().currentTable() != table) {
        if (clickedRow < 0 || clickedRow >= table->rows() || clickedCol < 0 ||
            clickedCol >= table->columns()) {
          return;
        }
        const QTextTableCell cell = table->cellAt(clickedRow, clickedCol);
        if (!cell.isValid()) {
          return;
        }
        m_textEdit->setTextCursor(cell.firstCursorPosition());
      }
      op();
    };
  };

  QAction *mergeAct = tableMenu->addAction(tr("Merge Cells"));
  mergeAct->setObjectName(QStringLiteral("MergeCells"));
  mergeAct->setEnabled(canMerge);
  connect(mergeAct, &QAction::triggered, this, &VRichTextEditor::mergeTableCells);

  QAction *splitAct = tableMenu->addAction(tr("Split Cell"));
  splitAct->setObjectName(QStringLiteral("SplitCell"));
  splitAct->setEnabled(canSplit);
  connect(splitAct, &QAction::triggered, this, withClickedCell([this]() { splitTableCell(); }));

  tableMenu->addSeparator();

  QAction *insRowAbove = tableMenu->addAction(tr("Insert Row Above"));
  insRowAbove->setObjectName(QStringLiteral("InsertRowAbove"));
  insRowAbove->setEnabled(writable);
  connect(insRowAbove, &QAction::triggered, this,
          withClickedCell([this]() { insertTableRow(false); }));

  QAction *insRowBelow = tableMenu->addAction(tr("Insert Row Below"));
  insRowBelow->setObjectName(QStringLiteral("InsertRowBelow"));
  insRowBelow->setEnabled(writable);
  connect(insRowBelow, &QAction::triggered, this,
          withClickedCell([this]() { insertTableRow(true); }));

  QAction *moveRowUp = tableMenu->addAction(tr("Move Row Up"));
  moveRowUp->setObjectName(QStringLiteral("MoveRowUp"));
  moveRowUp->setEnabled(writable && RichTextFormatOps::canMoveTableRow(table, clickedRow, -1));
  connect(moveRowUp, &QAction::triggered, this, withClickedCell([this]() { moveTableRow(-1); }));

  QAction *moveRowDown = tableMenu->addAction(tr("Move Row Down"));
  moveRowDown->setObjectName(QStringLiteral("MoveRowDown"));
  moveRowDown->setEnabled(writable && RichTextFormatOps::canMoveTableRow(table, clickedRow, 1));
  connect(moveRowDown, &QAction::triggered, this, withClickedCell([this]() { moveTableRow(1); }));
  QAction *copyRows = tableMenu->addAction(rowRange.second > 1 ? tr("Copy Rows") : tr("Copy Row"));
  copyRows->setObjectName(QStringLiteral("CopyRows"));
  copyRows->setEnabled(RichTextFormatOps::canCopyTableRows(table, rowRange.first, rowRange.second));
  connect(copyRows, &QAction::triggered, this,
          withTableSelection(false, [this]() { copyTableRows(); }));

  QAction *cutRows = tableMenu->addAction(rowRange.second > 1 ? tr("Cut Rows") : tr("Cut Row"));
  cutRows->setObjectName(QStringLiteral("CutRows"));
  cutRows->setEnabled(writable &&
                      RichTextFormatOps::canCutTableRows(table, rowRange.first, rowRange.second));
  connect(cutRows, &QAction::triggered, this,
          withTableSelection(true, [this]() { cutTableRows(); }));

  QAction *pasteRowsAbove =
      tableMenu->addAction(clipRowCount > 1 ? tr("Paste Rows Above") : tr("Paste Row Above"));
  pasteRowsAbove->setObjectName(QStringLiteral("PasteRowsAbove"));
  pasteRowsAbove->setEnabled(writable && RichTextFormatOps::canPasteTableRowsAt(table, clickedRow));
  connect(pasteRowsAbove, &QAction::triggered, this,
          withClickedCell([this]() { pasteTableRows(false); }));

  QAction *pasteRowsBelow =
      tableMenu->addAction(clipRowCount > 1 ? tr("Paste Rows Below") : tr("Paste Row Below"));
  pasteRowsBelow->setObjectName(QStringLiteral("PasteRowsBelow"));
  pasteRowsBelow->setEnabled(writable && RichTextFormatOps::canPasteTableRowsAt(
                                             table, clickedRow + clickedCell.rowSpan()));
  connect(pasteRowsBelow, &QAction::triggered, this,
          withClickedCell([this]() { pasteTableRows(true); }));
  QAction *delRow = tableMenu->addAction(tr("Delete Row"));
  delRow->setObjectName(QStringLiteral("DeleteRow"));
  delRow->setEnabled(writable && table->rows() > 1);
  connect(delRow, &QAction::triggered, this, withClickedCell([this]() { removeTableRow(); }));

  tableMenu->addSeparator();

  QAction *insColLeft = tableMenu->addAction(tr("Insert Column Left"));
  insColLeft->setObjectName(QStringLiteral("InsertColumnLeft"));
  insColLeft->setEnabled(writable);
  connect(insColLeft, &QAction::triggered, this,
          withClickedCell([this]() { insertTableColumn(false); }));

  QAction *insColRight = tableMenu->addAction(tr("Insert Column Right"));
  insColRight->setObjectName(QStringLiteral("InsertColumnRight"));
  insColRight->setEnabled(writable);
  connect(insColRight, &QAction::triggered, this,
          withClickedCell([this]() { insertTableColumn(true); }));

  QAction *moveColLeft = tableMenu->addAction(tr("Move Column Left"));
  moveColLeft->setObjectName(QStringLiteral("MoveColumnLeft"));
  moveColLeft->setEnabled(writable && RichTextFormatOps::canMoveTableColumn(table, clickedCol, -1));
  connect(moveColLeft, &QAction::triggered, this,
          withClickedCell([this]() { moveTableColumn(-1); }));

  QAction *moveColRight = tableMenu->addAction(tr("Move Column Right"));
  moveColRight->setObjectName(QStringLiteral("MoveColumnRight"));
  moveColRight->setEnabled(writable && RichTextFormatOps::canMoveTableColumn(table, clickedCol, 1));
  connect(moveColRight, &QAction::triggered, this,
          withClickedCell([this]() { moveTableColumn(1); }));
  QAction *copyCols =
      tableMenu->addAction(colRange.second > 1 ? tr("Copy Columns") : tr("Copy Column"));
  copyCols->setObjectName(QStringLiteral("CopyColumns"));
  copyCols->setEnabled(
      RichTextFormatOps::canCopyTableColumns(table, colRange.first, colRange.second));
  connect(copyCols, &QAction::triggered, this,
          withTableSelection(false, [this]() { copyTableColumns(); }));

  QAction *cutCols =
      tableMenu->addAction(colRange.second > 1 ? tr("Cut Columns") : tr("Cut Column"));
  cutCols->setObjectName(QStringLiteral("CutColumns"));
  cutCols->setEnabled(
      writable && RichTextFormatOps::canCutTableColumns(table, colRange.first, colRange.second));
  connect(cutCols, &QAction::triggered, this,
          withTableSelection(true, [this]() { cutTableColumns(); }));

  QAction *pasteColsLeft =
      tableMenu->addAction(clipColCount > 1 ? tr("Paste Columns Left") : tr("Paste Column Left"));
  pasteColsLeft->setObjectName(QStringLiteral("PasteColumnsLeft"));
  pasteColsLeft->setEnabled(writable &&
                            RichTextFormatOps::canPasteTableColumnsAt(table, clickedCol));
  connect(pasteColsLeft, &QAction::triggered, this,
          withClickedCell([this]() { pasteTableColumns(false); }));

  QAction *pasteColsRight =
      tableMenu->addAction(clipColCount > 1 ? tr("Paste Columns Right") : tr("Paste Column Right"));
  pasteColsRight->setObjectName(QStringLiteral("PasteColumnsRight"));
  pasteColsRight->setEnabled(writable && RichTextFormatOps::canPasteTableColumnsAt(
                                             table, clickedCol + clickedCell.columnSpan()));
  connect(pasteColsRight, &QAction::triggered, this,
          withClickedCell([this]() { pasteTableColumns(true); }));
  QAction *delCol = tableMenu->addAction(tr("Delete Column"));
  delCol->setObjectName(QStringLiteral("DeleteColumn"));
  delCol->setEnabled(writable && table->columns() > 1);
  connect(delCol, &QAction::triggered, this, withClickedCell([this]() { removeTableColumn(); }));

  tableMenu->addSeparator();

  QMenu *alignMenu = tableMenu->addMenu(tr("Alignment"));
  alignMenu->setObjectName(QStringLiteral("TableAlignmentMenu"));
  auto *alignGroup = new QActionGroup(alignMenu);
  alignGroup->setExclusive(true);

  const bool alignable = !RichTextFormatOps::isTableColumnSpanned(table, clickedCol);
  const Qt::Alignment currentAlign = RichTextFormatOps::tableColumnAlignment(table, clickedCol);
  const struct {
    Qt::Alignment m_align;
    const char *m_name;
    QString m_text;
  } alignEntries[] = {
      {Qt::Alignment(), "AlignmentDefault", tr("Default")},
      {Qt::AlignLeft, "AlignmentLeft", tr("Left")},
      {Qt::AlignHCenter, "AlignmentCenter", tr("Center")},
      {Qt::AlignRight, "AlignmentRight", tr("Right")},
  };
  for (const auto &entry : alignEntries) {
    QAction *act = alignMenu->addAction(entry.m_text);
    act->setObjectName(QString::fromLatin1(entry.m_name));
    act->setCheckable(true);
    act->setChecked(entry.m_align == currentAlign);
    act->setEnabled(writable && alignable);
    alignGroup->addAction(act);
    const Qt::Alignment desired = entry.m_align;
    connect(act, &QAction::triggered, this, withClickedCell([this, clickedCol, desired]() {
              RichTextFormatOps::setTableColumnAlignment(m_textEdit, clickedCol, desired);
              scheduleFormatStateUpdate();
            }));
  }

  tableMenu->addSeparator();

  QAction *resizeAct = tableMenu->addAction(tr("Resize Table"));
  resizeAct->setObjectName(QStringLiteral("ResizeTable"));
  resizeAct->setEnabled(writable);
  connect(resizeAct, &QAction::triggered, this, withClickedCell([this, clickedRow, clickedCol]() {
            promptResizeTable(clickedRow, clickedCol);
          }));

  tableMenu->addSeparator();

  const QString html = RichTextFormatOps::tableToHtml(table);
  QAction *copyTable = tableMenu->addAction(tr("Copy Table"));
  copyTable->setObjectName(QStringLiteral("CopyTable"));
  copyTable->setEnabled(!html.isEmpty());
  connect(copyTable, &QAction::triggered, this, [html]() {
    if (auto *cb = QApplication::clipboard()) {
      auto *mime = new QMimeData();
      mime->setHtml(html);
      mime->setText(html);
      cb->setMimeData(mime);
    }
  });

  tableMenu->addSeparator();

  QAction *delTable = tableMenu->addAction(tr("Delete Table"));
  delTable->setObjectName(QStringLiteral("DeleteTable"));
  delTable->setEnabled(writable);
  connect(delTable, &QAction::triggered, this, withClickedCell([this]() { deleteTable(); }));

  const QList<QAction *> existing = p_menu->actions();
  QAction *firstAct = existing.isEmpty() ? nullptr : existing.first();
  p_menu->insertMenu(firstAct, tableMenu);
  if (firstAct) {
    p_menu->insertSeparator(firstAct);
  }
  return true;
}

QTextCursor VRichTextEditor::findImageCursorAtContextMenuEvent(QContextMenuEvent *p_event) const {
  if (!p_event || !m_textEdit) {
    return QTextCursor();
  }
  auto *doc = document();
  if (!doc) {
    return QTextCursor();
  }

  auto imageAtDocPos = [doc](int p_pos) -> QTextCursor {
    if (p_pos < 0 || p_pos >= doc->characterCount() - 1) {
      return QTextCursor();
    }
    if (doc->characterAt(p_pos) != QChar::ObjectReplacementCharacter) {
      return QTextCursor();
    }
    QTextCursor check(doc);
    check.setPosition(p_pos);
    check.setPosition(p_pos + 1, QTextCursor::KeepAnchor);
    return check.charFormat().isImageFormat() ? check : QTextCursor();
  };

  if (p_event->reason() == QContextMenuEvent::Keyboard) {
    const QTextCursor caret = m_textEdit->textCursor();
    if (caret.hasSelection() && caret.selectionEnd() - caret.selectionStart() == 1) {
      QTextCursor hit = imageAtDocPos(caret.selectionStart());
      if (!hit.isNull()) {
        return hit;
      }
    }
    for (int probe : {caret.position(), caret.position() - 1}) {
      QTextCursor hit = imageAtDocPos(probe);
      if (!hit.isNull()) {
        return hit;
      }
    }
    return QTextCursor();
  }

  return findImageAtViewportPos(p_event->pos());
}

namespace {
constexpr qreal c_imageHandleVisualSize = 10.0;
constexpr qreal c_imageHandleHitPad = 2.0;
constexpr qreal c_imageMinDim = 16.0;
constexpr qreal c_imageMaxDim = 10000.0;

QRectF imageResizeHandleRect(const QRectF &p_imgRect) {
  const qreal w = qMin(c_imageHandleVisualSize, qMax(4.0, p_imgRect.width()));
  const qreal h = qMin(c_imageHandleVisualSize, qMax(4.0, p_imgRect.height()));
  return QRectF(p_imgRect.right() - w, p_imgRect.bottom() - h, w, h);
}

QRectF imageResizeHandleHitRect(const QRectF &p_imgRect) {
  return imageResizeHandleRect(p_imgRect).adjusted(-c_imageHandleHitPad, -c_imageHandleHitPad,
                                                   c_imageHandleHitPad, c_imageHandleHitPad);
}
} // namespace

QRectF VRichTextEditor::imageViewportRect(int p_docPos, const QTextCharFormat &p_fmt) const {
  auto *doc = document();
  auto *layout = doc ? doc->documentLayout() : nullptr;
  if (!doc || !layout || !m_textEdit) {
    return QRectF();
  }
  const QTextBlock blk = doc->findBlock(p_docPos);
  const QTextLayout *bl = blk.isValid() ? blk.layout() : nullptr;
  if (!bl) {
    return QRectF();
  }
  const int rel = p_docPos - blk.position();
  const QTextLine line = bl->lineForTextPosition(rel);
  if (!line.isValid()) {
    return QRectF();
  }
  const qreal xOffset =
      m_textEdit->horizontalScrollBar() ? m_textEdit->horizontalScrollBar()->value() : 0.0;
  const qreal yOffset =
      m_textEdit->verticalScrollBar() ? m_textEdit->verticalScrollBar()->value() : 0.0;
  const QRectF br = layout->blockBoundingRect(blk).translated(-xOffset, -yOffset);
  const qreal x1 = br.left() + line.cursorToX(rel);
  const qreal x2 = br.left() + line.cursorToX(rel + 1);
  const qreal imgW = qAbs(x2 - x1);
  const QSizeF imgSz = m_imageHandler ? m_imageHandler->intrinsicSize(doc, p_docPos, p_fmt)
                                      : QSizeF(imgW, line.height());
  const qreal imgH = qMin(line.height(), qMax(1.0, imgSz.height()));
  const qreal lineTop = br.top() + line.y();
  const qreal fontDescent = QFontMetricsF(p_fmt.font()).descent();
  const auto valign = p_fmt.verticalAlignment();
  qreal imgTop = lineTop + line.ascent() - imgH;
  if (valign == QTextCharFormat::AlignTop) {
    imgTop = lineTop;
  } else if (valign == QTextCharFormat::AlignMiddle) {
    imgTop = lineTop + (line.height() - imgH) * 0.5;
  } else if (valign == QTextCharFormat::AlignBottom) {
    imgTop = lineTop + line.height() - imgH;
  } else if (valign == QTextCharFormat::AlignBaseline) {
    imgTop = lineTop + line.ascent() - (imgH - fontDescent);
  }
  imgTop = qBound(lineTop, imgTop, lineTop + line.height() - imgH);
  return QRectF(QPointF(qMin(x1, x2), imgTop), QSizeF(imgW, imgH));
}

QTextCursor VRichTextEditor::findImageAtViewportPos(const QPoint &p_vpPos,
                                                    QRectF *p_outRect) const {
  auto *doc = document();
  if (!doc || !m_textEdit) {
    return QTextCursor();
  }
  const QTextCursor clicked = m_textEdit->cursorForPosition(p_vpPos);
  for (int probe : {clicked.position(), clicked.position() - 1}) {
    if (probe < 0 || probe >= doc->characterCount() - 1 ||
        doc->characterAt(probe) != QChar::ObjectReplacementCharacter) {
      continue;
    }
    QTextCursor imgCur(doc);
    imgCur.setPosition(probe);
    imgCur.setPosition(probe + 1, QTextCursor::KeepAnchor);
    if (!imgCur.charFormat().isImageFormat()) {
      continue;
    }
    const QRectF imgRect = imageViewportRect(probe, imgCur.charFormat());
    if (imgRect.contains(QPointF(p_vpPos))) {
      if (p_outRect) {
        *p_outRect = imgRect;
      }
      return imgCur;
    }
  }
  return QTextCursor();
}

QTextCursor VRichTextEditor::revalidateTrackedImage(const QTextCursor &p_span,
                                                    const QString &p_expectedSrc) const {
  auto *doc = document();
  if (!doc || p_span.isNull() || p_span.document() != doc || !p_span.hasSelection() ||
      p_span.selectionEnd() - p_span.selectionStart() != 1) {
    return QTextCursor();
  }
  const int pos = p_span.selectionStart();
  if (pos < 0 || pos >= doc->characterCount() - 1 ||
      doc->characterAt(pos) != QChar::ObjectReplacementCharacter) {
    return QTextCursor();
  }
  QTextCursor c(doc);
  c.setPosition(pos);
  c.setPosition(pos + 1, QTextCursor::KeepAnchor);
  if (!c.charFormat().isImageFormat() || c.charFormat().toImageFormat().name() != p_expectedSrc) {
    return QTextCursor();
  }
  return c;
}

void VRichTextEditor::updateHoveredImage(const QPoint &p_vpPos) {
  if (isReadOnly() || m_resizingImage) {
    return;
  }
  const int prevPos = m_hoveredImageSpan.hasSelection() ? m_hoveredImageSpan.selectionStart() : -1;

  // Keep current hovered image active if pointer is over its resize handle hit zone
  // (which extends 2px outside the image's bottom-right corner).
  QTextCursor hit;
  QRectF hitRect;
  if (!m_hoveredImageSpan.isNull()) {
    QTextCursor existing = revalidateTrackedImage(m_hoveredImageSpan, m_hoveredImageSrc);
    if (!existing.isNull()) {
      const QRectF existingRect =
          imageViewportRect(existing.selectionStart(), existing.charFormat());
      if (imageResizeHandleHitRect(existingRect).contains(QPointF(p_vpPos))) {
        hit = existing;
        hitRect = existingRect;
      }
    }
  }
  if (hit.isNull()) {
    hit = findImageAtViewportPos(p_vpPos, &hitRect);
  }

  const int newPos = hit.hasSelection() ? hit.selectionStart() : -1;
  if (newPos != prevPos) {
    m_hoveredImageSpan = hit;
    m_hoveredImageSrc = hit.isNull() ? QString() : hit.charFormat().toImageFormat().name();
    m_textEdit->viewport()->update();
  }

  if (!hit.isNull() && imageResizeHandleHitRect(hitRect).contains(QPointF(p_vpPos))) {
    m_textEdit->viewport()->setCursor(Qt::SizeFDiagCursor);
  }
}

void VRichTextEditor::cancelImageResize() {
  if (!m_resizingImage) {
    return;
  }
  m_resizingImage = false;
  m_resizeImageSpan = QTextCursor();
  m_resizeImageSrc.clear();
  if (m_textEdit && m_textEdit->viewport()) {
    m_textEdit->viewport()->setCursor(Qt::IBeamCursor);
    m_textEdit->viewport()->update();
  }
}

void VRichTextEditor::paintImageResizeOverlay(QPainter &p_painter, const QRect &p_clipRect) const {
  Q_UNUSED(p_clipRect);
  if (isReadOnly() || !m_textEdit) {
    return;
  }

  const QColor accent = m_themePalette.color(QPalette::Highlight).isValid()
                            ? m_themePalette.color(QPalette::Highlight)
                            : QColor(0x09, 0x69, 0xda);
  const QColor baseBg = m_themePalette.color(QPalette::Base).isValid()
                            ? m_themePalette.color(QPalette::Base)
                            : QColor(Qt::white);

  auto drawHandle = [&](const QRectF &p_rect) {
    const QRectF handle = imageResizeHandleRect(p_rect);
    p_painter.fillRect(handle, accent);
    p_painter.setPen(QPen(baseBg, 1.0));
    p_painter.drawRect(handle.adjusted(0.5, 0.5, -0.5, -0.5));
  };

  if (m_resizingImage) {
    const QTextCursor cur = revalidateTrackedImage(m_resizeImageSpan, m_resizeImageSrc);
    if (cur.isNull()) {
      return;
    }
    const QRectF origRect = imageViewportRect(cur.selectionStart(), cur.charFormat());
    if (origRect.isEmpty()) {
      return;
    }
    const QRectF previewRect(origRect.topLeft(), m_resizePreviewSize);
    p_painter.save();
    QPen dashedPen(accent, 1.5, Qt::DashLine);
    p_painter.setPen(dashedPen);
    p_painter.setBrush(Qt::NoBrush);
    p_painter.drawRect(previewRect.adjusted(0.5, 0.5, -0.5, -0.5));
    drawHandle(previewRect);

    // Size badge "W x H" near bottom-left of preview rect.
    const QString label = QStringLiteral("%1 × %2")
                              .arg(qRound(m_resizePreviewSize.width()))
                              .arg(qRound(m_resizePreviewSize.height()));
    QFont badgeFont = p_painter.font();
    badgeFont.setPointSize(qMax(8, badgeFont.pointSize() - 2));
    p_painter.setFont(badgeFont);
    const QFontMetricsF fm(badgeFont);
    const QRectF textBounds = fm.boundingRect(label);
    const QRectF badgeRect(previewRect.left() + 4.0,
                           qMax(2.0, previewRect.bottom() - textBounds.height() - 8.0),
                           textBounds.width() + 8.0, textBounds.height() + 4.0);
    QColor badgeBg = accent;
    badgeBg.setAlpha(215);
    p_painter.fillRect(badgeRect, badgeBg);
    p_painter.setPen(m_themePalette.color(QPalette::HighlightedText).isValid()
                         ? m_themePalette.color(QPalette::HighlightedText)
                         : QColor(Qt::white));
    p_painter.drawText(badgeRect, Qt::AlignCenter, label);
    p_painter.restore();
    return;
  }

  if (!m_hoveredImageSpan.isNull()) {
    const QTextCursor cur = revalidateTrackedImage(m_hoveredImageSpan, m_hoveredImageSrc);
    if (cur.isNull()) {
      return;
    }
    const QRectF imgRect = imageViewportRect(cur.selectionStart(), cur.charFormat());
    if (imgRect.isEmpty()) {
      return;
    }
    p_painter.save();
    QColor borderCol = accent;
    borderCol.setAlpha(180);
    p_painter.setPen(QPen(borderCol, 1.0));
    p_painter.setBrush(Qt::NoBrush);
    p_painter.drawRect(imgRect.adjusted(0.5, 0.5, -0.5, -0.5));
    drawHandle(imgRect);
    p_painter.restore();
  }
}

QImage VRichTextEditor::resolveImageForFormat(const QTextImageFormat &p_fmt) const {
  return RichTextImageHandler::resolveImage(document(), p_fmt);
}

bool VRichTextEditor::applyTrackedImageSize(const QTextCursor &p_span, const QString &p_expectedSrc,
                                            int p_width, int p_height) {
  if (isReadOnly()) {
    return false;
  }
  QTextCursor target = revalidateTrackedImage(p_span, p_expectedSrc);
  if (target.isNull()) {
    return false;
  }
  QTextImageFormat updated = target.charFormat().toImageFormat();
  if (p_width > 0) {
    updated.setWidth(p_width);
  } else {
    updated.clearProperty(QTextFormat::ImageWidth);
  }
  if (p_height > 0) {
    updated.setHeight(p_height);
  } else {
    updated.clearProperty(QTextFormat::ImageHeight);
  }
  target.beginEditBlock();
  target.setCharFormat(updated);
  target.endEditBlock();
  scheduleFormatStateUpdate();
  return true;
}

bool VRichTextEditor::deleteTrackedImage(const QTextCursor &p_span, const QString &p_expectedSrc) {
  if (isReadOnly()) {
    return false;
  }
  QTextCursor target = revalidateTrackedImage(p_span, p_expectedSrc);
  if (target.isNull()) {
    return false;
  }
  target.beginEditBlock();
  target.removeSelectedText();
  target.endEditBlock();
  m_textEdit->setTextCursor(target);
  scheduleFormatStateUpdate();
  return true;
}

bool VRichTextEditor::prependImageMenu(QContextMenuEvent *p_event, QMenu *p_menu) {
  if (!p_event || !p_menu || !m_textEdit) {
    return false;
  }
  const QTextCursor imgCursor = findImageCursorAtContextMenuEvent(p_event);
  if (imgCursor.isNull()) {
    return false;
  }

  const QTextImageFormat imgFmt = imgCursor.charFormat().toImageFormat();
  const QString src = imgFmt.name();
  const QImage resolvedImg = RichTextImageHandler::resolveImage(document(), imgFmt);
  const bool writable = !isReadOnly();
  const bool hasExplicitSize =
      (imgFmt.hasProperty(QTextFormat::ImageWidth) && imgFmt.width() > 0.0) ||
      (imgFmt.hasProperty(QTextFormat::ImageHeight) && imgFmt.height() > 0.0);

  // Track the exact 1-character U+FFFC span via a selection QTextCursor: if the
  // image character is deleted, Qt collapses the selection (hasSelection() becomes
  // false), so adjacent images can never be mutated by mistake.
  QPointer<QTextDocument> trackedDoc(document());
  QTextCursor trackedSpan(document());
  trackedSpan.setPosition(imgCursor.selectionStart());
  trackedSpan.setPosition(imgCursor.selectionEnd(), QTextCursor::KeepAnchor);
  const QString expectedSrc = src;

  auto revalidateImage = [this, trackedDoc, trackedSpan, expectedSrc]() -> QTextCursor {
    auto *doc = document();
    if (!doc || doc != trackedDoc || trackedSpan.isNull() || !trackedSpan.hasSelection()) {
      return QTextCursor();
    }
    if (trackedSpan.selectionEnd() - trackedSpan.selectionStart() != 1) {
      return QTextCursor();
    }
    const int pos = trackedSpan.selectionStart();
    if (pos < 0 || pos >= doc->characterCount() - 1 ||
        doc->characterAt(pos) != QChar::ObjectReplacementCharacter) {
      return QTextCursor();
    }
    QTextCursor c(doc);
    c.setPosition(pos);
    c.setPosition(pos + 1, QTextCursor::KeepAnchor);
    if (!c.charFormat().isImageFormat() || c.charFormat().toImageFormat().name() != expectedSrc) {
      return QTextCursor();
    }
    return c;
  };

  const QList<QAction *> existing = p_menu->actions();
  QAction *firstAct = existing.isEmpty() ? nullptr : existing.first();

  auto *copyImg = new QAction(tr("Copy Ima&ge"), p_menu);
  copyImg->setObjectName(QStringLiteral("CopyImage"));
  copyImg->setEnabled(!resolvedImg.isNull());
  connect(copyImg, &QAction::triggered, this, [resolvedImg]() {
    if (!resolvedImg.isNull()) {
      if (auto *cb = QApplication::clipboard()) {
        cb->setImage(resolvedImg);
      }
    }
  });
  p_menu->insertAction(firstAct, copyImg);

  auto *copyAddr = new QAction(tr("Copy Image Address"), p_menu);
  copyAddr->setObjectName(QStringLiteral("CopyImageAddress"));
  copyAddr->setEnabled(!src.isEmpty());
  connect(copyAddr, &QAction::triggered, this, [src]() {
    if (auto *cb = QApplication::clipboard()) {
      cb->setText(src);
    }
  });
  p_menu->insertAction(firstAct, copyAddr);

  auto *resizeAct = new QAction(tr("Resize Image"), p_menu);
  resizeAct->setObjectName(QStringLiteral("ResizeImage"));
  resizeAct->setEnabled(writable);
  connect(resizeAct, &QAction::triggered, this, [this, revalidateImage, resolvedImg]() {
    if (isReadOnly()) {
      return;
    }
    QTextCursor cur = revalidateImage();
    if (cur.isNull()) {
      return;
    }
    const QTextImageFormat fmt = cur.charFormat().toImageFormat();
    const QSizeF logical = RichTextImageHandler::unclampedLogicalSize(fmt, resolvedImg);
    const int initW = qBound(1, qRound(logical.width()), 10000);
    const int initH = qBound(1, qRound(logical.height()), 10000);
    const qreal aspect = (logical.height() > 0.0) ? (logical.width() / logical.height()) : 1.0;

    // Heap-allocated modal dialog with WA_DeleteOnClose + QPointer guard on both
    // dialog and editor so host-triggered editor destruction during the nested
    // event loop cannot double-delete a stack child or dereference freed `this`.
    QPointer<VRichTextEditor> selfGuard(this);
    QPointer<QDialog> dlg(new QDialog(this));
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    dlg->setObjectName(QStringLiteral("vteRichTextResizeImageDialog"));
    dlg->setWindowTitle(tr("Resize Image"));
    auto *form = new QFormLayout(dlg);
    auto *wSpin = new QSpinBox(dlg);
    wSpin->setObjectName(QStringLiteral("WidthSpinBox"));
    wSpin->setRange(1, 10000);
    wSpin->setSuffix(QStringLiteral(" px"));
    wSpin->setValue(initW);
    auto *hSpin = new QSpinBox(dlg);
    hSpin->setObjectName(QStringLiteral("HeightSpinBox"));
    hSpin->setRange(1, 10000);
    hSpin->setSuffix(QStringLiteral(" px"));
    hSpin->setValue(initH);
    auto *lockAspect = new QCheckBox(tr("Keep aspect ratio"), dlg);
    lockAspect->setObjectName(QStringLiteral("KeepAspectCheckBox"));
    lockAspect->setChecked(true);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, dlg);
    buttons->setObjectName(QStringLiteral("ResizeDialogButtons"));

    form->addRow(tr("Width:"), wSpin);
    form->addRow(tr("Height:"), hSpin);
    form->addRow(lockAspect);
    form->addRow(buttons);

    connect(wSpin, QOverload<int>::of(&QSpinBox::valueChanged), dlg,
            [hSpin, lockAspect, aspect](int p_w) {
              if (lockAspect->isChecked() && aspect > 0.0) {
                const QSignalBlocker blocker(hSpin);
                hSpin->setValue(qBound(1, qRound(p_w / aspect), 10000));
              }
            });
    connect(hSpin, QOverload<int>::of(&QSpinBox::valueChanged), dlg,
            [wSpin, lockAspect, aspect](int p_h) {
              if (lockAspect->isChecked() && aspect > 0.0) {
                const QSignalBlocker blocker(wSpin);
                wSpin->setValue(qBound(1, qRound(p_h * aspect), 10000));
              }
            });
    connect(buttons, &QDialogButtonBox::accepted, dlg, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, dlg, &QDialog::reject);

    int chosenW = initW;
    int chosenH = initH;
    connect(dlg, &QDialog::accepted, dlg, [&chosenW, &chosenH, wSpin, hSpin]() {
      chosenW = wSpin->value();
      chosenH = hSpin->value();
    });

    const int rc = dlg->exec();
    if (!selfGuard || rc != QDialog::Accepted || isReadOnly()) {
      return;
    }
    QTextCursor target = revalidateImage();
    if (target.isNull()) {
      return;
    }
    QTextImageFormat updated = target.charFormat().toImageFormat();
    updated.setWidth(chosenW);
    updated.setHeight(chosenH);
    target.beginEditBlock();
    target.setCharFormat(updated);
    target.endEditBlock();
    scheduleFormatStateUpdate();
  });
  p_menu->insertAction(firstAct, resizeAct);

  auto *resetSizeAct = new QAction(tr("Reset Image Size"), p_menu);
  resetSizeAct->setObjectName(QStringLiteral("ResetImageSize"));
  resetSizeAct->setEnabled(writable && hasExplicitSize);
  connect(resetSizeAct, &QAction::triggered, this, [this, revalidateImage]() {
    if (isReadOnly()) {
      return;
    }
    QTextCursor target = revalidateImage();
    if (target.isNull()) {
      return;
    }
    QTextImageFormat updated = target.charFormat().toImageFormat();
    updated.clearProperty(QTextFormat::ImageWidth);
    updated.clearProperty(QTextFormat::ImageHeight);
    target.beginEditBlock();
    target.setCharFormat(updated);
    target.endEditBlock();
    scheduleFormatStateUpdate();
  });
  p_menu->insertAction(firstAct, resetSizeAct);

  auto *delImg = new QAction(tr("Delete Image"), p_menu);
  delImg->setObjectName(QStringLiteral("DeleteImage"));
  delImg->setEnabled(writable);
  connect(delImg, &QAction::triggered, this, [this, revalidateImage]() {
    if (isReadOnly()) {
      return;
    }
    QTextCursor target = revalidateImage();
    if (target.isNull()) {
      return;
    }
    target.beginEditBlock();
    target.removeSelectedText();
    target.endEditBlock();
    m_textEdit->setTextCursor(target);
    scheduleFormatStateUpdate();
  });
  p_menu->insertAction(firstAct, delImg);

  if (firstAct) {
    p_menu->insertSeparator(firstAct);
  }
  return true;
}

void VRichTextEditor::relayoutImages() {
  if (!m_imageHandler || !m_imageHandler->hasImages()) {
    return;
  }
  auto *doc = document();
  if (!doc) {
    return;
  }
  bool anyImage = false;
  for (QTextBlock b = doc->firstBlock(); b.isValid(); b = b.next()) {
    if (b.text().contains(QChar::ObjectReplacementCharacter)) {
      anyImage = true;
      if (auto *bl = b.layout()) {
        bl->clearLayout();
      }
      doc->markContentsDirty(b.position(), b.length());
    }
  }
  if (!anyImage) {
    m_imageHandler->resetHasImages();
  } else {
    m_textEdit->viewport()->update();
  }
}

void VRichTextEditor::openLink(const QString &p_url) { Q_UNUSED(p_url); }

bool VRichTextEditor::prependLinkMenu(QContextMenuEvent *p_event, QMenu *p_menu) {
  if (!p_event || !p_menu || !m_textEdit) {
    return false;
  }
  const bool isKeyboard = (p_event->reason() == QContextMenuEvent::Keyboard);
  const QPoint clickPos = p_event->pos();
  const QString url = isKeyboard ? linkAtCursor() : m_textEdit->anchorAt(clickPos);
  if (url.isEmpty()) {
    return false;
  }

  const QList<QAction *> existing = p_menu->actions();
  QAction *firstAct = existing.isEmpty() ? nullptr : existing.first();

  auto *openAct = new QAction(tr("Open Link"), p_menu);
  openAct->setObjectName(QStringLiteral("OpenLink"));
  connect(openAct, &QAction::triggered, this, [this, url]() {
    openLink(url);
    emit linkActivated(url);
  });

  auto *copyAct = new QAction(tr("Copy Link"), p_menu);
  copyAct->setObjectName(QStringLiteral("CopyLink"));
  connect(copyAct, &QAction::triggered, this, [url]() {
    if (auto *cb = QApplication::clipboard()) {
      cb->setText(url);
    }
  });

  p_menu->insertAction(firstAct, openAct);
  p_menu->insertAction(firstAct, copyAct);
  if (!isReadOnly()) {
    auto *removeAct = new QAction(tr("Remove Link"), p_menu);
    removeAct->setObjectName(QStringLiteral("RemoveLink"));
    connect(removeAct, &QAction::triggered, this, [this, isKeyboard, clickPos, url]() {
      if (isReadOnly() || !m_textEdit) {
        return;
      }
      QTextCursor c =
          isKeyboard ? m_textEdit->textCursor() : m_textEdit->cursorForPosition(clickPos);
      if (c.isNull()) {
        return;
      }
      const QTextBlock blk = c.block();
      const int pos = c.position();
      int bestStart = -1;
      int bestEnd = -1;
      for (auto it = blk.begin(); !it.atEnd(); ++it) {
        const QTextFragment frag = it.fragment();
        if (!frag.isValid()) {
          continue;
        }
        const int fStart = frag.position();
        const int fEnd = fStart + frag.length();
        if (pos < fStart || pos > fEnd) {
          continue;
        }
        const QTextCharFormat fmt = frag.charFormat();
        if (!fmt.isAnchor() || fmt.anchorHref() != url) {
          continue;
        }
        bestStart = fStart;
        bestEnd = fEnd;
        auto prevIt = it;
        while (prevIt != blk.begin()) {
          --prevIt;
          const QTextFragment pf = prevIt.fragment();
          if (pf.isValid() && pf.charFormat().isAnchor() && pf.charFormat().anchorHref() == url &&
              pf.position() + pf.length() == bestStart) {
            bestStart = pf.position();
          } else {
            break;
          }
        }
        auto nextIt = it;
        ++nextIt;
        while (!nextIt.atEnd()) {
          const QTextFragment nf = nextIt.fragment();
          if (nf.isValid() && nf.charFormat().isAnchor() && nf.charFormat().anchorHref() == url &&
              nf.position() == bestEnd) {
            bestEnd = nf.position() + nf.length();
            ++nextIt;
          } else {
            break;
          }
        }
        break;
      }
      if (bestStart >= 0 && bestEnd > bestStart) {
        c.setPosition(bestStart);
        c.setPosition(bestEnd, QTextCursor::KeepAnchor);
        m_textEdit->setTextCursor(c);
        removeLink();
        QTextCursor collapsed(m_textEdit->document());
        collapsed.setPosition(qBound(bestStart, pos, bestEnd));
        m_textEdit->setTextCursor(collapsed);
        QTextCharFormat curFmt = m_textEdit->currentCharFormat();
        RichTextFormatOps::stripLinkFormatting(curFmt, m_config->m_theme.data());
        m_textEdit->setCurrentCharFormat(curFmt);
        scheduleFormatStateUpdate();
      }
    });
    p_menu->insertAction(firstAct, removeAct);
  }
  if (firstAct) {
    p_menu->insertSeparator(firstAct);
  }
  return true;
}

void VRichTextEditor::enableInternalContextMenu() {
  connect(m_textEdit, &vte::VTextEdit::contextMenuEventRequested, this,
          [this](QContextMenuEvent *p_event, bool *p_handled, QScopedPointer<QMenu> *p_menu) {
            *p_handled = true;
            prepareTableContextMenuCursor(p_event);
            p_menu->reset(m_textEdit->createStandardContextMenu(p_event->pos()));
            prependTableMenu(p_event, p_menu->data());
            prependImageMenu(p_event, p_menu->data());
            prependLinkMenu(p_event, p_menu->data());
            appendSpellCheckMenu(p_event, p_menu->data());
          });
}

// Rich-text inline formatting.
void VRichTextEditor::toggleBold() {
  RichTextFormatOps::toggleBold(m_textEdit);
  scheduleFormatStateUpdate();
}

void VRichTextEditor::toggleItalic() {
  RichTextFormatOps::toggleItalic(m_textEdit);
  scheduleFormatStateUpdate();
}

void VRichTextEditor::toggleUnderline() {
  RichTextFormatOps::toggleUnderline(m_textEdit);
  scheduleFormatStateUpdate();
}

void VRichTextEditor::toggleStrikethrough() {
  RichTextFormatOps::toggleStrikethrough(m_textEdit);
  scheduleFormatStateUpdate();
}

void VRichTextEditor::toggleInlineCode() {
  RichTextFormatOps::toggleInlineCode(m_textEdit, m_config->m_theme.data());
  if (m_highlighter) {
    m_highlighter->rehighlightBlock(m_textEdit->textCursor().block());
  }
  scheduleFormatStateUpdate();
}

void VRichTextEditor::setTextColor(const QColor &p_color) {
  RichTextFormatOps::setTextColor(m_textEdit, p_color);
  scheduleFormatStateUpdate();
}

void VRichTextEditor::setBackgroundColor(const QColor &p_color) {
  RichTextFormatOps::setBackgroundColor(m_textEdit, p_color);
  scheduleFormatStateUpdate();
}

void VRichTextEditor::setFontFamily(const QString &p_family) {
  RichTextFormatOps::setFontFamily(m_textEdit, p_family);
  scheduleFormatStateUpdate();
}

void VRichTextEditor::setFontPointSize(qreal p_pointSize) {
  RichTextFormatOps::setFontPointSize(m_textEdit, p_pointSize);
  scheduleFormatStateUpdate();
}

void VRichTextEditor::mergeCharFormat(const QTextCharFormat &p_format) {
  RichTextFormatOps::mergeCharFormat(m_textEdit, p_format);
  scheduleFormatStateUpdate();
}

void VRichTextEditor::clearFormatting() {
  m_normalizingCodeBlockMargins = true;
  m_undoCommandJustAdded = false;
  RichTextFormatOps::clearFormatting(m_textEdit, m_config->m_theme.data());
  m_normalizingCodeBlockMargins = false;
  if (m_highlighter) {
    m_highlighter->invalidateCodeGroups();
  }
  updateCodeBlockLanguageSelector();
  scheduleFormatStateUpdate();
}

// Rich-text block formatting.
void VRichTextEditor::setHeadingLevel(int p_level) {
  RichTextFormatOps::setHeadingLevel(m_textEdit, p_level);
  scheduleFormatStateUpdate();
}

void VRichTextEditor::setAlignment(Qt::Alignment p_alignment) {
  RichTextFormatOps::setAlignment(m_textEdit, p_alignment);
  scheduleFormatStateUpdate();
}

void VRichTextEditor::toggleBulletList() {
  RichTextFormatOps::toggleList(m_textEdit, QTextListFormat::ListDisc);
  scheduleFormatStateUpdate();
}

void VRichTextEditor::toggleNumberedList() {
  RichTextFormatOps::toggleList(m_textEdit, QTextListFormat::ListDecimal);
  scheduleFormatStateUpdate();
}

void VRichTextEditor::toggleTaskList() {
  RichTextFormatOps::toggleTaskList(m_textEdit, false);
  scheduleFormatStateUpdate();
}

void VRichTextEditor::toggleCheckedTaskList() {
  RichTextFormatOps::toggleTaskList(m_textEdit, true);
  scheduleFormatStateUpdate();
}

void VRichTextEditor::indentBlock() {
  RichTextFormatOps::indentBlock(m_textEdit);
  scheduleFormatStateUpdate();
}

void VRichTextEditor::outdentBlock() {
  RichTextFormatOps::outdentBlock(m_textEdit);
  scheduleFormatStateUpdate();
}

void VRichTextEditor::toggleBlockquote() {
  RichTextFormatOps::toggleBlockquote(m_textEdit, m_config->m_theme.data());
  scheduleFormatStateUpdate();
}

void VRichTextEditor::insertHorizontalRule() {
  RichTextFormatOps::insertHorizontalRule(m_textEdit);
  scheduleFormatStateUpdate();
}

// Code blocks.
void VRichTextEditor::toggleCodeBlock(const QString &p_language) {
  m_normalizingCodeBlockMargins = true;
  m_undoCommandJustAdded = false;
  RichTextFormatOps::toggleCodeBlock(m_textEdit, p_language, m_config->m_theme.data(),
                                     m_config->m_codeBlockLineWrapEnabled);
  m_normalizingCodeBlockMargins = false;
  if (m_highlighter) {
    m_highlighter->invalidateCodeGroups();
  }
  updateCodeBlockLanguageSelector();
  scheduleFormatStateUpdate();
}

void VRichTextEditor::setCodeBlockLanguage(const QString &p_language) {
  m_normalizingCodeBlockMargins = true;
  m_undoCommandJustAdded = false;
  RichTextFormatOps::setCodeBlockLanguage(m_textEdit, p_language, m_config->m_theme.data());
  m_normalizingCodeBlockMargins = false;
  if (m_highlighter) {
    m_highlighter->invalidateCodeGroups();
  }
  updateCodeBlockLanguageSelector();
  scheduleFormatStateUpdate();
}

// Links.
void VRichTextEditor::insertOrUpdateLink(const QString &p_url, const QString &p_text) {
  RichTextFormatOps::insertOrUpdateLink(m_textEdit, p_url, p_text, m_config->m_theme.data());
  scheduleFormatStateUpdate();
}

void VRichTextEditor::removeLink() {
  RichTextFormatOps::removeLink(m_textEdit, m_config->m_theme.data());
  scheduleFormatStateUpdate();
}

QString VRichTextEditor::linkAtCursor() const {
  return RichTextFormatOps::linkAtCursor(m_textEdit);
}

// Images.
void VRichTextEditor::insertImage(const QString &p_src, const QString &p_alt, int p_width,
                                  int p_height) {
  RichTextFormatOps::insertImage(m_textEdit, p_src, p_alt, p_width, p_height);
  scheduleFormatStateUpdate();
}

bool VRichTextEditor::resizeImageAtCursor(int p_width, int p_height) {
  const bool ok = RichTextFormatOps::resizeImageAtCursor(m_textEdit, p_width, p_height);
  if (ok) {
    scheduleFormatStateUpdate();
  }
  return ok;
}

RichTextImageInfo VRichTextEditor::imageAtCursor() const {
  return RichTextFormatOps::imageAtCursor(m_textEdit);
}

// Tables.
void VRichTextEditor::insertTable(int p_rows, int p_cols) {
  RichTextFormatOps::insertTable(m_textEdit, p_rows, p_cols);
  scheduleFormatStateUpdate();
}

void VRichTextEditor::insertTableRow(bool p_after) {
  RichTextFormatOps::insertTableRow(m_textEdit, p_after);
  scheduleFormatStateUpdate();
}

void VRichTextEditor::removeTableRow() {
  RichTextFormatOps::removeTableRow(m_textEdit);
  scheduleFormatStateUpdate();
}

void VRichTextEditor::moveTableRow(int p_delta) {
  RichTextFormatOps::moveTableRow(m_textEdit, p_delta);
  scheduleFormatStateUpdate();
}

void VRichTextEditor::insertTableColumn(bool p_after) {
  RichTextFormatOps::insertTableColumn(m_textEdit, p_after);
  scheduleFormatStateUpdate();
}

void VRichTextEditor::removeTableColumn() {
  RichTextFormatOps::removeTableColumn(m_textEdit);
  scheduleFormatStateUpdate();
}

void VRichTextEditor::moveTableColumn(int p_delta) {
  RichTextFormatOps::moveTableColumn(m_textEdit, p_delta);
  scheduleFormatStateUpdate();
}

void VRichTextEditor::copyTableRows() { RichTextFormatOps::copyTableRows(m_textEdit); }

void VRichTextEditor::cutTableRows() {
  RichTextFormatOps::cutTableRows(m_textEdit);
  scheduleFormatStateUpdate();
}

void VRichTextEditor::pasteTableRows(bool p_after) {
  RichTextFormatOps::pasteTableRows(m_textEdit, p_after, m_config->m_theme.data());
  scheduleFormatStateUpdate();
}

bool VRichTextEditor::canPasteTableRows() const {
  if (!m_textEdit || isReadOnly()) {
    return false;
  }
  const QTextCursor cursor = m_textEdit->textCursor();
  const QTextTable *table = cursor.currentTable();
  if (!table) {
    return false;
  }
  const QTextTableCell cell = table->cellAt(cursor);
  if (!cell.isValid()) {
    return false;
  }
  return RichTextFormatOps::canPasteTableRowsAt(table, cell.row() + cell.rowSpan()) ||
         RichTextFormatOps::canPasteTableRowsAt(table, cell.row());
}

void VRichTextEditor::copyTableColumns() { RichTextFormatOps::copyTableColumns(m_textEdit); }

void VRichTextEditor::cutTableColumns() {
  RichTextFormatOps::cutTableColumns(m_textEdit);
  scheduleFormatStateUpdate();
}

void VRichTextEditor::pasteTableColumns(bool p_after) {
  RichTextFormatOps::pasteTableColumns(m_textEdit, p_after, m_config->m_theme.data());
  scheduleFormatStateUpdate();
}

bool VRichTextEditor::canPasteTableColumns() const {
  if (!m_textEdit || isReadOnly()) {
    return false;
  }
  const QTextCursor cursor = m_textEdit->textCursor();
  const QTextTable *table = cursor.currentTable();
  if (!table) {
    return false;
  }
  const QTextTableCell cell = table->cellAt(cursor);
  if (!cell.isValid()) {
    return false;
  }
  return RichTextFormatOps::canPasteTableColumnsAt(table, cell.column() + cell.columnSpan()) ||
         RichTextFormatOps::canPasteTableColumnsAt(table, cell.column());
}

void VRichTextEditor::resizeTable(int p_rows, int p_cols) {
  RichTextFormatOps::resizeTable(m_textEdit, p_rows, p_cols);
  scheduleFormatStateUpdate();
}

void VRichTextEditor::promptResizeTable(int p_clickedRow, int p_clickedCol) {
  if (!m_textEdit || isReadOnly()) {
    return;
  }
  QPointer<QTextTable> table(m_textEdit->textCursor().currentTable());
  if (!table || !document()) {
    return;
  }

  constexpr int c_maxTableRows = 1000;
  constexpr int c_maxTableCols = 200;
  constexpr qint64 c_maxTableCells = 10000;

  const int currentRows = table->rows();
  const int currentCols = table->columns();
  const int preRevision = document()->revision();
  const int maxRows = qMax(c_maxTableRows, currentRows);
  const int maxCols = qMax(c_maxTableCols, currentCols);
  const qint64 effectiveMaxCells = qMax(c_maxTableCells, qint64(currentRows) * qint64(currentCols));

  QPointer<VRichTextEditor> selfGuard(this);
  QPointer<QDialog> dlg(new QDialog(this));
  dlg->setAttribute(Qt::WA_DeleteOnClose);
  dlg->setObjectName(QStringLiteral("RichTextResizeTableDialog"));
  dlg->setWindowTitle(tr("Resize Table"));

  auto *form = new QFormLayout(dlg);
  auto *rowSpin = new QSpinBox(dlg);
  rowSpin->setObjectName(QStringLiteral("RowCountSpinBox"));
  rowSpin->setRange(1, maxRows);
  rowSpin->setValue(currentRows);

  auto *colSpin = new QSpinBox(dlg);
  colSpin->setObjectName(QStringLiteral("ColumnCountSpinBox"));
  colSpin->setRange(1, maxCols);
  colSpin->setValue(currentCols);

  auto *limitLabel = new QLabel(dlg);
  limitLabel->setObjectName(QStringLiteral("ResizeLimitLabel"));
  limitLabel->setVisible(false);

  auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, dlg);
  buttons->setObjectName(QStringLiteral("ResizeDialogButtons"));

  form->addRow(tr("Rows:"), rowSpin);
  form->addRow(tr("Columns:"), colSpin);
  form->addRow(limitLabel);
  form->addRow(buttons);

  auto updateValidity = [rowSpin, colSpin, limitLabel, buttons, effectiveMaxCells]() {
    const qint64 cells = qint64(rowSpin->value()) * qint64(colSpin->value());
    const bool ok = cells <= effectiveMaxCells;
    if (QPushButton *okButton = buttons->button(QDialogButtonBox::Ok)) {
      okButton->setEnabled(ok);
    }
    if (ok) {
      limitLabel->setVisible(false);
    } else {
      limitLabel->setText(tr("Maximum %1 cells allowed").arg(effectiveMaxCells));
      limitLabel->setVisible(true);
    }
  };
  updateValidity();

  connect(rowSpin, QOverload<int>::of(&QSpinBox::valueChanged), dlg,
          [updateValidity](int) { updateValidity(); });
  connect(colSpin, QOverload<int>::of(&QSpinBox::valueChanged), dlg,
          [updateValidity](int) { updateValidity(); });
  connect(buttons, &QDialogButtonBox::accepted, dlg, &QDialog::accept);
  connect(buttons, &QDialogButtonBox::rejected, dlg, &QDialog::reject);

  int chosenRows = currentRows;
  int chosenCols = currentCols;
  connect(dlg, &QDialog::accepted, dlg, [&chosenRows, &chosenCols, rowSpin, colSpin]() {
    chosenRows = rowSpin->value();
    chosenCols = colSpin->value();
  });

  const int rc = dlg->exec();
  if (!selfGuard || rc != QDialog::Accepted || isReadOnly() || !table || !document() ||
      document()->revision() != preRevision || table->rows() != currentRows ||
      table->columns() != currentCols) {
    return;
  }
  if (chosenRows < 1 || chosenCols < 1 ||
      qint64(chosenRows) * qint64(chosenCols) > effectiveMaxCells) {
    return;
  }
  const int r = qBound(0, p_clickedRow, table->rows() - 1);
  const int c = qBound(0, p_clickedCol, table->columns() - 1);
  m_textEdit->setTextCursor(table->cellAt(r, c).firstCursorPosition());
  resizeTable(chosenRows, chosenCols);
}

void VRichTextEditor::mergeTableCells() {
  RichTextFormatOps::mergeTableCells(m_textEdit);
  scheduleFormatStateUpdate();
}

void VRichTextEditor::handleUndoCommandAdded() {
  if (!m_normalizingCodeBlockMargins) {
    m_undoCommandJustAdded = true;
  }
}

void VRichTextEditor::handleContentsChange(int p_position, int p_charsRemoved, int p_charsAdded) {
  const bool fromNewCommand = m_undoCommandJustAdded;
  m_undoCommandJustAdded = false;

  auto *doc = document();
  if (m_normalizingCodeBlockMargins || !doc || doc->characterCount() <= 0) {
    if (m_document) {
      m_document->observeHistory();
    }
    return;
  }
  if (p_charsRemoved == 0 && p_charsAdded == 0) {
    if (m_document) {
      m_document->observeHistory();
    }
    return;
  }

  const bool isReplay = m_document && m_document->isHistoryReplay(fromNewCommand);

  // Qt emits undoCommandAdded BEFORE contentsChange for newly pushed commands,
  // and does NOT emit undoCommandAdded during undo()/redo() replay. Skip
  // normalization on undo/redo so recorded formats are restored verbatim and
  // the Redo stack is never discarded after a theme switch.
  if (!doc->isUndoRedoEnabled() || fromNewCommand) {
    const int maxPos = doc->characterCount() - 1;
    const int startBlock = doc->findBlock(qBound(0, p_position, maxPos)).blockNumber();
    const int endBlock =
        doc->findBlock(qBound(0, p_position + qMax(p_charsAdded, 0), maxPos)).blockNumber();

    m_normalizingCodeBlockMargins = true;
    RichTextFormatOps::normalizeCodeBlockMargins(
        doc, startBlock, endBlock, m_config->m_theme.data(), doc->isUndoRedoEnabled());
    m_normalizingCodeBlockMargins = false;
  }

  if (m_document) {
    m_document->observeHistory();
  }

  if (!isReplay && !isReadOnly() && p_charsRemoved > 0 && p_charsAdded == 0 && m_document) {
    const auto &snap = m_document->lineStartFormatSnapshot();
    if (snap.m_valid && p_position == snap.m_lineStartPosition &&
        p_charsRemoved <= snap.m_lineTextLength) {
      const QTextCursor cursor = m_textEdit->textCursor();
      if (!cursor.hasSelection() && cursor.position() == p_position) {
        const QTextBlock block = cursor.block();
        const bool atLogicalLineStart =
            block.isValid() && !isCodeBlockFormat(block.blockFormat()) &&
            (block.position() == p_position ||
             (p_position > block.position() &&
              doc->characterAt(p_position - 1) == QChar::LineSeparator));
        if (atLogicalLineStart && m_textEdit->currentCharFormat() != snap.m_charFormat) {
          m_textEdit->setCurrentCharFormat(snap.m_charFormat);
          scheduleFormatStateUpdate();
        }
      }
    }
  }
}

void VRichTextEditor::splitTableCell() {
  RichTextFormatOps::splitTableCell(m_textEdit);
  scheduleFormatStateUpdate();
}

void VRichTextEditor::deleteTable() {
  RichTextFormatOps::deleteTable(m_textEdit);
  scheduleFormatStateUpdate();
}

bool VRichTextEditor::isInTable() const { return RichTextFormatOps::isInTable(m_textEdit); }

RichTextFormatState VRichTextEditor::formatState() const {
  return RichTextFormatOps::formatState(m_textEdit);
}

void VRichTextEditor::scheduleFormatStateUpdate() {
  if (m_formatStateTimer && !m_formatStateTimer->isActive()) {
    m_formatStateTimer->start();
  }
}

void VRichTextEditor::emitFormatStateIfChanged() {
  const RichTextFormatState current = formatState();
  if (current != m_lastFormatState) {
    m_lastFormatState = current;
    emit formatStateChanged();
  }
}

void VRichTextEditor::updateHoveredLink(const QPoint &p_viewportPos) {
  const QString anchor = m_textEdit->anchorAt(p_viewportPos);
  if (anchor != m_hoveredLink) {
    m_hoveredLink = anchor;
    emit linkHovered(m_hoveredLink);
  }
  const bool activatable =
      !anchor.isEmpty() &&
      (isReadOnly() || (QApplication::keyboardModifiers() & Qt::ControlModifier));
  m_textEdit->viewport()->setCursor(activatable ? Qt::PointingHandCursor : Qt::IBeamCursor);
}

bool VRichTextEditor::eventFilter(QObject *p_obj, QEvent *p_event) {
  if (p_obj == m_textEdit && m_resizingImage) {
    if (p_event->type() == QEvent::ShortcutOverride) {
      auto *ke = static_cast<QKeyEvent *>(p_event);
      if (ke->key() == Qt::Key_Escape) {
        // Accept ShortcutOverride before ViInputMode::stealShortcut() sees it so
        // Vi's m_nextKeyPressIsOverriddenShortcut bookkeeping stays consistent.
        ke->accept();
        return true;
      }
    } else if (p_event->type() == QEvent::KeyPress) {
      auto *ke = static_cast<QKeyEvent *>(p_event);
      if (ke->key() == Qt::Key_Escape) {
        cancelImageResize();
        ke->accept();
        return true;
      }
    } else if (p_event->type() == QEvent::FocusOut) {
      cancelImageResize();
    }
  }
  if (p_obj == m_textEdit &&
      (p_event->type() == QEvent::KeyPress || p_event->type() == QEvent::KeyRelease)) {
    auto *ke = static_cast<QKeyEvent *>(p_event);
    if (ke->key() == Qt::Key_Control && m_pointerInsideViewport && !m_resizingImage) {
      updateHoveredLink(m_lastHoverViewportPos);
      updateHoveredImage(m_lastHoverViewportPos);
    }
  }
  if (p_obj == m_textEdit && p_event->type() == QEvent::KeyPress) {
    auto *ke = static_cast<QKeyEvent *>(p_event);
    const int key = ke->key();
    const Qt::KeyboardModifiers mods = ke->modifiers();
    if ((key == Qt::Key_Tab || key == Qt::Key_Backtab) && !mods.testFlag(Qt::ControlModifier) &&
        !mods.testFlag(Qt::AltModifier) && !mods.testFlag(Qt::MetaModifier)) {
      QTextCursor cursor = m_textEdit->textCursor();
      QTextTable *table = cursor.currentTable();
      if (table) {
        const bool forward = (key == Qt::Key_Tab) && !mods.testFlag(Qt::ShiftModifier);
        if (cursor.hasSelection()) {
          cursor.setPosition(forward ? cursor.selectionEnd() : cursor.selectionStart());
        }
        if (cursor.movePosition(forward ? QTextCursor::NextCell : QTextCursor::PreviousCell)) {
          m_textEdit->setTextCursor(cursor);
          m_textEdit->ensureCursorVisible();
        } else if (forward && !isReadOnly()) {
          // Tab from the last cell appends a new row and moves to its first cell.
          const int newRow = table->rows();
          cursor.beginEditBlock();
          table->insertRows(newRow, 1);
          cursor.endEditBlock();
          const QTextTableCell firstNew = table->cellAt(newRow, 0);
          if (firstNew.isValid()) {
            m_textEdit->setTextCursor(firstNew.firstCursorPosition());
            m_textEdit->ensureCursorVisible();
          }
          scheduleFormatStateUpdate();
        }
        ke->accept();
        return true;
      }
    }
  }
  if (m_codeBlockToolbar && (p_obj == m_codeBlockToolbar || p_obj == m_codeBlockLangCombo ||
                             (m_codeBlockLangCombo && p_obj == m_codeBlockLangCombo->lineEdit()) ||
                             (m_codeBlockLangCombo && p_obj == m_codeBlockLangCombo->view()) ||
                             p_obj == m_codeBlockCopyBtn || p_obj == m_codeBlockCollapseBtn)) {
    switch (p_event->type()) {
    case QEvent::Enter:
      m_pointerInsideLangCombo = true;
      break;
    case QEvent::Leave:
      // Check whether the pointer is still inside another child of the toolbar.
      if (m_codeBlockToolbar->isVisible() &&
          m_codeBlockToolbar->rect().contains(m_codeBlockToolbar->mapFromGlobal(QCursor::pos()))) {
        m_pointerInsideLangCombo = true;
      } else {
        m_pointerInsideLangCombo = false;
        if (!m_pointerInsideViewport && !isCodeBlockSelectorInteracting()) {
          m_hasHoveredCodeBlock = false;
          m_hoveredCodeBlockNum = -1;
          updateCodeBlockLanguageSelector();
        }
      }
      break;
    case QEvent::Hide:
      // Closing the combobox popup or hiding the toolbar often skips QEvent::Leave;
      // clear m_pointerInsideLangCombo immediately so it can never get stuck true.
      if (p_obj == m_codeBlockToolbar ||
          (m_codeBlockLangCombo && p_obj == m_codeBlockLangCombo->view())) {
        m_pointerInsideLangCombo = false;
      }
      Q_FALLTHROUGH();
    case QEvent::FocusOut:
      QTimer::singleShot(0, this, [this]() {
        if (!isCodeBlockSelectorInteracting()) {
          if (m_pointerInsideViewport) {
            updateHoveredCodeBlock(m_lastHoverViewportPos);
          } else {
            m_hasHoveredCodeBlock = false;
            m_hoveredCodeBlockNum = -1;
          }
        }
        updateCodeBlockLanguageSelector();
      });
      break;
    default:
      break;
    }
    return QWidget::eventFilter(p_obj, p_event);
  }
  if (p_obj == m_textEdit->viewport()) {
    switch (p_event->type()) {
    case QEvent::MouseMove: {
      auto *me = static_cast<QMouseEvent *>(p_event);
      const QPoint pos = me->position().toPoint();
      if (m_resizingImage) {
        const QPoint delta = pos - m_resizeStartVpPos;
        const qreal startW = qMax(1.0, m_resizeStartSize.width());
        const qreal startH = qMax(1.0, m_resizeStartSize.height());
        qreal newW = startW;
        qreal newH = startH;
        if (me->modifiers().testFlag(Qt::ShiftModifier)) {
          // Shift unlocks aspect ratio for free width/height resizing.
          newW = qBound(c_imageMinDim, startW + delta.x(), c_imageMaxDim);
          newH = qBound(c_imageMinDim, startH + delta.y(), c_imageMaxDim);
        } else {
          // Locked aspect ratio: clamp a single scale factor against both width & height
          // bounds so aspect ratio never distorts at min/max edges.
          const qreal minScale = qMax(c_imageMinDim / startW, c_imageMinDim / startH);
          const qreal maxScale = qMin(c_imageMaxDim / startW, c_imageMaxDim / startH);
          if (minScale <= maxScale) {
            const qreal scale = qBound(minScale, (startW + delta.x()) / startW, maxScale);
            newW = startW * scale;
            newH = startH * scale;
          } else {
            // Infeasible bounds (e.g. extreme aspect ratio already exceeding maxDim):
            // retain m_resizeStartSize unchanged without applying distorting clamps.
            newW = m_resizeStartSize.width();
            newH = m_resizeStartSize.height();
          }
        }
        m_resizePreviewSize = QSizeF(newW, newH);
        m_textEdit->viewport()->update();
        me->accept();
        return true;
      }
      m_pointerInsideViewport = true;
      m_pointerInsideLangCombo = false;
      m_lastHoverViewportPos = pos;
      updateHoveredLink(pos);
      if (!isCodeBlockSelectorInteracting()) {
        updateHoveredCodeBlock(pos);
      }
      updateHoveredImage(pos);
      break;
    }
    case QEvent::Leave: {
      m_pointerInsideViewport = false;
      if (!m_hoveredLink.isEmpty()) {
        m_hoveredLink.clear();
        emit linkHovered(QString());
      }
      if (!m_resizingImage) {
        m_textEdit->viewport()->setCursor(Qt::IBeamCursor);
        if (!m_hoveredImageSpan.isNull()) {
          m_hoveredImageSpan = QTextCursor();
          m_hoveredImageSrc.clear();
          m_textEdit->viewport()->update();
        }
      }
      if (!isCodeBlockSelectorInteracting()) {
        m_hasHoveredCodeBlock = false;
        m_hoveredCodeBlockNum = -1;
        updateCodeBlockLanguageSelector();
      }
      break;
    }
    case QEvent::MouseButtonPress: {
      auto *me = static_cast<QMouseEvent *>(p_event);
      m_pointerInsideLangCombo = false;
      if (me->button() == Qt::LeftButton && !isReadOnly() &&
          !me->modifiers().testFlag(Qt::ControlModifier) && !m_hoveredImageSpan.isNull()) {
        const QPoint pos = me->position().toPoint();
        const QTextCursor cur = revalidateTrackedImage(m_hoveredImageSpan, m_hoveredImageSrc);
        if (!cur.isNull()) {
          const QRectF imgRect = imageViewportRect(cur.selectionStart(), cur.charFormat());
          if (!imgRect.isEmpty() && imageResizeHandleHitRect(imgRect).contains(QPointF(pos))) {
            m_resizingImage = true;
            m_resizeImageSpan = cur;
            m_resizeImageSrc = m_hoveredImageSrc;
            m_resizeStartVpPos = pos;
            m_resizeStartSize = imgRect.size();
            m_resizePreviewSize = m_resizeStartSize;
            m_resizeAspect = (m_resizeStartSize.height() > 0.0)
                                 ? (m_resizeStartSize.width() / m_resizeStartSize.height())
                                 : 1.0;
            m_linkPressUrl.clear();
            m_textEdit->viewport()->setCursor(Qt::SizeFDiagCursor);
            m_textEdit->viewport()->update();
            me->accept();
            return true;
          }
        }
      }
      if (me->button() == Qt::LeftButton) {
        m_linkPressPos = me->position().toPoint();
        m_linkPressUrl = m_textEdit->anchorAt(m_linkPressPos);
        m_imagePressPos = m_linkPressPos;
        m_imagePressSpan = findImageAtViewportPos(m_imagePressPos);
        m_imagePressSrc = m_imagePressSpan.isNull()
                              ? QString()
                              : m_imagePressSpan.charFormat().toImageFormat().name();
      } else {
        m_linkPressUrl.clear();
        m_imagePressSpan = QTextCursor();
        m_imagePressSrc.clear();
      }
      break;
    }
    case QEvent::MouseButtonRelease: {
      auto *me = static_cast<QMouseEvent *>(p_event);
      if (me->button() == Qt::LeftButton && m_resizingImage) {
        const QTextCursor targetSpan = m_resizeImageSpan;
        const QString targetSrc = m_resizeImageSrc;
        const int startW = qRound(m_resizeStartSize.width());
        const int startH = qRound(m_resizeStartSize.height());
        const int finalW = qRound(m_resizePreviewSize.width());
        const int finalH = qRound(m_resizePreviewSize.height());
        cancelImageResize();
        if (!isReadOnly() && (finalW != startW || finalH != startH)) {
          QTextCursor target = revalidateTrackedImage(targetSpan, targetSrc);
          if (!target.isNull()) {
            QTextImageFormat updated = target.charFormat().toImageFormat();
            updated.setWidth(finalW);
            updated.setHeight(finalH);
            target.beginEditBlock();
            target.setCharFormat(updated);
            target.endEditBlock();
            scheduleFormatStateUpdate();
          }
        }
        me->accept();
        return true;
      }
      if (me->button() == Qt::LeftButton && !m_imagePressSpan.isNull()) {
        const QPoint relPos = me->position().toPoint();
        const bool clickNoDrag =
            (relPos - m_imagePressPos).manhattanLength() <= QApplication::startDragDistance();
        const QTextCursor pressedSpan = m_imagePressSpan;
        const QString pressedSrc = m_imagePressSrc;
        m_imagePressSpan = QTextCursor();
        m_imagePressSrc.clear();
        if (clickNoDrag && me->modifiers().testFlag(Qt::ControlModifier)) {
          const QTextCursor releaseSpan = findImageAtViewportPos(relPos);
          const QTextCursor validSpan = revalidateTrackedImage(pressedSpan, pressedSrc);
          if (!validSpan.isNull() && !releaseSpan.isNull() &&
              releaseSpan.selectionStart() == validSpan.selectionStart()) {
            m_linkPressUrl.clear();
            const QTextImageFormat fmt = validSpan.charFormat().toImageFormat();
            const QImage img = RichTextImageHandler::resolveImage(document(), fmt);
            if (!img.isNull()) {
              emit imageActivated(img, fmt.name());
              me->accept();
              return true;
            }
          }
        }
      }
      if (me->button() == Qt::LeftButton && !m_linkPressUrl.isEmpty()) {
        const QPoint relPos = me->position().toPoint();
        const bool clickNoDrag =
            (relPos - m_linkPressPos).manhattanLength() <= QApplication::startDragDistance();
        const bool activateGesture = isReadOnly() || (me->modifiers() & Qt::ControlModifier);
        const QString releaseUrl = m_textEdit->anchorAt(relPos);
        const QString urlToOpen = m_linkPressUrl;
        m_linkPressUrl.clear();
        if (clickNoDrag && activateGesture && releaseUrl == urlToOpen) {
          openLink(urlToOpen);
          emit linkActivated(urlToOpen);
          return true;
        }
      }
      break;
    }
    default:
      break;
    }
  }
  return QWidget::eventFilter(p_obj, p_event);
}

void VRichTextEditor::updateInputMethodEnabled() {
  m_textEdit->setInputMethodEnabled(isTextInsertingEditorMode(getEditorMode()));
}

void VRichTextEditor::paintCodeBlockPadding(QPainter &p_painter, const QRect &p_clipRect) const {
  if (!m_textEdit || !m_config || !m_config->m_theme) {
    return;
  }
  const auto &cbStyle = m_config->m_theme->richTextStyle(Theme::CodeBlock);
  const qreal themePadT = cbStyle.m_hasPaddingTop ? cbStyle.m_paddingTop : 0.0;
  const qreal themePadB = cbStyle.m_hasPaddingBottom ? cbStyle.m_paddingBottom : 0.0;
  const qreal themePadL = cbStyle.m_hasPaddingLeft ? cbStyle.m_paddingLeft : 0.0;
  const qreal themePadR = cbStyle.m_hasPaddingRight ? cbStyle.m_paddingRight : 0.0;

  QColor activeThemeCodeBg = cbStyle.backgroundColor();
  if (!activeThemeCodeBg.isValid()) {
    const QColor base = m_themePalette.color(QPalette::Base);
    activeThemeCodeBg = (base.value() > 128) ? QColor(0xF2, 0xF3, 0xF5) : QColor(0x2B, 0x2F, 0x36);
  }
  const bool hasLiveBgOverride =
      m_baseCodeBlockBg.isValid() && activeThemeCodeBg != m_baseCodeBlockBg;

  if (themePadT <= 0.0 && themePadB <= 0.0 && themePadL <= 0.0 && themePadR <= 0.0 &&
      !hasLiveBgOverride) {
    return;
  }
  auto *doc = m_textEdit->document();
  auto *layout = doc ? doc->documentLayout() : nullptr;
  if (!layout) {
    return;
  }

  const auto *hsb = m_textEdit->horizontalScrollBar();
  const qreal xOffset =
      hsb ? (m_textEdit->isRightToLeft() ? (hsb->maximum() - hsb->value()) : hsb->value()) : 0.0;
  const qreal yOffset =
      m_textEdit->verticalScrollBar() ? m_textEdit->verticalScrollBar()->value() : 0.0;
  const qreal clipTop = p_clipRect.top();
  const qreal clipBottom = p_clipRect.bottom();

  auto sameContainer = [](const QTextBlock &a, const QTextBlock &b) {
    if (!a.isValid() || !b.isValid()) {
      return false;
    }
    QTextCursor ca(a);
    QTextCursor cb(b);
    if (ca.currentFrame() != cb.currentFrame()) {
      return false;
    }
    if (QTextTable *t = ca.currentTable()) {
      const auto cellA = t->cellAt(ca);
      const auto cellB = t->cellAt(cb);
      return cellA.row() == cellB.row() && cellA.column() == cellB.column();
    }
    return true;
  };
  auto sameCodeGroup = [&](const QTextBlock &a, const QTextBlock &b) {
    if (!sameContainer(a, b)) {
      return false;
    }
    const auto fa = a.blockFormat();
    const auto fb = b.blockFormat();
    return fa.boolProperty(c_richTextCodeBlockProperty) &&
           fb.boolProperty(c_richTextCodeBlockProperty) &&
           fa.stringProperty(c_richTextCodeBlockLanguageProperty) ==
               fb.stringProperty(c_richTextCodeBlockLanguageProperty);
  };

  // Start near the top of the dirty clip region (via cursorForPosition) rather
  // than scanning and forcing layout of the entire document from block 0.
  const int probeY = qMax(0, qRound(clipTop - themePadT - 4.0));
  QTextBlock b = m_textEdit->cursorForPosition(QPoint(0, probeY)).block();
  if (!b.isValid()) {
    b = doc->firstBlock();
  }
  while (b.previous().isValid() && sameCodeGroup(b.previous(), b)) {
    b = b.previous();
  }
  if (b.previous().isValid()) {
    b = b.previous();
  }

  while (b.isValid()) {
    if (!b.blockFormat().boolProperty(c_richTextCodeBlockProperty)) {
      QTextCursor bc(b);
      if (!bc.currentTable()) {
        const QRectF br = layout->blockBoundingRect(b).translated(-xOffset, -yOffset);
        if (!br.isEmpty() && br.top() - themePadT > clipBottom) {
          break;
        }
      }
      b = b.next();
      continue;
    }

    // Collect the contiguous same-language, same-container code-block group.
    QTextBlock groupFirst = b;
    QTextBlock groupLast = b;
    while (sameCodeGroup(groupLast, groupLast.next())) {
      groupLast = groupLast.next();
    }
    b = groupLast.next();

    // Collect visible blocks in the group (collapsed groups hide blocks after groupFirst).
    QTextBlock firstVisible;
    QTextBlock lastVisible;
    for (QTextBlock cur = groupFirst; cur.isValid(); cur = cur.next()) {
      if (cur.isVisible()) {
        if (!firstVisible.isValid()) {
          firstVisible = cur;
        }
        lastVisible = cur;
      }
      if (cur == groupLast) {
        break;
      }
    }
    if (!firstVisible.isValid() || !lastVisible.isValid()) {
      continue;
    }

    const QRectF firstRect = layout->blockBoundingRect(firstVisible).translated(-xOffset, -yOffset);
    const QRectF lastRect = layout->blockBoundingRect(lastVisible).translated(-xOffset, -yOffset);
    if (firstRect.isEmpty() && lastRect.isEmpty()) {
      continue;
    }
    if (lastRect.bottom() + themePadB < clipTop) {
      continue;
    }
    if (firstRect.top() - themePadT > clipBottom) {
      QTextCursor fc(groupFirst);
      if (!fc.currentTable()) {
        break;
      }
      continue;
    }

    const QTextBlockFormat firstFmt = groupFirst.blockFormat();
    const QTextBlockFormat lastFmt = groupLast.blockFormat();

    // Resolve effective background color: authored block background wins, else active theme
    // CodeBlock background, else dark/light palette fallback (matching ExtraSelection).
    QColor bg;
    const bool hasBlockBg = firstFmt.hasProperty(QTextFormat::BackgroundBrush) &&
                            firstFmt.background().style() != Qt::NoBrush;
    if (hasBlockBg && m_baseCodeBlockBg.isValid() &&
        firstFmt.background().color() != m_baseCodeBlockBg) {
      bg = firstFmt.background().color();
    } else {
      bg = activeThemeCodeBg;
    }
    if (!bg.isValid()) {
      continue;
    }

    // Paint each visible block's own left/right padding strictly outside its own painted
    // box so mixed indentation or text-indent on individual lines never overlaps text.
    qreal minBoxLeft = 0.0;
    qreal maxBoxRight = 0.0;
    bool hasBox = false;
    const qreal vpRight = static_cast<qreal>(m_textEdit->viewport()->width());
    const QBrush baseBgBrush = m_themePalette.brush(QPalette::Base);
    QBrush authoredRootBgBrush;
    if (auto *rf = doc->rootFrame()) {
      const QTextFrameFormat rff = rf->frameFormat();
      if (rff.hasProperty(QTextFormat::BackgroundBrush) &&
          rff.background().style() != Qt::NoBrush) {
        authoredRootBgBrush = rff.background();
      }
    }
    QColor cursorLineBg;
    QRectF cursorVisualLineRect;
    if (hasLiveBgOverride && m_config->m_highlightCursorLine) {
      cursorLineBg = m_config->m_theme->editorStyle(Theme::CursorLine).backgroundColor();
      if (cursorLineBg.isValid()) {
        cursorVisualLineRect = m_textEdit->cursorRect();
      }
    }

    struct LineClipInfo {
      QRectF rect;
      qreal padRightEdge = 0.0;
      bool isOverriddenRoot = false;
    };
    QVector<LineClipInfo> lineClips;

    for (QTextBlock cur = groupFirst; cur.isValid(); cur = cur.next()) {
      if (cur.isVisible()) {
        const QRectF cr = layout->blockBoundingRect(cur).translated(-xOffset, -yOffset);
        const QTextBlockFormat cf = cur.blockFormat();
        const qreal indentPx = cf.indent() * doc->indentWidth();
        const bool isRtl = (cur.textDirection() == Qt::RightToLeft);
        const qreal bLeft = cr.left() + cf.leftMargin() + (isRtl ? 0.0 : indentPx);
        const qreal bRight = bLeft + cr.width();
        const qreal bPadL = qMin(themePadL, qMax(0.0, cf.leftMargin()));
        const qreal bPadR = qMin(themePadR, qMax(0.0, cf.rightMargin()));

        if (bPadL > 0.0) {
          p_painter.fillRect(QRectF(bLeft - bPadL, cr.top(), bPadL, cr.height()), bg);
        }
        if (bPadR > 0.0) {
          p_painter.fillRect(QRectF(bRight, cr.top(), bPadR, cr.height()), bg);
        }

        if (hasLiveBgOverride) {
          const bool curHasAuthoredBg = cf.hasProperty(QTextFormat::BackgroundBrush) &&
                                        cf.background().style() != Qt::NoBrush &&
                                        cf.background().color() != m_baseCodeBlockBg;
          QTextCursor curCheck(cur);
          if (!curHasAuthoredBg && curCheck.currentFrame() == doc->rootFrame()) {
            lineClips.append({cr, bRight + bPadR, true});
          }
        }

        if (!hasBox) {
          minBoxLeft = bLeft - bPadL;
          maxBoxRight = bRight + bPadR;
          hasBox = true;
        } else {
          minBoxLeft = qMin(minBoxLeft, bLeft - bPadL);
          maxBoxRight = qMax(maxBoxRight, bRight + bPadR);
        }
      }
      if (cur == groupLast) {
        break;
      }
    }

    // Clip FullWidthSelection right-edge bleed past maxBoxRight back to the underlying
    // root-frame/viewport background (and visual cursor-line highlight if active).
    if (!lineClips.isEmpty() && maxBoxRight < vpRight) {
      for (const auto &lc : lineClips) {
        if (lc.isOverriddenRoot && lc.padRightEdge < maxBoxRight) {
          p_painter.fillRect(QRectF(lc.padRightEdge, lc.rect.top(), maxBoxRight - lc.padRightEdge,
                                    lc.rect.height()),
                             activeThemeCodeBg);
        }
        const QRectF bleedRect(maxBoxRight, lc.rect.top(), vpRight - maxBoxRight, lc.rect.height());
        p_painter.fillRect(bleedRect, baseBgBrush);
        if (authoredRootBgBrush.style() != Qt::NoBrush) {
          p_painter.fillRect(bleedRect, authoredRootBgBrush);
        }
        if (cursorLineBg.isValid() && !cursorVisualLineRect.isEmpty()) {
          const QRectF clOverlap =
              bleedRect.intersected(QRectF(maxBoxRight, cursorVisualLineRect.top(),
                                           vpRight - maxBoxRight, cursorVisualLineRect.height()));
          if (!clOverlap.isEmpty()) {
            p_painter.fillRect(clOverlap, cursorLineBg);
          }
        }
      }
    }

    if (!hasBox) {
      continue;
    }

    const bool hasPrevInContainer = sameContainer(groupFirst.previous(), groupFirst);
    const qreal availTop = hasPrevInContainer ? firstFmt.topMargin() : qMax(0.0, firstRect.top());
    const bool isCollapsed = (lastVisible != groupLast);
    qreal availBottom = lastFmt.bottomMargin();
    if (isCollapsed) {
      // When collapsed, groupFirst has 0 bottomMargin; clamp against actual gap to the next
      // visible block so bottom padding never bleeds onto following content.
      const QTextBlock nextVis = groupLast.next();
      if (nextVis.isValid() && sameContainer(groupLast, nextVis)) {
        const QRectF nextRect = layout->blockBoundingRect(nextVis).translated(-xOffset, -yOffset);
        availBottom = qMax(0.0, nextRect.top() - lastRect.bottom());
      }
    }
    const qreal padT = qMin(themePadT, qMax(0.0, availTop));
    const qreal padB = qMin(themePadB, qMax(0.0, availBottom));

    if (padT > 0.0) {
      p_painter.fillRect(QRectF(minBoxLeft, firstRect.top() - padT, maxBoxRight - minBoxLeft, padT),
                         bg);
    }
    if (padB > 0.0) {
      p_painter.fillRect(QRectF(minBoxLeft, lastRect.bottom(), maxBoxRight - minBoxLeft, padB), bg);
    }
  }
}

void VRichTextEditor::paintBlockquoteBorders(QPainter &p_painter, const QRect &p_clipRect) const {
  if (!m_textEdit || !m_config || !m_config->m_theme) {
    return;
  }
  const auto &bqBorder = m_config->m_theme->richTextStyle(Theme::Blockquote).m_borderLeft;
  if (!bqBorder.isValid()) {
    return;
  }
  const qreal borderW = bqBorder.m_width;
  const QColor borderColor = bqBorder.color();

  auto *doc = m_textEdit->document();
  auto *layout = doc ? doc->documentLayout() : nullptr;
  if (!layout) {
    return;
  }

  const qreal xOffset =
      m_textEdit->horizontalScrollBar() ? m_textEdit->horizontalScrollBar()->value() : 0.0;
  const qreal yOffset =
      m_textEdit->verticalScrollBar() ? m_textEdit->verticalScrollBar()->value() : 0.0;
  const qreal clipTop = p_clipRect.top();
  const qreal clipBottom = p_clipRect.bottom();

  auto sameContainer = [](const QTextBlock &a, const QTextBlock &b) {
    if (!a.isValid() || !b.isValid()) {
      return false;
    }
    QTextCursor ca(a);
    QTextCursor cb(b);
    if (ca.currentFrame() != cb.currentFrame()) {
      return false;
    }
    if (QTextTable *t = ca.currentTable()) {
      const auto cellA = t->cellAt(ca);
      const auto cellB = t->cellAt(cb);
      return cellA.row() == cellB.row() && cellA.column() == cellB.column();
    }
    return true;
  };
  auto sameBqGroup = [&](const QTextBlock &a, const QTextBlock &b) {
    if (!sameContainer(a, b)) {
      return false;
    }
    return a.blockFormat().boolProperty(c_richTextBlockquoteProperty) &&
           b.blockFormat().boolProperty(c_richTextBlockquoteProperty);
  };

  const int probeY = qMax(0, qRound(clipTop - 4.0));
  QTextBlock b = m_textEdit->cursorForPosition(QPoint(0, probeY)).block();
  if (!b.isValid()) {
    b = doc->firstBlock();
  }
  while (b.previous().isValid() && sameBqGroup(b.previous(), b)) {
    b = b.previous();
  }
  if (b.previous().isValid()) {
    b = b.previous();
  }

  // Gap between the left border bar and the blockquote text box.
  constexpr qreal c_borderGap = 10.0;

  while (b.isValid()) {
    if (!b.blockFormat().boolProperty(c_richTextBlockquoteProperty)) {
      QTextCursor bc(b);
      if (!bc.currentTable()) {
        const QRectF br = layout->blockBoundingRect(b).translated(-xOffset, -yOffset);
        if (!br.isEmpty() && br.top() > clipBottom) {
          break;
        }
      }
      b = b.next();
      continue;
    }

    QTextBlock groupFirst = b;
    QTextBlock groupLast = b;
    while (sameBqGroup(groupLast, groupLast.next())) {
      groupLast = groupLast.next();
    }
    b = groupLast.next();

    QTextBlock firstVisible;
    QTextBlock lastVisible;
    qreal minTextLeft = 0.0;
    bool hasLeft = false;
    for (QTextBlock cur = groupFirst; cur.isValid(); cur = cur.next()) {
      if (cur.isVisible()) {
        const QRectF cr = layout->blockBoundingRect(cur).translated(-xOffset, -yOffset);
        const QTextBlockFormat cf = cur.blockFormat();
        const qreal indentPx = cf.indent() * doc->indentWidth();
        const bool isRtl = (cur.textDirection() == Qt::RightToLeft);
        const qreal bLeft = cr.left() + cf.leftMargin() + (isRtl ? 0.0 : indentPx);
        if (!hasLeft) {
          firstVisible = cur;
          minTextLeft = bLeft;
          hasLeft = true;
        } else {
          minTextLeft = qMin(minTextLeft, bLeft);
        }
        lastVisible = cur;
      }
      if (cur == groupLast) {
        break;
      }
    }
    if (!hasLeft) {
      continue;
    }

    const QRectF firstRect = layout->blockBoundingRect(firstVisible).translated(-xOffset, -yOffset);
    const QRectF lastRect = layout->blockBoundingRect(lastVisible).translated(-xOffset, -yOffset);
    if (lastRect.bottom() < clipTop) {
      continue;
    }
    if (firstRect.top() > clipBottom) {
      QTextCursor fc(groupFirst);
      if (!fc.currentTable()) {
        break;
      }
      continue;
    }

    const qreal availLeft = qMax(0.0, minTextLeft - firstRect.left());
    if (availLeft < borderW) {
      continue;
    }
    const qreal gap = qMin(c_borderGap, qMax(0.0, availLeft - borderW));
    const qreal barX = minTextLeft - gap - borderW;
    const qreal barY = firstRect.top();
    const qreal barH = qMax(0.0, lastRect.bottom() - firstRect.top());
    if (barH > 0.0) {
      p_painter.fillRect(QRectF(barX, barY, borderW, barH), borderColor);
    }
  }
}

void VRichTextEditor::setBlockFloatingWidget(const QTextBlock &p_block, QWidget *p_widget,
                                             BlockWidgetAnchor p_anchor, const QPoint &p_margin) {
  if (!m_floatingWidgetMgr) {
    return;
  }
  m_floatingWidgetMgr->setWidget(BlockFloatingWidgetMgr::HostWidgetSlot, p_block, p_widget,
                                 p_anchor, p_margin, false);
}

void VRichTextEditor::clearBlockFloatingWidget() {
  if (m_floatingWidgetMgr) {
    m_floatingWidgetMgr->clearSlot(BlockFloatingWidgetMgr::HostWidgetSlot, true);
  }
}

QWidget *VRichTextEditor::blockFloatingWidget() const {
  return m_floatingWidgetMgr ? m_floatingWidgetMgr->widget(BlockFloatingWidgetMgr::HostWidgetSlot)
                             : nullptr;
}

void VRichTextEditor::setupCodeBlockLanguageSelector() {
  m_codeBlockToolbar = new QWidget(m_textEdit->viewport());
  m_codeBlockToolbar->setObjectName(QStringLiteral("vteCodeBlockToolbar"));
  m_codeBlockToolbar->setAttribute(Qt::WA_StyledBackground, true);
  m_codeBlockToolbar->setCursor(Qt::ArrowCursor);
  m_codeBlockToolbar->hide();

  auto *layout = new QHBoxLayout(m_codeBlockToolbar);
  layout->setContentsMargins(4, 2, 4, 2);
  layout->setSpacing(2);

  m_codeBlockLangCombo = new QComboBox(m_codeBlockToolbar);
  m_codeBlockLangCombo->setObjectName(QStringLiteral("vteCodeBlockLanguageCombo"));
  m_codeBlockLangCombo->setEditable(true);
  m_codeBlockLangCombo->setInsertPolicy(QComboBox::NoInsert);
  m_codeBlockLangCombo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
  m_codeBlockLangCombo->setMinimumContentsLength(10);
  m_codeBlockLangCombo->setMaximumWidth(160);
  m_codeBlockLangCombo->setCursor(Qt::ArrowCursor);

  if (auto *comp = m_codeBlockLangCombo->completer()) {
    comp->setFilterMode(Qt::MatchContains);
    comp->setCaseSensitivity(Qt::CaseInsensitive);
    comp->setCompletionMode(QCompleter::PopupCompletion);
  }

  m_codeBlockCopyBtn = new QToolButton(m_codeBlockToolbar);
  m_codeBlockCopyBtn->setObjectName(QStringLiteral("vteCodeBlockCopyButton"));
  m_codeBlockCopyBtn->setToolButtonStyle(Qt::ToolButtonIconOnly);
  m_codeBlockCopyBtn->setIconSize(QSize(14, 14));
  m_codeBlockCopyBtn->setToolTip(tr("Copy"));
  m_codeBlockCopyBtn->setAccessibleName(tr("Copy"));
  m_codeBlockCopyBtn->setFocusPolicy(Qt::NoFocus);
  m_codeBlockCopyBtn->setAutoRaise(true);
  m_codeBlockCopyBtn->setCursor(Qt::ArrowCursor);

  m_codeBlockCollapseBtn = new QToolButton(m_codeBlockToolbar);
  m_codeBlockCollapseBtn->setObjectName(QStringLiteral("vteCodeBlockCollapseButton"));
  m_codeBlockCollapseBtn->setToolButtonStyle(Qt::ToolButtonIconOnly);
  m_codeBlockCollapseBtn->setIconSize(QSize(14, 14));
  m_codeBlockCollapseBtn->setToolTip(tr("Collapse"));
  m_codeBlockCollapseBtn->setAccessibleName(tr("Collapse"));
  m_codeBlockCollapseBtn->setFocusPolicy(Qt::NoFocus);
  m_codeBlockCollapseBtn->setAutoRaise(true);
  m_codeBlockCollapseBtn->setCursor(Qt::ArrowCursor);
  layout->addWidget(m_codeBlockLangCombo);
  layout->addWidget(m_codeBlockCopyBtn);
  layout->addWidget(m_codeBlockCollapseBtn);

  m_codeBlockCopyResetTimer = new QTimer(this);
  m_codeBlockCopyResetTimer->setSingleShot(true);
  m_codeBlockCopyResetTimer->setInterval(1200);
  connect(m_codeBlockCopyResetTimer, &QTimer::timeout, this, [this]() {
    m_codeBlockCopiedFeedback = false;
    if (m_codeBlockCopyBtn) {
      m_codeBlockCopyBtn->setIcon(m_codeBlockCopyIcon);
      m_codeBlockCopyBtn->setToolTip(tr("Copy"));
    }
  });

  m_codeBlockToolbar->installEventFilter(this);
  m_codeBlockLangCombo->installEventFilter(this);
  if (auto *le = m_codeBlockLangCombo->lineEdit()) {
    le->setPlaceholderText(tr("Plain Text"));
    le->installEventFilter(this);
  }
  if (auto *view = m_codeBlockLangCombo->view()) {
    view->installEventFilter(this);
  }
  m_codeBlockCopyBtn->installEventFilter(this);
  m_codeBlockCollapseBtn->installEventFilter(this);

  connect(m_codeBlockLangCombo, QOverload<int>::of(&QComboBox::activated), this,
          [this](int p_index) {
            const QString lang = m_codeBlockLangCombo->itemData(p_index).toString();
            applySelectedCodeBlockLanguage(lang);
          });
  if (auto *le = m_codeBlockLangCombo->lineEdit()) {
    connect(le, &QLineEdit::returnPressed, this, [this]() {
      const QString typed = m_codeBlockLangCombo->currentText().trimmed();
      if (typed.compare(tr("Plain Text"), Qt::CaseInsensitive) == 0) {
        applySelectedCodeBlockLanguage(QString());
        return;
      }
      const int idx = m_codeBlockLangCombo->findText(typed, Qt::MatchFixedString);
      const QString lang = (idx >= 0) ? m_codeBlockLangCombo->itemData(idx).toString() : typed;
      applySelectedCodeBlockLanguage(lang);
    });
  }
  connect(m_codeBlockCopyBtn, &QToolButton::clicked, this, &VRichTextEditor::copyAnchoredCodeBlock);
  connect(m_codeBlockCollapseBtn, &QToolButton::clicked, this,
          &VRichTextEditor::toggleAnchoredCodeBlockCollapse);
}

void VRichTextEditor::refreshCodeBlockToolbarIcons() {
  QColor fg;
  if (m_config && m_config->m_theme) {
    const auto &cbStyle = m_config->m_theme->richTextStyle(Theme::CodeBlock);
    if (cbStyle.textColor().isValid()) {
      fg = cbStyle.textColor();
    } else {
      fg = m_config->m_theme->editorStyle(Theme::Text).textColor();
    }
  }
  if (!fg.isValid()) {
    fg = m_themePalette.color(QPalette::Text);
  }
  QColor bg;
  if (m_config && m_config->m_theme) {
    bg = m_config->m_theme->richTextStyle(Theme::CodeBlock).backgroundColor();
  }
  if (!bg.isValid()) {
    const QColor base = m_themePalette.color(QPalette::Base);
    bg = (base.value() > 128) ? QColor(0xF2, 0xF3, 0xF5) : QColor(0x2B, 0x2F, 0x36);
  }
  QColor border = fg;
  border.setAlpha(48);
  if (m_codeBlockToolbar) {
    m_codeBlockToolbar->setStyleSheet(QStringLiteral("QWidget#vteCodeBlockToolbar {"
                                                     "background-color: %1;"
                                                     "border: 1px solid %2;"
                                                     "border-radius: 4px; }")
                                          .arg(bg.name(), border.name(QColor::HexArgb)));
  }

  m_codeBlockCopyIcon = renderLucideSvgIcon(c_lucideCopySvg, fg);
  m_codeBlockCopiedIcon = renderLucideSvgIcon(c_lucideCheckSvg, fg);
  m_codeBlockCollapseIcon = renderLucideSvgIcon(c_lucideCollapseSvg, fg);
  m_codeBlockExpandIcon = renderLucideSvgIcon(c_lucideExpandSvg, fg);
  if (m_codeBlockCopyBtn) {
    m_codeBlockCopyBtn->setIcon(m_codeBlockCopiedFeedback ? m_codeBlockCopiedIcon
                                                          : m_codeBlockCopyIcon);
  }
  if (m_codeBlockCollapseBtn) {
    m_codeBlockCollapseBtn->setIcon(m_codeBlockShowingExpanded ? m_codeBlockCollapseIcon
                                                               : m_codeBlockExpandIcon);
  }
}

bool VRichTextEditor::isCodeBlockSelectorInteracting() const {
  if (!m_codeBlockToolbar) {
    return false;
  }
  if (m_pointerInsideLangCombo) {
    return true;
  }
  if (m_codeBlockToolbar->hasFocus() ||
      (m_codeBlockLangCombo && m_codeBlockLangCombo->hasFocus()) ||
      (m_codeBlockCopyBtn && m_codeBlockCopyBtn->hasFocus()) ||
      (m_codeBlockCollapseBtn && m_codeBlockCollapseBtn->hasFocus())) {
    return true;
  }
  if (m_codeBlockLangCombo) {
    if (auto *le = m_codeBlockLangCombo->lineEdit(); le && le->hasFocus()) {
      return true;
    }
    if (auto *view = m_codeBlockLangCombo->view(); view && view->isVisible()) {
      return true;
    }
  }
  return false;
}

void VRichTextEditor::updateHoveredCodeBlock(const QPoint &p_viewportPos) {
  bool found = false;
  int foundBlockNum = -1;

  if (m_config && m_config->m_codeBlockLanguageSelectorEnabled && p_viewportPos.x() >= 0 &&
      p_viewportPos.y() >= 0) {
    // cursorForPosition() uses Qt::FuzzyHit, so validate that the pointer
    // actually lies inside the code group's painted bounding rectangle (including
    // its padding strips) rather than in blank space below/beside it.
    const QTextBlock probe = m_textEdit->cursorForPosition(p_viewportPos).block();
    if (probe.isValid() && probe.blockFormat().boolProperty(c_richTextCodeBlockProperty)) {
      QTextBlock groupFirst;
      const QRectF painted = BlockFloatingWidgetMgr::codeGroupPaintedRect(
          m_textEdit, probe, m_config->m_theme.data(), &groupFirst);
      if (painted.contains(QPointF(p_viewportPos)) && groupFirst.isValid()) {
        found = true;
        foundBlockNum = groupFirst.blockNumber();
      }
    }
    // Bridge the small gap between a code block and its outside AboveRight/BelowRight
    // toolbar so moving the pointer from the code block into the toolbar does not dismiss it.
    if (!found && m_codeBlockToolbar && m_codeBlockToolbar->isVisible() && m_floatingWidgetMgr) {
      const QTextBlock anchored =
          m_floatingWidgetMgr->anchoredBlock(BlockFloatingWidgetMgr::CodeBlockSelectorSlot);
      if (anchored.isValid() && anchored.blockFormat().boolProperty(c_richTextCodeBlockProperty)) {
        QTextBlock groupFirst;
        const QRectF painted = BlockFloatingWidgetMgr::codeGroupPaintedRect(
            m_textEdit, anchored, m_config->m_theme.data(), &groupFirst);
        const QRect tbRect = m_codeBlockToolbar->geometry();
        if (!painted.isEmpty() && tbRect.isValid() && groupFirst.isValid()) {
          QRectF bridge;
          if (tbRect.bottom() < painted.top()) {
            // Toolbar is above the code block: bridge vertically between toolbar bottom and block
            // top.
            bridge = QRectF(QPointF(tbRect.left(), tbRect.bottom()),
                            QPointF(tbRect.right() + 1, painted.top()));
          } else if (tbRect.top() > painted.bottom()) {
            // Toolbar flipped below the code block: bridge vertically between block bottom and
            // toolbar top.
            bridge = QRectF(QPointF(tbRect.left(), painted.bottom()),
                            QPointF(tbRect.right() + 1, tbRect.top()));
          }
          if (bridge.isValid() && bridge.contains(QPointF(p_viewportPos))) {
            found = true;
            foundBlockNum = groupFirst.blockNumber();
          }
        }
      }
    }
  }

  if (found != m_hasHoveredCodeBlock || foundBlockNum != m_hoveredCodeBlockNum) {
    m_hasHoveredCodeBlock = found;
    m_hoveredCodeBlockNum = foundBlockNum;
    updateCodeBlockLanguageSelector();
  }
}

void VRichTextEditor::updateCodeBlockLanguageSelector() {
  if (!m_floatingWidgetMgr || !m_codeBlockToolbar || !m_codeBlockLangCombo || !m_config) {
    return;
  }
  if (!m_config->m_codeBlockLanguageSelectorEnabled) {
    expandAllCollapsedCodeBlocks();
    m_floatingWidgetMgr->clearSlot(BlockFloatingWidgetMgr::CodeBlockSelectorSlot, true);
    return;
  }

  // If user is actively interacting with the toolbar/combobox/popup, retain its current
  // anchored block so hover/focus transitions don't yank it away mid-selection.
  // If that anchored block was deleted (or converted out of code-block), cancel
  // the pinned interaction cleanly rather than falling through to stale hover.
  QTextBlock target;
  if (isCodeBlockSelectorInteracting()) {
    target = m_floatingWidgetMgr->anchoredBlock(BlockFloatingWidgetMgr::CodeBlockSelectorSlot);
    if (!target.isValid() || !target.blockFormat().boolProperty(c_richTextCodeBlockProperty)) {
      m_pointerInsideLangCombo = false;
      m_hasHoveredCodeBlock = false;
      m_hoveredCodeBlockNum = -1;
      m_codeBlockLangCombo->hidePopup();
      m_codeBlockLangCombo->clearFocus();
      if (auto *le = m_codeBlockLangCombo->lineEdit()) {
        le->clearFocus();
      }
      if (m_codeBlockCopyBtn) {
        m_codeBlockCopyBtn->clearFocus();
      }
      if (m_codeBlockCollapseBtn) {
        m_codeBlockCollapseBtn->clearFocus();
      }
      m_floatingWidgetMgr->clearSlot(BlockFloatingWidgetMgr::CodeBlockSelectorSlot, true);
      return;
    }
  }
  if (!target.isValid()) {
    const QTextBlock cursorBlk = m_textEdit->textCursor().block();
    if (cursorBlk.isValid() && cursorBlk.blockFormat().boolProperty(c_richTextCodeBlockProperty)) {
      target = cursorBlk;
    } else if (m_hasHoveredCodeBlock && m_hoveredCodeBlockNum >= 0 &&
               m_hoveredCodeBlockNum < document()->blockCount()) {
      const QTextBlock hoverBlk = document()->findBlockByNumber(m_hoveredCodeBlockNum);
      if (hoverBlk.isValid() && hoverBlk.blockFormat().boolProperty(c_richTextCodeBlockProperty)) {
        target = hoverBlk;
      }
    }
  }

  if (!target.isValid()) {
    m_floatingWidgetMgr->clearSlot(BlockFloatingWidgetMgr::CodeBlockSelectorSlot, true);
    return;
  }

  // Resolve to groupFirst..groupLast of the contiguous same-language, same-container code group.
  while (BlockFloatingWidgetMgr::isSameCodeGroup(target.previous(), target)) {
    target = target.previous();
  }
  QTextBlock groupLast = target;
  int totalLines = 1;
  int hiddenLines = 0;
  while (BlockFloatingWidgetMgr::isSameCodeGroup(groupLast, groupLast.next())) {
    groupLast = groupLast.next();
    ++totalLines;
    if (!groupLast.isVisible()) {
      ++hiddenLines;
    }
  }

  // Lazily populate KSyntaxHighlighting language list on first display.
  if (!m_codeBlockLangsPopulated) {
    m_codeBlockLangsPopulated = true;
    const QSignalBlocker blocker(m_codeBlockLangCombo);
    m_codeBlockLangCombo->clear();
    m_codeBlockLangCombo->addItem(tr("Plain Text"), QString());
    auto langs = SyntaxHighlighting::languages();
    std::sort(langs.begin(), langs.end(), [](const auto &a, const auto &b) {
      return a.first.compare(b.first, Qt::CaseInsensitive) < 0;
    });
    for (const auto &entry : langs) {
      m_codeBlockLangCombo->addItem(entry.first, entry.second);
    }
  }

  m_codeBlockLangCombo->setEnabled(!isReadOnly());

  const QString lang = target.blockFormat().stringProperty(c_richTextCodeBlockLanguageProperty);
  {
    const QSignalBlocker blocker(m_codeBlockLangCombo);
    if (lang.isEmpty()) {
      m_codeBlockLangCombo->setCurrentIndex(0);
    } else {
      int idx = m_codeBlockLangCombo->findData(lang);
      if (idx < 0) {
        idx = m_codeBlockLangCombo->findText(lang, Qt::MatchFixedString);
      }
      if (idx < 0) {
        const auto def = syntax::definitionForSyntax(syntax::threadRepository(), lang);
        if (def.isValid()) {
          idx = m_codeBlockLangCombo->findData(def.name());
        }
      }
      if (idx >= 0) {
        m_codeBlockLangCombo->setCurrentIndex(idx);
      } else {
        m_codeBlockLangCombo->setCurrentIndex(-1);
        m_codeBlockLangCombo->setEditText(lang);
      }
    }
  }

  // Update Expand/Collapse button (hidden for single-line code blocks).
  if (m_codeBlockCollapseBtn) {
    const bool collapsible = (totalLines > c_codeBlockCollapsedVisibleLines) || (hiddenLines > 0);
    m_codeBlockCollapseBtn->setVisible(collapsible);
    if (collapsible) {
      m_codeBlockShowingExpanded = (hiddenLines == 0);
      if (hiddenLines > 0) {
        m_codeBlockCollapseBtn->setIcon(m_codeBlockExpandIcon);
        m_codeBlockCollapseBtn->setToolTip(tr("Expand"));
        m_codeBlockCollapseBtn->setAccessibleName(tr("Expand"));
      } else {
        m_codeBlockCollapseBtn->setIcon(m_codeBlockCollapseIcon);
        m_codeBlockCollapseBtn->setToolTip(tr("Collapse"));
        m_codeBlockCollapseBtn->setAccessibleName(tr("Collapse"));
      }
    }
  }

  const QTextBlock currentAnchor =
      m_floatingWidgetMgr->anchoredBlock(BlockFloatingWidgetMgr::CodeBlockSelectorSlot);
  if (currentAnchor != target && m_codeBlockCopyResetTimer &&
      m_codeBlockCopyResetTimer->isActive()) {
    m_codeBlockCopyResetTimer->stop();
    m_codeBlockCopiedFeedback = false;
    if (m_codeBlockCopyBtn) {
      m_codeBlockCopyBtn->setIcon(m_codeBlockCopyIcon);
      m_codeBlockCopyBtn->setToolTip(tr("Copy"));
    }
  }
  m_codeBlockToolbar->adjustSize();
  if (currentAnchor != target || !m_codeBlockToolbar->isVisible()) {
    m_floatingWidgetMgr->setWidget(BlockFloatingWidgetMgr::CodeBlockSelectorSlot, target,
                                   m_codeBlockToolbar, BlockWidgetAnchor::AboveRight, QPoint(0, 2),
                                   true);
  } else {
    m_floatingWidgetMgr->updatePositions();
  }
}

void VRichTextEditor::applySelectedCodeBlockLanguage(const QString &p_language) {
  if (isReadOnly() || !m_floatingWidgetMgr) {
    return;
  }
  const QTextBlock target =
      m_floatingWidgetMgr->anchoredBlock(BlockFloatingWidgetMgr::CodeBlockSelectorSlot);
  if (!target.isValid() || !target.blockFormat().boolProperty(c_richTextCodeBlockProperty)) {
    return;
  }

  // Treat re-selecting the canonical definition of an already-stored alias
  // (e.g. "cpp" -> "C++", "python" -> "Python") as a no-op so we preserve the
  // existing spelling and don't add a spurious undo step.
  const QString existingLang =
      target.blockFormat().stringProperty(c_richTextCodeBlockLanguageProperty).trimmed();
  const QString trimmedNew = p_language.trimmed();
  bool equivalent = (existingLang == trimmedNew);
  if (!equivalent && !existingLang.isEmpty() && !trimmedNew.isEmpty()) {
    const auto curDef = syntax::definitionForSyntax(syntax::threadRepository(), existingLang);
    const auto newDef = syntax::definitionForSyntax(syntax::threadRepository(), trimmedNew);
    if (curDef.isValid() && newDef.isValid() && curDef.name() == newDef.name()) {
      equivalent = true;
    }
  }

  bool changed = false;
  if (!equivalent) {
    m_normalizingCodeBlockMargins = true;
    m_undoCommandJustAdded = false;
    changed = RichTextFormatOps::setCodeBlockLanguageAtBlock(m_textEdit, target, trimmedNew,
                                                             m_config->m_theme.data());
    m_normalizingCodeBlockMargins = false;
  }

  if (changed) {
    if (m_highlighter) {
      m_highlighter->invalidateCodeGroups();
    }
    scheduleFormatStateUpdate();
  }
  m_textEdit->setFocus();
  updateCodeBlockLanguageSelector();
}

void VRichTextEditor::copyAnchoredCodeBlock() {
  if (!m_floatingWidgetMgr) {
    return;
  }
  QTextBlock first =
      m_floatingWidgetMgr->anchoredBlock(BlockFloatingWidgetMgr::CodeBlockSelectorSlot);
  if (!first.isValid() || !first.blockFormat().boolProperty(c_richTextCodeBlockProperty)) {
    return;
  }
  while (BlockFloatingWidgetMgr::isSameCodeGroup(first.previous(), first)) {
    first = first.previous();
  }
  QStringList lines;
  for (QTextBlock cur = first; cur.isValid(); cur = cur.next()) {
    lines.append(cur.text());
    if (!BlockFloatingWidgetMgr::isSameCodeGroup(cur, cur.next())) {
      break;
    }
  }
  if (auto *clipboard = QApplication::clipboard()) {
    clipboard->setText(lines.join(QLatin1Char('\n')));
  }
  if (m_codeBlockCopyBtn) {
    m_codeBlockCopiedFeedback = true;
    m_codeBlockCopyBtn->setIcon(m_codeBlockCopiedIcon);
    m_codeBlockCopyBtn->setToolTip(tr("Copied"));
    if (m_codeBlockCopyResetTimer) {
      m_codeBlockCopyResetTimer->start();
    }
  }
}

void VRichTextEditor::toggleAnchoredCodeBlockCollapse() {
  if (!m_floatingWidgetMgr) {
    return;
  }
  QTextBlock first =
      m_floatingWidgetMgr->anchoredBlock(BlockFloatingWidgetMgr::CodeBlockSelectorSlot);
  if (!first.isValid() || !first.blockFormat().boolProperty(c_richTextCodeBlockProperty)) {
    return;
  }
  while (BlockFloatingWidgetMgr::isSameCodeGroup(first.previous(), first)) {
    first = first.previous();
  }
  QTextBlock last = first;
  int totalLines = 1;
  bool anyHidden = false;
  while (BlockFloatingWidgetMgr::isSameCodeGroup(last, last.next())) {
    last = last.next();
    ++totalLines;
    if (!last.isVisible()) {
      anyHidden = true;
    }
  }
  const bool collapse = !anyHidden;
  if (collapse && totalLines <= c_codeBlockCollapsedVisibleLines) {
    return;
  }

  const int dirtyStart = first.position();
  const int dirtyEnd = last.position() + last.length();

  // Keep the first c_codeBlockCollapsedVisibleLines blocks visible when collapsed;
  // hide only blocks strictly after the 3rd block.
  QTextBlock lastKept = first;
  for (int i = 1; i < c_codeBlockCollapsedVisibleLines && lastKept != last; ++i) {
    lastKept = lastKept.next();
  }

  // If collapsing hides the block holding the text cursor, relocate the cursor
  // to the end of the last kept visible block first.
  if (collapse) {
    QTextCursor tc = m_textEdit->textCursor();
    const int curBlockNum = tc.blockNumber();
    if (curBlockNum > lastKept.blockNumber() && curBlockNum <= last.blockNumber()) {
      tc.setPosition(lastKept.position() + qMax(0, lastKept.length() - 1));
      m_textEdit->setTextCursor(tc);
    }
  }

  for (QTextBlock cur = first; cur.isValid(); cur = cur.next()) {
    const bool shouldBeVisible = !collapse || (cur.blockNumber() <= lastKept.blockNumber());
    cur.setVisible(shouldBeVisible);
    if (cur == last) {
      break;
    }
  }
  if (collapse) {
    m_hasCollapsedCodeBlocks = true;
  } else {
    ensureHiddenBlocksConsistent();
  }
  document()->markContentsDirty(dirtyStart, qMax(1, dirtyEnd - dirtyStart));
  m_textEdit->viewport()->update();
  updateCodeBlockLanguageSelector();
}

void VRichTextEditor::expandCodeGroupContaining(const QTextBlock &p_block) {
  if (!p_block.isValid()) {
    return;
  }
  QTextBlock first = p_block;
  QTextBlock last = p_block;
  if (p_block.blockFormat().boolProperty(c_richTextCodeBlockProperty)) {
    while (BlockFloatingWidgetMgr::isSameCodeGroup(first.previous(), first)) {
      first = first.previous();
    }
    while (BlockFloatingWidgetMgr::isSameCodeGroup(last, last.next())) {
      last = last.next();
    }
  }
  bool changed = false;
  for (QTextBlock cur = first; cur.isValid(); cur = cur.next()) {
    if (!cur.isVisible()) {
      cur.setVisible(true);
      changed = true;
    }
    if (cur == last) {
      break;
    }
  }
  if (changed) {
    ensureHiddenBlocksConsistent();
    const int dirtyStart = first.position();
    const int dirtyEnd = last.position() + last.length();
    document()->markContentsDirty(dirtyStart, qMax(1, dirtyEnd - dirtyStart));
    m_textEdit->viewport()->update();
    updateCodeBlockLanguageSelector();
  }
}

void VRichTextEditor::expandAllCollapsedCodeBlocks() {
  if (!m_hasCollapsedCodeBlocks) {
    return;
  }
  auto *doc = document();
  if (!doc) {
    m_hasCollapsedCodeBlocks = false;
    return;
  }
  int firstDirty = -1;
  int lastDirty = -1;
  for (QTextBlock b = doc->firstBlock(); b.isValid(); b = b.next()) {
    if (!b.isVisible()) {
      b.setVisible(true);
      if (firstDirty < 0) {
        firstDirty = b.position();
      }
      lastDirty = b.position() + b.length();
    }
  }
  m_hasCollapsedCodeBlocks = false;
  if (firstDirty >= 0) {
    doc->markContentsDirty(firstDirty, qMax(1, lastDirty - firstDirty));
    m_textEdit->viewport()->update();
  }
}

void VRichTextEditor::ensureHiddenBlocksConsistent() {
  auto *doc = document();
  if (!doc) {
    m_hasCollapsedCodeBlocks = false;
    return;
  }
  int firstDirty = -1;
  int lastDirty = -1;
  bool anyStillHidden = false;
  int groupPos = 0;
  for (QTextBlock b = doc->firstBlock(); b.isValid(); b = b.next()) {
    if (b.blockFormat().boolProperty(c_richTextCodeBlockProperty) &&
        BlockFloatingWidgetMgr::isSameCodeGroup(b.previous(), b)) {
      ++groupPos;
    } else {
      groupPos = 0;
    }
    if (b.isVisible()) {
      continue;
    }
    // Only blocks after the first c_codeBlockCollapsedVisibleLines of a code group may stay hidden.
    const bool validHidden = b.blockFormat().boolProperty(c_richTextCodeBlockProperty) &&
                             groupPos >= c_codeBlockCollapsedVisibleLines;
    if (!validHidden) {
      b.setVisible(true);
      if (firstDirty < 0) {
        firstDirty = b.position();
      }
      lastDirty = b.position() + b.length();
    } else {
      anyStillHidden = true;
    }
  }
  m_hasCollapsedCodeBlocks = anyStillHidden;
  if (firstDirty >= 0) {
    doc->markContentsDirty(firstDirty, qMax(1, lastDirty - firstDirty));
    m_textEdit->viewport()->update();
  }
}

#include "vrichtexteditor.moc"

#include "richtexthtmlcodec.h"

#include "richtextformatops.h"
#include "richtextproperties.h"
#include <vtextedit/theme.h>
#include <vtextedit/vtextedit.h>

#include <QFontDatabase>
#include <QGuiApplication>
#include <QHash>
#include <QRegularExpression>
#include <QSet>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextDocumentFragment>
#include <QTextFragment>
#include <QTextTable>
#include <QTextTableCell>
#include <QVector>

#include <memory>

using namespace vte;

namespace {
constexpr int c_carrierIndentMin = 1000001;
constexpr int c_carrierIndentMax = 100000000;

QString monospaceFamily() { return QFontDatabase::systemFont(QFontDatabase::FixedFont).family(); }

QString escapeHtmlAttr(const QString &p_value) {
  QString out;
  out.reserve(p_value.size());
  for (QChar ch : p_value) {
    if (ch == QLatin1Char('&')) {
      out.append(QStringLiteral("&amp;"));
    } else if (ch == QLatin1Char('"')) {
      out.append(QStringLiteral("&quot;"));
    } else if (ch == QLatin1Char('<')) {
      out.append(QStringLiteral("&lt;"));
    } else if (ch == QLatin1Char('>')) {
      out.append(QStringLiteral("&gt;"));
    } else {
      out.append(ch);
    }
  }
  return out;
}

QString escapeCssSingleQuoted(const QString &p_value) {
  QString out;
  out.reserve(p_value.size());
  for (QChar ch : p_value) {
    if (ch == QLatin1Char('\\') || ch == QLatin1Char('\'')) {
      out.append(QLatin1Char('\\'));
    }
    out.append(ch);
  }
  return out;
}

QString unescapeHtmlAttr(QString p_value) {
  // Decode decimal (&#52;) and hexadecimal (&#x34;) numeric character references
  // before decoding named entities so re-escaping never double-escapes them.
  static const QRegularExpression numEntityRe(QStringLiteral("&#(?:x([0-9a-fA-F]+)|([0-9]+));"));
  if (p_value.contains(QStringLiteral("&#"))) {
    QString decoded;
    decoded.reserve(p_value.size());
    int last = 0;
    auto it = numEntityRe.globalMatch(p_value);
    while (it.hasNext()) {
      const auto m = it.next();
      decoded.append(QStringView(p_value).mid(last, m.capturedStart() - last));
      bool ok = false;
      uint cp = 0;
      if (!m.captured(1).isEmpty()) {
        cp = m.captured(1).toUInt(&ok, 16);
      } else {
        cp = m.captured(2).toUInt(&ok, 10);
      }
      if (ok && cp > 0 && cp <= 0x10FFFF) {
        decoded.append(QString::fromUcs4(reinterpret_cast<const char32_t *>(&cp), 1));
      } else {
        decoded.append(m.captured(0));
      }
      last = m.capturedEnd();
    }
    decoded.append(QStringView(p_value).mid(last));
    p_value = std::move(decoded);
  }
  p_value.replace(QStringLiteral("&quot;"), QStringLiteral("\""));
  p_value.replace(QStringLiteral("&apos;"), QStringLiteral("'"));
  p_value.replace(QStringLiteral("&lt;"), QStringLiteral("<"));
  p_value.replace(QStringLiteral("&gt;"), QStringLiteral(">"));
  p_value.replace(QStringLiteral("&amp;"), QStringLiteral("&"));
  return p_value;
}

// Find the end index (pointing at '>') of an HTML tag starting at p_openPos ('<').
// Respects single- and double-quoted attribute values. Returns -1 if unterminated.
int findTagEnd(const QString &p_html, int p_openPos) {
  QChar quote;
  for (int i = p_openPos + 1; i < p_html.size(); ++i) {
    const QChar ch = p_html.at(i);
    if (!quote.isNull()) {
      if (ch == quote) {
        quote = QChar();
      }
    } else if (ch == QLatin1Char('"') || ch == QLatin1Char('\'')) {
      quote = ch;
    } else if (ch == QLatin1Char('>')) {
      return i;
    }
  }
  return -1;
}

struct HtmlAttrSpan {
  int m_nameStart = -1;
  int m_nameEnd = -1;
  int m_valStart = -1;
  int m_valEnd = -1;
  QChar m_quote;
  int m_fullEnd = -1;
};

// Locate an attribute by case-insensitive name inside a tag substring [p_attrStart, p_tagEnd).
bool findAttribute(const QString &p_tag, int p_attrStart, const QString &p_nameLower,
                   HtmlAttrSpan &p_out) {
  const int n = p_tag.size();
  int i = p_attrStart;
  while (i < n) {
    while (i < n && p_tag.at(i).isSpace()) {
      ++i;
    }
    if (i >= n || p_tag.at(i) == QLatin1Char('/') || p_tag.at(i) == QLatin1Char('>')) {
      break;
    }
    const int nameStart = i;
    while (i < n && !p_tag.at(i).isSpace() && p_tag.at(i) != QLatin1Char('=') &&
           p_tag.at(i) != QLatin1Char('>') && p_tag.at(i) != QLatin1Char('/')) {
      ++i;
    }
    const int nameEnd = i;
    const QString name = p_tag.mid(nameStart, nameEnd - nameStart).toLower();

    while (i < n && p_tag.at(i).isSpace()) {
      ++i;
    }
    int valStart = -1;
    int valEnd = -1;
    QChar quote;
    if (i < n && p_tag.at(i) == QLatin1Char('=')) {
      ++i;
      while (i < n && p_tag.at(i).isSpace()) {
        ++i;
      }
      if (i < n && (p_tag.at(i) == QLatin1Char('"') || p_tag.at(i) == QLatin1Char('\''))) {
        quote = p_tag.at(i);
        ++i;
        valStart = i;
        while (i < n && p_tag.at(i) != quote) {
          ++i;
        }
        valEnd = i;
        if (i < n && p_tag.at(i) == quote) {
          ++i;
        }
      } else {
        valStart = i;
        while (i < n && !p_tag.at(i).isSpace() && p_tag.at(i) != QLatin1Char('>')) {
          ++i;
        }
        valEnd = i;
      }
    }

    if (name == p_nameLower) {
      p_out = {nameStart, nameEnd, valStart, valEnd, quote, i};
      return true;
    }
  }
  return false;
}

QString getAttributeValue(const QString &p_tag, int p_attrStart, const QString &p_nameLower) {
  HtmlAttrSpan span;
  if (!findAttribute(p_tag, p_attrStart, p_nameLower, span) || span.m_valStart < 0) {
    return QString();
  }
  return unescapeHtmlAttr(p_tag.mid(span.m_valStart, span.m_valEnd - span.m_valStart));
}

bool hasClassToken(const QString &p_classAttr, const QString &p_token) {
  const auto tokens =
      p_classAttr.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
  return tokens.contains(p_token);
}

QString extractLanguageFromClass(const QString &p_classAttr) {
  const auto tokens =
      p_classAttr.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
  const QString prefix = QStringLiteral("language-");
  for (const auto &tok : tokens) {
    if (tok.startsWith(prefix)) {
      return RichTextHtmlCodec::decodeLanguageToken(tok.mid(prefix.size()));
    }
  }
  return QString();
}

// Replace an existing attribute's value with a properly double-quoted,
// HTML-escaped attribute value (converting single-quoted or unquoted attributes
// safely so spaces or single quotes inside CSS values never break the tag).
QString replaceAttrValueDoubleQuoted(const QString &p_tag, const HtmlAttrSpan &p_span,
                                     const QString &p_rawValue) {
  QString out = p_tag;
  const QString name = p_tag.mid(p_span.m_nameStart, p_span.m_nameEnd - p_span.m_nameStart);
  const QString replacement =
      name + QStringLiteral("=\"") + escapeHtmlAttr(p_rawValue) + QLatin1Char('"');
  out.replace(p_span.m_nameStart, p_span.m_fullEnd - p_span.m_nameStart, replacement);
  return out;
}

// Inject a CSS declaration (e.g. "text-indent:1000001px;") into a tag's style attribute,
// or create style="..." if absent. Always serializes as double-quoted, HTML-escaped.
QString appendStyleDecl(const QString &p_tag, int p_attrStart, const QString &p_decl) {
  HtmlAttrSpan span;
  if (findAttribute(p_tag, p_attrStart, QStringLiteral("style"), span) && span.m_valStart >= 0) {
    QString val = unescapeHtmlAttr(p_tag.mid(span.m_valStart, span.m_valEnd - span.m_valStart));
    QString trimmed = val.trimmed();
    if (!trimmed.isEmpty() && !trimmed.endsWith(QLatin1Char(';'))) {
      val.append(QLatin1Char(';'));
    }
    val.append(QLatin1Char(' '));
    val.append(p_decl);
    return replaceAttrValueDoubleQuoted(p_tag, span, val);
  }

  int insertPos = p_tag.size() - 1;
  if (insertPos > 0 && p_tag.at(insertPos - 1) == QLatin1Char('/')) {
    --insertPos;
  }
  QString out = p_tag;
  out.insert(insertPos, QStringLiteral(" style=\"") + escapeHtmlAttr(p_decl) + QLatin1Char('"'));
  return out;
}

// Add a class token to a tag's class attribute (or create class="...").
QString addClassToTag(const QString &p_tag, int p_attrStart, const QString &p_token) {
  HtmlAttrSpan span;
  if (findAttribute(p_tag, p_attrStart, QStringLiteral("class"), span) && span.m_valStart >= 0) {
    QString val = p_tag.mid(span.m_valStart, span.m_valEnd - span.m_valStart);
    if (hasClassToken(val, p_token)) {
      return p_tag;
    }
    if (!val.trimmed().isEmpty()) {
      val.append(QLatin1Char(' '));
    }
    val.append(p_token);
    QString out = p_tag;
    out.replace(span.m_valStart, span.m_valEnd - span.m_valStart, val);
    return out;
  }

  int insertPos = p_tag.size() - 1;
  if (insertPos > 0 && p_tag.at(insertPos - 1) == QLatin1Char('/')) {
    --insertPos;
  }
  QString out = p_tag;
  out.insert(insertPos, QStringLiteral(" class=\"") + escapeHtmlAttr(p_token) + QLatin1Char('"'));
  return out;
}

// Parse existing `text-indent` value (in px) from a style string, if present.
bool extractTextIndentPx(const QString &p_style, qreal &p_outPx) {
  static const QRegularExpression re(
      QStringLiteral(
          "(?:^|;)\\s*text-indent\\s*:\\s*([+-]?[0-9]+(?:\\.[0-9]+)?(?:e[+-]?[0-9]+)?)\\s*px\\b"),
      QRegularExpression::CaseInsensitiveOption);
  auto it = re.globalMatch(p_style);
  bool found = false;
  while (it.hasNext()) {
    const auto m = it.next();
    bool ok = false;
    const qreal v = m.captured(1).toDouble(&ok);
    if (ok) {
      p_outPx = v;
      found = true;
    }
  }
  return found;
}

// Collect all integer text-indent values in [c_carrierIndentMin, c_carrierIndentMax] present in
// HTML.
QSet<int> collectUsedCarrierIndents(const QString &p_html) {
  QSet<int> used;
  static const QRegularExpression re(
      QStringLiteral("text-indent\\s*:\\s*([+-]?[0-9]+(?:\\.[0-9]+)?(?:e[+-]?[0-9]+)?)"),
      QRegularExpression::CaseInsensitiveOption);
  auto it = re.globalMatch(p_html);
  while (it.hasNext()) {
    const auto m = it.next();
    bool ok = false;
    const double v = m.captured(1).toDouble(&ok);
    if (ok && v >= c_carrierIndentMin && v <= c_carrierIndentMax) {
      const int iv = static_cast<int>(v);
      if (v == double(iv)) {
        used.insert(iv);
      }
    }
  }
  return used;
}

int allocateCarrierIndent(QSet<int> &p_used, int &p_nextCandidate) {
  while (p_nextCandidate <= c_carrierIndentMax && p_used.contains(p_nextCandidate)) {
    ++p_nextCandidate;
  }
  const int chosen = p_nextCandidate;
  p_used.insert(chosen);
  ++p_nextCandidate;
  return chosen;
}

QString allocateUniqueFamily(const QString &p_html, const QString &p_prefix, int &p_counter) {
  while (true) {
    const QString candidate = p_prefix + QString::number(p_counter++) + QStringLiteral("__");
    if (!p_html.contains(candidate)) {
      return candidate;
    }
  }
}

// Remove font-size declaration from a <body style="..."> tag so ordinary body
// text does not receive an explicit FontPointSize on import.
QString stripFontSizeFromStyleAttr(const QString &p_tag, int p_attrStart) {
  HtmlAttrSpan span;
  if (!findAttribute(p_tag, p_attrStart, QStringLiteral("style"), span) || span.m_valStart < 0) {
    return p_tag;
  }
  QString style = p_tag.mid(span.m_valStart, span.m_valEnd - span.m_valStart);
  static const QRegularExpression re(QStringLiteral("(^|;)\\s*font-size\\s*:[^;]*(;|$)"),
                                     QRegularExpression::CaseInsensitiveOption);
  while (re.match(style).hasMatch()) {
    style.replace(re, QStringLiteral("\\1"));
  }
  QString out = p_tag;
  if (span.m_quote.isNull() && style.trimmed().isEmpty()) {
    out.remove(span.m_nameStart, span.m_fullEnd - span.m_nameStart);
  } else {
    out.replace(span.m_valStart, span.m_valEnd - span.m_valStart, style);
  }
  return out;
}

// Remove pixel-unit font-size declarations (e.g. "font-size: 16px;") from a
// tag's style="..." attribute while preserving authored point and relative sizes.
QString stripPixelFontSizeFromStyleAttr(const QString &p_tag, int p_attrStart) {
  HtmlAttrSpan span;
  if (!findAttribute(p_tag, p_attrStart, QStringLiteral("style"), span) || span.m_valStart < 0) {
    return p_tag;
  }
  QString style = p_tag.mid(span.m_valStart, span.m_valEnd - span.m_valStart);
  static const QRegularExpression re(
      QStringLiteral("(^|;)\\s*font-size\\s*:\\s*(?:\\d+(?:\\.\\d+)?|\\.\\d+)\\s*px(?:\\s*!"
                     "important)?\\s*(;|$)"),
      QRegularExpression::CaseInsensitiveOption);
  if (!re.match(style).hasMatch()) {
    return p_tag;
  }
  while (re.match(style).hasMatch()) {
    style.replace(re, QStringLiteral("\\1"));
  }
  QString out = p_tag;
  if (span.m_quote.isNull() && style.trimmed().isEmpty()) {
    out.remove(span.m_nameStart, span.m_fullEnd - span.m_nameStart);
  } else {
    out.replace(span.m_valStart, span.m_valEnd - span.m_valStart, style);
  }
  return out;
}

// Remove pixel-unit font-size declarations from CSS rule bodies inside <style>.
QString stripPixelFontSizeFromCss(const QString &p_css) {
  static const QRegularExpression re(
      QStringLiteral("([\\{;])\\s*font-size\\s*:\\s*(?:\\d+(?:\\.\\d+)?|\\.\\d+)\\s*px(?:\\s*!"
                     "important)?\\s*(;|(?=\\}))"),
      QRegularExpression::CaseInsensitiveOption);
  if (!re.match(p_css).hasMatch()) {
    return p_css;
  }
  QString out = p_css;
  while (re.match(out).hasMatch()) {
    out.replace(re, QStringLiteral("\\1"));
  }
  return out;
}

// Append ", '<sentinelFamily>'" to every `font-family:` and `font:` shorthand
// declaration inside a style string, preserving declaration order and quotes.
QString appendFamilyToStyleDecls(const QString &p_style, const QString &p_sentinelFamily,
                                 bool &p_modified) {
  // Split style by ';' outside quotes.
  QStringList decls;
  QString cur;
  QChar quote;
  for (int i = 0; i < p_style.size(); ++i) {
    const QChar ch = p_style.at(i);
    if (!quote.isNull()) {
      cur.append(ch);
      if (ch == quote) {
        quote = QChar();
      }
    } else if (ch == QLatin1Char('"') || ch == QLatin1Char('\'')) {
      quote = ch;
      cur.append(ch);
    } else if (ch == QLatin1Char(';')) {
      decls.append(cur);
      cur.clear();
    } else {
      cur.append(ch);
    }
  }
  if (!cur.isEmpty()) {
    decls.append(cur);
  }

  for (QString &decl : decls) {
    const int colon = decl.indexOf(QLatin1Char(':'));
    if (colon < 0) {
      continue;
    }
    const QString prop = decl.left(colon).trimmed().toLower();
    if (prop == QLatin1String("font-family") || prop == QLatin1String("font")) {
      QString val = decl.mid(colon + 1);
      if (!val.contains(p_sentinelFamily)) {
        val = val.trimmed() + QStringLiteral(", '") + p_sentinelFamily + QLatin1Char('\'');
        decl = decl.left(colon + 1) + QLatin1Char(' ') + val;
        p_modified = true;
      }
    }
  }

  return decls.join(QLatin1Char(';'));
}

// Annotate a tag inside an inline-code region so its family list carries p_sentinelFamily.
// Only touches inline declarations that explicitly reset font-family (or <font face> /
// <tt>/<kbd>/<samp>); root <code>/.vte-inline-code without an inline font declaration
// inherits its font-family + sentinel cleanly from Qt's defaultStyleSheet cascade so
// author <style> rules and Theme::InlineCode font-family both take proper precedence!
QString annotateInlineCodeDescendantTag(const QString &p_tag, const QString &p_tagNameLower,
                                        int p_attrStart, const QString &p_sentinelFamily,
                                        bool p_isCodeRoot) {
  QString tag = p_tag;

  // Handle <font face="X"> by appending ", <sentinelFamily>".
  if (p_tagNameLower == QLatin1String("font")) {
    HtmlAttrSpan faceSpan;
    if (findAttribute(tag, p_attrStart, QStringLiteral("face"), faceSpan) &&
        faceSpan.m_valStart >= 0) {
      QString faceVal =
          unescapeHtmlAttr(tag.mid(faceSpan.m_valStart, faceSpan.m_valEnd - faceSpan.m_valStart));
      if (!faceVal.contains(p_sentinelFamily)) {
        faceVal.append(QStringLiteral(", ") + p_sentinelFamily);
        tag = replaceAttrValueDoubleQuoted(tag, faceSpan, faceVal);
      }
    }
  }

  // Handle inline style font-family: and font: shorthand declarations.
  bool styleHadFamily = false;
  HtmlAttrSpan styleSpan;
  if (findAttribute(tag, p_attrStart, QStringLiteral("style"), styleSpan) &&
      styleSpan.m_valStart >= 0) {
    const QString origStyle =
        unescapeHtmlAttr(tag.mid(styleSpan.m_valStart, styleSpan.m_valEnd - styleSpan.m_valStart));
    const QString updated = appendFamilyToStyleDecls(origStyle, p_sentinelFamily, styleHadFamily);
    if (styleHadFamily) {
      tag = replaceAttrValueDoubleQuoted(tag, styleSpan, updated);
    }
  }

  // Built-in monospace descendant tags (<tt>, <kbd>, <samp>) reset font-family in Qt's parser.
  if (!styleHadFamily && !p_isCodeRoot &&
      (p_tagNameLower == QLatin1String("tt") || p_tagNameLower == QLatin1String("kbd") ||
       p_tagNameLower == QLatin1String("samp"))) {
    const QString mono = monospaceFamily();
    tag = appendStyleDecl(tag, p_attrStart,
                          QStringLiteral("font-family:'%1','%2';").arg(mono, p_sentinelFamily));
  }

  return tag;
}

bool isBlockElementTag(const QString &p_nameLower) {
  return p_nameLower == QLatin1String("p") || p_nameLower == QLatin1String("div") ||
         p_nameLower == QLatin1String("li") || p_nameLower == QLatin1String("h1") ||
         p_nameLower == QLatin1String("h2") || p_nameLower == QLatin1String("h3") ||
         p_nameLower == QLatin1String("h4") || p_nameLower == QLatin1String("h5") ||
         p_nameLower == QLatin1String("h6") || p_nameLower == QLatin1String("pre") ||
         p_nameLower == QLatin1String("blockquote");
}

struct PreTagInfo {
  QString m_language;
  bool m_hasOrigIndent = false;
  qreal m_origIndentPx = 0.0;
};

struct BlockquoteTagInfo {
  bool m_isBlockquote = true;
};

// Build CSS declarations for a Theme::RichTextStyle to place in Qt's
// QTextDocument::defaultStyleSheet (which sits BELOW both <style> sheets and
// inline style="..." attributes in Qt's CSS cascade, while overriding Qt's
// built-in element defaults for <pre>, <blockquote>, <code>, and <a>).
struct ThemeColorOverride {
  bool m_enabled = false;
  QColor m_fg;
  QColor m_bg;
};

QString buildThemeCssDefaults(const Theme *p_theme, Theme::RichTextStyle p_style,
                              bool p_includeBlockMargins, bool p_includeBackground,
                              const ThemeColorOverride &p_override = ThemeColorOverride()) {
  if (!p_theme) {
    return QString();
  }
  const auto &ts = p_theme->richTextStyle(p_style);
  QString css;
  if (!ts.m_fontFamily.isEmpty()) {
    css += QStringLiteral("font-family:'%1';").arg(escapeCssSingleQuoted(ts.m_fontFamily));
  }
  if (ts.m_fontPointSize > 0) {
    css += QStringLiteral("font-size:%1pt;").arg(ts.m_fontPointSize);
  }
  if (ts.textColor().isValid()) {
    const QColor fg = p_override.m_enabled ? p_override.m_fg : ts.textColor();
    css += QStringLiteral("color:%1;").arg(fg.name());
  }
  if (p_includeBackground && ts.backgroundColor().isValid()) {
    const QColor bg = p_override.m_enabled ? p_override.m_bg : ts.backgroundColor();
    css += QStringLiteral("background-color:%1;").arg(bg.name());
  }
  if (ts.m_hasBold) {
    css += ts.m_bold ? QStringLiteral("font-weight:bold;") : QStringLiteral("font-weight:normal;");
  }
  if (ts.m_hasItalic) {
    css +=
        ts.m_italic ? QStringLiteral("font-style:italic;") : QStringLiteral("font-style:normal;");
  }
  if (ts.m_hasUnderline || ts.m_hasStrikeThrough) {
    QStringList decos;
    if (ts.m_hasUnderline && ts.m_underline) {
      decos.append(QLatin1String("underline"));
    }
    if (ts.m_hasStrikeThrough && ts.m_strikeThrough) {
      decos.append(QLatin1String("line-through"));
    }
    css += QStringLiteral("text-decoration:%1;")
               .arg(decos.isEmpty() ? QStringLiteral("none") : decos.join(QLatin1Char(' ')));
  }
  if (p_includeBlockMargins) {
    const bool addCodePadding = (p_style == Theme::CodeBlock);
    const qreal padT = (addCodePadding && ts.m_hasPaddingTop) ? ts.m_paddingTop : 0.0;
    const qreal padB = (addCodePadding && ts.m_hasPaddingBottom) ? ts.m_paddingBottom : 0.0;
    const qreal padL = (addCodePadding && ts.m_hasPaddingLeft) ? ts.m_paddingLeft : 0.0;
    const qreal padR = (addCodePadding && ts.m_hasPaddingRight) ? ts.m_paddingRight : 0.0;
    if (ts.m_hasMarginTop || padT > 0.0) {
      css +=
          QStringLiteral("margin-top:%1px;").arg((ts.m_hasMarginTop ? ts.m_marginTop : 0.0) + padT);
    }
    if (ts.m_hasMarginBottom || padB > 0.0) {
      css += QStringLiteral("margin-bottom:%1px;")
                 .arg((ts.m_hasMarginBottom ? ts.m_marginBottom : 0.0) + padB);
    }
    if (ts.m_hasMarginLeft || padL > 0.0) {
      css += QStringLiteral("margin-left:%1px;")
                 .arg((ts.m_hasMarginLeft ? ts.m_marginLeft : 0.0) + padL);
    }
    if (ts.m_hasMarginRight || padR > 0.0) {
      css += QStringLiteral("margin-right:%1px;")
                 .arg((ts.m_hasMarginRight ? ts.m_marginRight : 0.0) + padR);
    }
  }
  return css;
}

QString
buildRichTextDefaultStyleSheet(const Theme *p_theme, const QString &p_inlineCodeSentinel,
                               const ThemeColorOverride &p_override = ThemeColorOverride()) {
  QString sheet;
  if (p_theme) {
    const QString cbCss = buildThemeCssDefaults(p_theme, Theme::CodeBlock, true, true, p_override);
    if (!cbCss.isEmpty()) {
      sheet += QStringLiteral("pre { %1 }\n").arg(cbCss);
    }
    const QString bqCss = buildThemeCssDefaults(p_theme, Theme::Blockquote, true, true, p_override);
    if (!bqCss.isEmpty()) {
      sheet += QStringLiteral("blockquote, .vte-blockquote { %1 }\n").arg(bqCss);
    }
  }
  // Always emit a defaultStyleSheet rule for code/.vte-inline-code carrying
  // p_inlineCodeSentinel so root <code> elements receive inline-code identity
  // via Qt's cascade without injecting an overriding inline font-family.
  QString icCss = p_theme
                      ? buildThemeCssDefaults(p_theme, Theme::InlineCode, false, true, p_override)
                      : QString();
  bool modified = false;
  icCss = appendFamilyToStyleDecls(icCss, p_inlineCodeSentinel, modified);
  if (!modified) {
    if (!icCss.trimmed().isEmpty() && !icCss.trimmed().endsWith(QLatin1Char(';'))) {
      icCss.append(QLatin1Char(';'));
    }
    icCss += QStringLiteral(" font-family:'%1','%2';")
                 .arg(escapeCssSingleQuoted(monospaceFamily()), p_inlineCodeSentinel);
  }
  sheet += QStringLiteral("code, .vte-inline-code { %1 }\n").arg(icCss);

  const bool themeHasLinkFg = p_theme && p_theme->richTextStyle(Theme::Link).textColor().isValid();
  QString linkCss =
      p_theme ? buildThemeCssDefaults(p_theme, Theme::Link, false, true, p_override) : QString();
  // In probe mode, also instrument Qt's built-in hyperlink default color when the
  // theme omits a link foreground so unstyled <a href="..."> links are recognized as
  // default-owned while <a href="..." style="color:#0000ff"> remains authored.
  if (p_override.m_enabled && !themeHasLinkFg) {
    linkCss += QStringLiteral("color:%1;").arg(p_override.m_fg.name());
  }
  if (!linkCss.isEmpty()) {
    sheet += QStringLiteral("a[href] { %1 }\n").arg(linkCss);
  }
  return sheet;
}

// Fail-closed scratch QTextDocument for differential CSS provenance probing.
// Never loads external files or falls back to the global defaultResourceProvider;
// delegates resource resolution to the live document's cached/allowed resources.
class ProvenanceProbeDocument : public QTextDocument {
public:
  explicit ProvenanceProbeDocument(QTextDocument *p_liveDoc) : m_liveDoc(p_liveDoc) {
    setResourceProvider([](const QUrl &) -> QVariant { return QVariant(); });
    if (m_liveDoc) {
      setDefaultFont(m_liveDoc->defaultFont());
      setBaseUrl(m_liveDoc->baseUrl());
    }
  }

protected:
  QVariant loadResource(int p_type, const QUrl &p_name) override {
    return m_liveDoc ? m_liveDoc->resource(p_type, p_name) : QVariant();
  }

private:
  QTextDocument *m_liveDoc = nullptr;
};

bool hasEffectiveBrush(const QTextFormat &p_fmt, QTextFormat::Property p_prop) {
  if (!p_fmt.hasProperty(p_prop)) {
    return false;
  }
  const QBrush b = p_fmt.brushProperty(p_prop);
  return b.style() != Qt::NoBrush;
}

bool isThemeOwnedBrush(const QTextFormat &p_liveFmt, const QTextFormat &p_probe1Fmt,
                       const QTextFormat &p_probe2Fmt, QTextFormat::Property p_prop,
                       const QColor &p_color1, const QColor &p_color2) {
  if (!hasEffectiveBrush(p_liveFmt, p_prop)) {
    return false;
  }
  if (!hasEffectiveBrush(p_probe1Fmt, p_prop) || !hasEffectiveBrush(p_probe2Fmt, p_prop)) {
    return false;
  }
  return p_probe1Fmt.brushProperty(p_prop).color() == p_color1 &&
         p_probe2Fmt.brushProperty(p_prop).color() == p_color2;
}
} // namespace

QString RichTextHtmlCodec::encodeLanguageToken(const QString &p_language) {
  const QByteArray utf8 = p_language.toUtf8();
  QString out;
  out.reserve(utf8.size());
  for (unsigned char b : utf8) {
    const bool isSafe =
        (b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z') || (b >= '0' && b <= '9') || b == '-';
    if (isSafe) {
      out.append(QLatin1Char(static_cast<char>(b)));
    } else {
      out.append(QLatin1Char('_'));
      out.append(QStringLiteral("%1").arg(b, 2, 16, QLatin1Char('0')).toUpper());
    }
  }
  return out;
}

QString RichTextHtmlCodec::decodeLanguageToken(const QString &p_token) {
  QByteArray bytes;
  bytes.reserve(p_token.size());
  for (int i = 0; i < p_token.size(); ++i) {
    if (p_token.at(i) == QLatin1Char('_') && i + 2 < p_token.size()) {
      bool ok = false;
      const int val = p_token.mid(i + 1, 2).toInt(&ok, 16);
      if (ok && val >= 0 && val <= 255) {
        bytes.append(static_cast<char>(val));
        i += 2;
        continue;
      }
    }
    bytes.append(p_token.mid(i, 1).toUtf8());
  }
  return QString::fromUtf8(bytes);
}

void RichTextHtmlCodec::setHtml(VTextEdit *p_textEdit, const QString &p_html,
                                const Theme *p_theme) {
  importHtml(p_textEdit->document(), p_textEdit, p_html, p_theme, true);
}

QSharedPointer<QTextDocument> RichTextHtmlCodec::documentFromHtml(const QString &p_html) {
  if (!qobject_cast<QGuiApplication *>(QCoreApplication::instance())) {
    return {};
  }
  // A probe without a live document denies all resources, including any
  // global fallback. Its own provenance probes inherit the same policy.
  auto document = QSharedPointer<ProvenanceProbeDocument>::create(nullptr);
  document->setUndoRedoEnabled(false);
  importHtml(document.data(), nullptr, p_html, nullptr, false);
  return document;
}

QSharedPointer<QTextDocument>
RichTextHtmlCodec::documentFromHtmlForEditor(const QString &p_html, const QFont &p_defaultFont,
                                             const Theme *p_theme) {
  if (!qobject_cast<QGuiApplication *>(QCoreApplication::instance())) {
    return {};
  }
  auto document = QSharedPointer<ProvenanceProbeDocument>::create(nullptr);
  document->setUndoRedoEnabled(false);
  document->setDefaultFont(p_defaultFont);
  importHtml(document.data(), nullptr, p_html, p_theme, true);
  return document;
}

void RichTextHtmlCodec::importHtml(QTextDocument *p_document, VTextEdit *p_textEdit,
                                   const QString &p_html, const Theme *p_theme,
                                   bool p_trackThemeProvenance) {
  QSet<int> usedIndents = collectUsedCarrierIndents(p_html);
  int nextIndentCandidate = c_carrierIndentMin;
  int familyCounter = 0;
  const QString inlineCodeSentinel =
      allocateUniqueFamily(p_html, QStringLiteral("__vte_ic_"), familyCounter);

  QHash<int, PreTagInfo> preByIndent;
  QHash<int, BlockquoteTagInfo> bqByState;
  int nextBqState = 1;

  // Single-pass HTML pre-scan:
  //  - Strip font-size from <body style="..."> so ordinary text inherits defaultFont().
  //  - Inject collision-free text-indent carrier on <pre> (propagates to all lines).
  //  - Inject -qt-user-state on <blockquote> / .vte-blockquote and direct block children.
  //  - Inject inlineCodeSentinel into font-family/font declarations on <code> / .vte-inline-code
  //    and their family-resetting descendants.
  QString annotated;
  annotated.reserve(p_html.size() + 256);

  int preDepth = 0;
  int bqDepth = 0;
  int activeBqState = 0;
  int inlineCodeDepth = 0;
  // Track tag names pushed onto the inline-code stack so nested <span> inside .vte-inline-code
  // closes at the matching depth.
  QVector<QString> inlineCodeTagStack;
  QVector<QString> bqTagStack;

  const int len = p_html.size();
  int pos = 0;
  while (pos < len) {
    const int lt = p_html.indexOf(QLatin1Char('<'), pos);
    if (lt < 0) {
      annotated.append(QStringView(p_html).mid(pos));
      break;
    }
    if (lt > pos) {
      annotated.append(QStringView(p_html).mid(pos, lt - pos));
    }

    // HTML comment.
    if (QStringView(p_html).mid(lt).startsWith(QStringLiteral("<!--"))) {
      const int close = p_html.indexOf(QStringLiteral("-->"), lt + 4);
      const int end = (close < 0) ? len : (close + 3);
      annotated.append(QStringView(p_html).mid(lt, end - lt));
      pos = end;
      continue;
    }

    const int gt = findTagEnd(p_html, lt);
    if (gt < 0) {
      annotated.append(QStringView(p_html).mid(lt));
      break;
    }

    QString tag = p_html.mid(lt, gt - lt + 1);
    pos = gt + 1;

    // Parse tag name.
    int nameIdx = 1;
    bool isClosing = false;
    if (nameIdx < tag.size() && tag.at(nameIdx) == QLatin1Char('/')) {
      isClosing = true;
      ++nameIdx;
    }
    if (nameIdx < tag.size() &&
        (tag.at(nameIdx) == QLatin1Char('!') || tag.at(nameIdx) == QLatin1Char('?'))) {
      annotated.append(tag);
      continue;
    }
    const int nameStart = nameIdx;
    while (nameIdx < tag.size() && !tag.at(nameIdx).isSpace() &&
           tag.at(nameIdx) != QLatin1Char('>') && tag.at(nameIdx) != QLatin1Char('/')) {
      ++nameIdx;
    }
    const QString tagName = tag.mid(nameStart, nameIdx - nameStart).toLower();
    const bool isSelfClosing = tag.endsWith(QStringLiteral("/>"));

    // Skip raw <script> contents verbatim; for <style>, append inlineCodeSentinel to
    // any font-family:/font: declarations inside rules targeting code/.vte-inline-code
    // so author stylesheet font overrides preserve inline-code identity!
    if (!isClosing && !isSelfClosing &&
        (tagName == QLatin1String("script") || tagName == QLatin1String("style"))) {
      annotated.append(tag);
      const QString closePat = QStringLiteral("</") + tagName;
      int searchPos = pos;
      while (searchPos < len) {
        const int closeIdx = p_html.indexOf(closePat, searchPos, Qt::CaseInsensitive);
        if (closeIdx < 0) {
          annotated.append(QStringView(p_html).mid(pos));
          pos = len;
          break;
        }
        const int closeGt = findTagEnd(p_html, closeIdx);
        if (closeGt < 0) {
          annotated.append(QStringView(p_html).mid(pos));
          pos = len;
          break;
        }
        if (tagName == QLatin1String("style")) {
          // For any stylesheet rule setting font-family:/font:, split comma-separated
          // selectors so non-code selectors stay untouched, and emit scoped
          // `code <sel>, .vte-inline-code <sel>` / `code<sel>` clones carrying
          // inlineCodeSentinel so class-based overrides (e.g. `.custom` on
          // `<code class="custom">`) keep inline-code identity while ordinary
          // `span` in `code, span { ... }` never acquires it!
          QString cssBody = p_html.mid(pos, closeIdx - pos);
          static const QRegularExpression ruleRe(QStringLiteral("([^{}]+)\\{([^{}]*)\\}"));
          QString outCss;
          int lastEnd = 0;
          auto it = ruleRe.globalMatch(cssBody);
          while (it.hasNext()) {
            const auto m = it.next();
            outCss.append(QStringView(cssBody).mid(lastEnd, m.capturedStart() - lastEnd));
            const QString rawSelectors = m.captured(1);
            const QString origBody = m.captured(2);
            bool hasFont = false;
            const QString sentinelBody =
                appendFamilyToStyleDecls(origBody, inlineCodeSentinel, hasFont);
            if (!hasFont) {
              outCss.append(m.captured(0));
            } else {
              const QStringList sels = rawSelectors.split(QLatin1Char(','), Qt::SkipEmptyParts);
              QStringList plainSels;
              QStringList codeSels;
              for (const QString &s : sels) {
                const QString trimmed = s.trimmed();
                if (trimmed.isEmpty()) {
                  continue;
                }
                const QString low = trimmed.toLower();
                if (low == QLatin1String("code") || low == QLatin1String(".vte-inline-code") ||
                    low.startsWith(QLatin1String("code.")) ||
                    low.startsWith(QLatin1String("code#")) ||
                    low.startsWith(QLatin1String("code ")) ||
                    low.startsWith(QLatin1String(".vte-inline-code "))) {
                  codeSels.append(trimmed);
                } else {
                  plainSels.append(trimmed);
                  if (trimmed.startsWith(QLatin1Char('.')) ||
                      trimmed.startsWith(QLatin1Char('#'))) {
                    // Matches `<code class="x">` or `<span class="vte-inline-code x">`
                    // AND descendants inside `<code>`.
                    codeSels.append(QStringLiteral("code") + trimmed);
                    codeSels.append(QStringLiteral(".vte-inline-code") + trimmed);
                    codeSels.append(QStringLiteral("code ") + trimmed);
                    codeSels.append(QStringLiteral(".vte-inline-code ") + trimmed);
                  } else {
                    // Element selector (e.g. `span`): only descendants inside `<code>`.
                    codeSels.append(QStringLiteral("code ") + trimmed);
                    codeSels.append(QStringLiteral(".vte-inline-code ") + trimmed);
                  }
                }
              }
              if (!plainSels.isEmpty()) {
                outCss.append(plainSels.join(QStringLiteral(", ")) + QLatin1Char('{') + origBody +
                              QLatin1Char('}'));
              }
              if (!codeSels.isEmpty()) {
                outCss.append(codeSels.join(QStringLiteral(", ")) + QLatin1Char('{') +
                              sentinelBody + QLatin1Char('}'));
              }
            }
            lastEnd = m.capturedEnd();
          }
          outCss.append(QStringView(cssBody).mid(lastEnd));
          annotated.append(outCss);
          annotated.append(QStringView(p_html).mid(closeIdx, closeGt + 1 - closeIdx));
        } else {
          annotated.append(QStringView(p_html).mid(pos, closeGt + 1 - pos));
        }
        pos = closeGt + 1;
        break;
      }
      continue;
    }

    if (isClosing) {
      if (tagName == QLatin1String("pre") && preDepth > 0) {
        --preDepth;
      }
      if (!bqTagStack.isEmpty() && bqTagStack.last() == tagName) {
        bqTagStack.removeLast();
        --bqDepth;
        if (bqDepth == 0) {
          activeBqState = 0;
        }
      }
      if (!inlineCodeTagStack.isEmpty() && inlineCodeTagStack.last() == tagName) {
        inlineCodeTagStack.removeLast();
        --inlineCodeDepth;
      }
      annotated.append(tag);
      continue;
    }

    // Opening tag.
    if (tagName == QLatin1String("body")) {
      tag = stripFontSizeFromStyleAttr(tag, nameIdx);
      annotated.append(tag);
      continue;
    }

    const QString classAttr = getAttributeValue(tag, nameIdx, QStringLiteral("class"));

    const bool isPre = (tagName == QLatin1String("pre"));
    const bool opensBlockquote = (tagName == QLatin1String("blockquote")) ||
                                 hasClassToken(classAttr, QStringLiteral("vte-blockquote"));

    if (isPre) {
      const QString lang = extractLanguageFromClass(classAttr);
      const QString styleAttr = getAttributeValue(tag, nameIdx, QStringLiteral("style"));
      PreTagInfo info;
      info.m_language = lang;
      info.m_hasOrigIndent = extractTextIndentPx(styleAttr, info.m_origIndentPx);
      const int carrier = allocateCarrierIndent(usedIndents, nextIndentCandidate);
      preByIndent.insert(carrier, info);
      // Remove any existing text-indent declaration first so Qt's CSS parser does not
      // keep an earlier `text-indent:0px` over our carrier.
      HtmlAttrSpan preStyleSpan;
      if (findAttribute(tag, nameIdx, QStringLiteral("style"), preStyleSpan) &&
          preStyleSpan.m_valStart >= 0) {
        QString preStyle = unescapeHtmlAttr(
            tag.mid(preStyleSpan.m_valStart, preStyleSpan.m_valEnd - preStyleSpan.m_valStart));
        static const QRegularExpression existingIndentRe(
            QStringLiteral("(?:^|;)\\s*text-indent\\s*:[^;]*;?"),
            QRegularExpression::CaseInsensitiveOption);
        preStyle.replace(existingIndentRe, QStringLiteral(";"));
        tag = replaceAttrValueDoubleQuoted(tag, preStyleSpan, preStyle);
      }
      tag = appendStyleDecl(tag, nameIdx, QStringLiteral("text-indent:%1px;").arg(carrier));
      if (!isSelfClosing) {
        ++preDepth;
      }
    }

    if (opensBlockquote) {
      if (bqDepth == 0) {
        activeBqState = nextBqState++;
        bqByState.insert(activeBqState, BlockquoteTagInfo{true});
      }
      tag = appendStyleDecl(tag, nameIdx, QStringLiteral("-qt-user-state:%1;").arg(activeBqState));
      if (!isSelfClosing) {
        ++bqDepth;
        bqTagStack.append(tagName);
      }
    } else if (bqDepth > 0 && isBlockElementTag(tagName)) {
      // Propagate active blockquote user state to nested block elements (including <pre>).
      tag = appendStyleDecl(tag, nameIdx, QStringLiteral("-qt-user-state:%1;").arg(activeBqState));
    }

    if (isPre || opensBlockquote) {
      annotated.append(tag);
      continue;
    }

    const bool opensInlineCode =
        (preDepth == 0) && (tagName == QLatin1String("code") ||
                            hasClassToken(classAttr, QStringLiteral("vte-inline-code")));
    if (opensInlineCode) {
      tag = annotateInlineCodeDescendantTag(tag, tagName, nameIdx, inlineCodeSentinel, true);
      if (!isSelfClosing) {
        ++inlineCodeDepth;
        inlineCodeTagStack.append(tagName);
      }
    } else if (inlineCodeDepth > 0 && preDepth == 0) {
      tag = annotateInlineCodeDescendantTag(tag, tagName, nameIdx, inlineCodeSentinel, false);
      if (!isSelfClosing && !inlineCodeTagStack.isEmpty() && tagName == inlineCodeTagStack.last()) {
        // Track nested same-name tags (e.g. <span> inside <span class="vte-inline-code">)
        // so the inner closing tag doesn't pop the outer inline-code frame.
        ++inlineCodeDepth;
        inlineCodeTagStack.append(tagName);
      }
    }

    annotated.append(tag);
  }

  // Editors track provenance across theme changes. Standalone documents
  // retain only author-supplied brushes, not Qt's default link colors.
  const auto themeBrush = [p_trackThemeProvenance](QTextFormat &p_format, bool p_background) {
    if (p_trackThemeProvenance) {
      p_format.setProperty(
          p_background ? c_richTextThemeOwnedBgProperty : c_richTextThemeOwnedFgProperty, true);
    } else {
      p_format.clearProperty(p_background ? QTextFormat::BackgroundBrush
                                          : QTextFormat::ForegroundBrush);
    }
  };
  auto *doc = p_document;
  const bool wasUndoEnabled = doc->isUndoRedoEnabled();
  const QString prevDefaultStyleSheet = doc->defaultStyleSheet();
  doc->setUndoRedoEnabled(false);
  // Install theme defaults into Qt's defaultStyleSheet for the import cascade:
  // sits below both <style> rules and inline style="..." attributes while
  // overriding Qt's built-in element defaults (<pre>, <blockquote>, <code>, <a>).
  doc->setDefaultStyleSheet(buildRichTextDefaultStyleSheet(p_theme, inlineCodeSentinel));
  if (p_textEdit) {
    p_textEdit->setHtml(annotated);
  } else {
    doc->setHtml(annotated);
  }
  doc->setDefaultStyleSheet(prevDefaultStyleSheet);

  // Differential provenance probes: re-parse the exact same annotated HTML with the
  // exact same defaultStyleSheet selectors/structure but two distinct sentinel color
  // pairs. Any block/char/fragment brush whose resolved color tracks BOTH sentinel
  // pairs came strictly from defaultStyleSheet (or Qt's built-in <a href> default),
  // never from authored inline styles, <style> rules, or inherited author colors—
  // even when an authored color happens to equal the active theme color.
  const QColor probeFg1(0x11, 0x22, 0x33);
  const QColor probeBg1(0x12, 0x23, 0x34);
  const QColor probeFg2(0x44, 0x55, 0x66);
  const QColor probeBg2(0x45, 0x56, 0x67);

  ProvenanceProbeDocument probeDoc1(doc);
  probeDoc1.setDefaultStyleSheet(buildRichTextDefaultStyleSheet(
      p_theme, inlineCodeSentinel, ThemeColorOverride{true, probeFg1, probeBg1}));
  probeDoc1.setHtml(annotated);

  ProvenanceProbeDocument probeDoc2(doc);
  probeDoc2.setDefaultStyleSheet(buildRichTextDefaultStyleSheet(
      p_theme, inlineCodeSentinel, ThemeColorOverride{true, probeFg2, probeBg2}));
  probeDoc2.setHtml(annotated);

  // Post-import pass: stamp semantic properties, theme-color provenance, and restore
  // temporary carriers. Because Qt already resolved CSS cascade (defaultStyleSheet <
  // <style> < inline style, including margin shorthand & longhand precedence), each
  // imported <pre> block already carries its exact effective top/bottom margin.
  QTextCursor cursor(doc);
  QTextBlock probeBlock1 = probeDoc1.firstBlock();
  QTextBlock probeBlock2 = probeDoc2.firstBlock();
  for (QTextBlock block = doc->firstBlock(); block.isValid(); block = block.next()) {
    const bool probesAligned = probeBlock1.isValid() && probeBlock2.isValid() &&
                               probeBlock1.length() == block.length() &&
                               probeBlock2.length() == block.length();
    QTextBlockFormat bfmt = block.blockFormat();
    bool blockChanged = false;

    // 1. Check exact collision-free <pre> text-indent carrier.
    const qreal rawIndent = bfmt.textIndent();
    if (rawIndent >= c_carrierIndentMin && rawIndent <= c_carrierIndentMax) {
      const int indent = static_cast<int>(rawIndent);
      if (rawIndent == qreal(indent)) {
        auto it = preByIndent.constFind(indent);
        if (it != preByIndent.constEnd()) {
          bfmt.setProperty(c_richTextCodeBlockProperty, true);
          bfmt.setNonBreakableLines(true);
          if (!it->m_language.isEmpty()) {
            bfmt.setProperty(c_richTextCodeBlockLanguageProperty, it->m_language);
          }
          if (it->m_hasOrigIndent) {
            bfmt.setTextIndent(it->m_origIndentPx);
          } else {
            bfmt.clearProperty(QTextFormat::TextIndent);
          }
          blockChanged = true;
        }
      }
    }
    // 2. Check blockquote -qt-user-state carrier.
    const int userState = block.userState();
    if (userState > 0 && bqByState.contains(userState)) {
      bfmt.setProperty(c_richTextBlockquoteProperty, true);
      block.setUserState(-1);
      blockChanged = true;
    }
    // 2b. Stamp theme-owned block background provenance.
    if (probesAligned &&
        isThemeOwnedBrush(bfmt, probeBlock1.blockFormat(), probeBlock2.blockFormat(),
                          QTextFormat::BackgroundBrush, probeBg1, probeBg2)) {
      themeBrush(bfmt, true);
      blockChanged = true;
    }

    if (blockChanged) {
      cursor.setPosition(block.position());
      cursor.setBlockFormat(bfmt);
    }

    // 2c. Stamp theme-owned block char format foreground/background provenance
    //     (critical for empty <pre>/<blockquote> blocks which have no fragments).
    if (probesAligned) {
      QTextCharFormat bcf = block.charFormat();
      const QTextCharFormat p1Bcf = probeBlock1.charFormat();
      const QTextCharFormat p2Bcf = probeBlock2.charFormat();
      bool bcfChanged = false;
      if (isThemeOwnedBrush(bcf, p1Bcf, p2Bcf, QTextFormat::BackgroundBrush, probeBg1, probeBg2)) {
        themeBrush(bcf, true);
        bcfChanged = true;
      }
      if (isThemeOwnedBrush(bcf, p1Bcf, p2Bcf, QTextFormat::ForegroundBrush, probeFg1, probeFg2)) {
        themeBrush(bcf, false);
        bcfChanged = true;
      }
      if (bcfChanged) {
        cursor.setPosition(block.position());
        cursor.setBlockCharFormat(bcf);
      }
    }

    // 3. Walk fragments for inline-code sentinel family, explicit font sizes, and
    //    sub-interval theme-color provenance against both probe documents.
    struct FragmentPatch {
      int start = 0;
      int end = 0;
      QTextCharFormat fmt;
    };
    QVector<FragmentPatch> patches;
    auto p1It = probesAligned ? probeBlock1.begin() : QTextBlock::iterator();
    auto p2It = probesAligned ? probeBlock2.begin() : QTextBlock::iterator();
    for (auto it = block.begin(); !it.atEnd(); ++it) {
      const QTextFragment frag = it.fragment();
      if (!frag.isValid()) {
        continue;
      }
      const int fragStart = frag.position();
      const int fragEnd = fragStart + frag.length();
      QTextCharFormat baseFmt = frag.charFormat();
      bool baseChanged = false;

      if (baseFmt.hasProperty(QTextFormat::FontFamilies)) {
        QStringList families = baseFmt.fontFamilies().toStringList();
        if (families.removeAll(inlineCodeSentinel) > 0) {
          baseFmt.setProperty(c_richTextInlineCodeProperty, true);
          if (families.isEmpty()) {
            baseFmt.clearProperty(QTextFormat::FontFamilies);
          } else {
            baseFmt.setFontFamilies(families);
          }
          baseChanged = true;
        }
      }

      if (baseFmt.hasProperty(QTextFormat::FontPointSize) && baseFmt.fontPointSize() > 0) {
        baseFmt.setProperty(c_richTextExplicitFontSizeProperty, baseFmt.fontPointSize());
        baseChanged = true;
      }

      if (!probesAligned) {
        if (baseChanged) {
          patches.append({fragStart, fragEnd, baseFmt});
        }
        continue;
      }

      // Intersect [fragStart, fragEnd) with probeBlock1 and probeBlock2 fragments
      // (using block-relative offsets so alignment is invariant to earlier positions).
      const int relStart = fragStart - block.position();
      const int relEnd = fragEnd - block.position();
      int curRel = relStart;
      while (curRel < relEnd) {
        while (!p1It.atEnd()) {
          const QTextFragment pf = p1It.fragment();
          if (pf.position() - probeBlock1.position() + pf.length() > curRel) {
            break;
          }
          ++p1It;
        }
        while (!p2It.atEnd()) {
          const QTextFragment pf = p2It.fragment();
          if (pf.position() - probeBlock2.position() + pf.length() > curRel) {
            break;
          }
          ++p2It;
        }
        if (p1It.atEnd() || p2It.atEnd()) {
          if (baseChanged) {
            patches.append({block.position() + curRel, fragEnd, baseFmt});
          }
          break;
        }
        const QTextFragment pf1 = p1It.fragment();
        const QTextFragment pf2 = p2It.fragment();
        const int p1End = pf1.position() - probeBlock1.position() + pf1.length();
        const int p2End = pf2.position() - probeBlock2.position() + pf2.length();
        const int nextRel = qMin(relEnd, qMin(p1End, p2End));
        if (nextRel <= curRel) {
          break;
        }

        QTextCharFormat subFmt = baseFmt;
        bool subChanged = baseChanged;
        const QTextCharFormat p1Cf = pf1.charFormat();
        const QTextCharFormat p2Cf = pf2.charFormat();
        if (isThemeOwnedBrush(subFmt, p1Cf, p2Cf, QTextFormat::BackgroundBrush, probeBg1,
                              probeBg2)) {
          themeBrush(subFmt, true);
          subChanged = true;
        }
        if (isThemeOwnedBrush(subFmt, p1Cf, p2Cf, QTextFormat::ForegroundBrush, probeFg1,
                              probeFg2)) {
          themeBrush(subFmt, false);
          subChanged = true;
        } else if (subFmt.isAnchor() && !subFmt.anchorHref().isEmpty() &&
                   subFmt.hasProperty(QTextFormat::ForegroundBrush) &&
                   !subFmt.hasProperty(c_richTextThemeOwnedFgProperty)) {
          subFmt.setProperty(c_richTextThemeOwnedFgProperty, false);
          subChanged = true;
        }
        if (subChanged) {
          patches.append({block.position() + curRel, block.position() + nextRel, subFmt});
        }
        curRel = nextRel;
      }
    }

    for (const auto &patch : patches) {
      cursor.setPosition(patch.start);
      cursor.setPosition(patch.end, QTextCursor::KeepAnchor);
      cursor.setCharFormat(patch.fmt);
    }

    if (probeBlock1.isValid()) {
      probeBlock1 = probeBlock1.next();
    }
    if (probeBlock2.isValid()) {
      probeBlock2 = probeBlock2.next();
    }
  }

  // Zero interior top/bottom margins between consecutive blocks of the same
  // code-block group while preserving each group's exact resolved outer edge
  // margins (whether from Theme::CodeBlock defaultStyleSheet or authored CSS
  // shorthand/longhand).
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
  const qreal themePadT = (p_theme && p_theme->richTextStyle(Theme::CodeBlock).m_hasPaddingTop)
                              ? p_theme->richTextStyle(Theme::CodeBlock).m_paddingTop
                              : 0.0;
  const qreal themePadB = (p_theme && p_theme->richTextStyle(Theme::CodeBlock).m_hasPaddingBottom)
                              ? p_theme->richTextStyle(Theme::CodeBlock).m_paddingBottom
                              : 0.0;
  const qreal themePadL = (p_theme && p_theme->richTextStyle(Theme::CodeBlock).m_hasPaddingLeft)
                              ? p_theme->richTextStyle(Theme::CodeBlock).m_paddingLeft
                              : 0.0;
  const qreal themePadR = (p_theme && p_theme->richTextStyle(Theme::CodeBlock).m_hasPaddingRight)
                              ? p_theme->richTextStyle(Theme::CodeBlock).m_paddingRight
                              : 0.0;
  for (QTextBlock b = doc->firstBlock(); b.isValid(); b = b.next()) {
    if (!b.blockFormat().boolProperty(c_richTextCodeBlockProperty)) {
      continue;
    }
    QTextBlockFormat bfmt = b.blockFormat();
    bool changed = false;
    // Guarantee at least theme padding is reserved on left/right even if authored
    // CSS set `margin:0` (while preserving larger authored margins intact).
    if (themePadL > 0.0 && bfmt.leftMargin() < themePadL) {
      bfmt.setLeftMargin(themePadL);
      changed = true;
    }
    if (themePadR > 0.0 && bfmt.rightMargin() < themePadR) {
      bfmt.setRightMargin(themePadR);
      changed = true;
    }
    if (sameCodeGroup(b.previous(), b)) {
      if (bfmt.topMargin() != 0.0) {
        bfmt.setTopMargin(0.0);
        changed = true;
      }
    } else if (themePadB > 0.0 && sameContainer(b.previous(), b) &&
               b.previous().blockFormat().boolProperty(c_richTextCodeBlockProperty)) {
      const qreal minTop = (p_theme->richTextStyle(Theme::CodeBlock).m_hasMarginTop
                                ? p_theme->richTextStyle(Theme::CodeBlock).m_marginTop
                                : 0.0) +
                           themePadT + themePadB;
      if (bfmt.topMargin() < minTop) {
        bfmt.setTopMargin(minTop);
        changed = true;
      }
    } else if (themePadT > 0.0 && bfmt.topMargin() < themePadT) {
      bfmt.setTopMargin(themePadT);
      changed = true;
    }
    if (sameCodeGroup(b, b.next())) {
      if (bfmt.bottomMargin() != 0.0) {
        bfmt.setBottomMargin(0.0);
        changed = true;
      }
    } else if (themePadT > 0.0 && sameContainer(b, b.next()) &&
               b.next().blockFormat().boolProperty(c_richTextCodeBlockProperty)) {
      const qreal minBottom = (p_theme->richTextStyle(Theme::CodeBlock).m_hasMarginBottom
                                   ? p_theme->richTextStyle(Theme::CodeBlock).m_marginBottom
                                   : 0.0) +
                              themePadB + themePadT;
      if (bfmt.bottomMargin() < minBottom) {
        bfmt.setBottomMargin(minBottom);
        changed = true;
      }
    } else if (themePadB > 0.0 && bfmt.bottomMargin() < themePadB) {
      bfmt.setBottomMargin(themePadB);
      changed = true;
    }
    if (changed) {
      cursor.setPosition(b.position());
      cursor.setBlockFormat(bfmt);
    }
  }
  doc->setUndoRedoEnabled(wasUndoEnabled);
  doc->clearUndoRedoStacks();
  doc->setModified(false);
}

namespace {
QString exportOwnedDocumentToHtml(QTextDocument *p_ownedDoc) {
  QTextDocument *copy = p_ownedDoc;
  const qreal defaultPtSize = copy->defaultFont().pointSizeF();

  // Gather existing family names in the document so export sentinels never collide.
  QSet<QString> existingFamilies;
  for (QTextBlock b = copy->firstBlock(); b.isValid(); b = b.next()) {
    for (auto it = b.begin(); !it.atEnd(); ++it) {
      const auto fams = it.fragment().charFormat().fontFamilies().toStringList();
      for (const auto &f : fams) {
        existingFamilies.insert(f);
      }
    }
  }

  struct BlockExportInfo {
    bool m_isCodeBlock = false;
    QString m_language;
    bool m_isBlockquote = false;
    bool m_hasTextIndent = false;
    qreal m_textIndent = 0.0;
  };
  QVector<BlockExportInfo> blockInfos;

  struct SpanExportInfo {
    bool m_hasOrigFamilies = false;
    QStringList m_origFamilies;
    bool m_isInlineCode = false;
    qreal m_explicitPtSize = 0.0;
  };
  QHash<QString, SpanExportInfo> spanBySentinel;
  int spanCounter = 0;

  auto nextSpanSentinel = [&]() {
    while (true) {
      const QString cand = QStringLiteral("__vte_f_%1__").arg(spanCounter++);
      if (!existingFamilies.contains(cand)) {
        existingFamilies.insert(cand);
        return cand;
      }
    }
  };

  QTextCursor cursor(copy);
  int blockIdx = 0;
  for (QTextBlock b = copy->firstBlock(); b.isValid(); b = b.next(), ++blockIdx) {
    QTextBlockFormat bfmt = b.blockFormat();
    BlockExportInfo binfo;
    binfo.m_isCodeBlock = bfmt.boolProperty(c_richTextCodeBlockProperty);
    binfo.m_language = bfmt.stringProperty(c_richTextCodeBlockLanguageProperty);
    binfo.m_isBlockquote = bfmt.boolProperty(c_richTextBlockquoteProperty);
    binfo.m_hasTextIndent = bfmt.hasProperty(QTextFormat::TextIndent);
    binfo.m_textIndent = bfmt.textIndent();
    blockInfos.append(binfo);

    // Strip theme-owned background and normalize wrapped code blocks to
    // nonBreakableLines(true) on the export clone so saved HTML always emits
    // canonical <pre> and stays portable across light/dark themes.
    bool bfmtChanged = false;
    if (bfmt.boolProperty(c_richTextThemeOwnedBgProperty)) {
      bfmt.clearProperty(QTextFormat::BackgroundBrush);
      bfmtChanged = true;
    }
    if (binfo.m_isCodeBlock && !bfmt.nonBreakableLines()) {
      bfmt.setNonBreakableLines(true);
      bfmtChanged = true;
    }
    if (bfmtChanged) {
      cursor.setPosition(b.position());
      cursor.setBlockFormat(bfmt);
    }

    // Strip theme-owned foreground/background from the cloned block char format
    // (important for empty blocks, whose blockCharFormat Qt exports directly).
    QTextCharFormat bcf = b.charFormat();
    bool bcfChanged = false;
    if (bcf.boolProperty(c_richTextThemeOwnedBgProperty)) {
      bcf.clearProperty(QTextFormat::BackgroundBrush);
      bcfChanged = true;
    }
    if (bcf.boolProperty(c_richTextThemeOwnedFgProperty)) {
      bcf.clearProperty(QTextFormat::ForegroundBrush);
      bcfChanged = true;
    }
    if (bcfChanged) {
      cursor.setPosition(b.position());
      cursor.setBlockCharFormat(bcf);
    }

    // Stamp 1-based block index into userState so Qt emits `-qt-user-state:<blockIdx+1>`.
    b.setUserState(blockIdx + 1);

    // Strip theme-owned brushes and stamp unique font-family sentinel onto fragments
    // needing inline-code or explicit default-equal font-size preservation.
    struct FragRewrite {
      int start = 0;
      int end = 0;
      QTextCharFormat fmt;
    };
    QVector<FragRewrite> rewrites;
    for (auto it = b.begin(); !it.atEnd(); ++it) {
      const QTextFragment frag = it.fragment();
      if (!frag.isValid()) {
        continue;
      }
      QTextCharFormat cfmt = frag.charFormat();
      bool strippedColor = false;
      if (cfmt.boolProperty(c_richTextThemeOwnedBgProperty)) {
        cfmt.clearProperty(QTextFormat::BackgroundBrush);
        strippedColor = true;
      }
      if (cfmt.boolProperty(c_richTextThemeOwnedFgProperty) ||
          (!cfmt.hasProperty(c_richTextThemeOwnedFgProperty) && cfmt.isAnchor() &&
           !cfmt.anchorHref().isEmpty() && cfmt.hasProperty(QTextFormat::ForegroundBrush) &&
           cfmt.foreground().color() == QGuiApplication::palette().color(QPalette::Link))) {
        cfmt.clearProperty(QTextFormat::ForegroundBrush);
        strippedColor = true;
      }

      const bool isInlineCode = cfmt.boolProperty(c_richTextInlineCodeProperty);
      qreal explicitPt = 0.0;
      if (cfmt.hasProperty(c_richTextExplicitFontSizeProperty)) {
        const qreal pt = cfmt.doubleProperty(c_richTextExplicitFontSizeProperty);
        if (pt > 0 && qFuzzyCompare(pt, defaultPtSize)) {
          explicitPt = pt;
        }
      }
      if (!isInlineCode && explicitPt <= 0.0) {
        if (strippedColor) {
          rewrites.append({frag.position(), frag.position() + frag.length(), cfmt});
        }
        continue;
      }

      SpanExportInfo sinfo;
      sinfo.m_hasOrigFamilies = cfmt.hasProperty(QTextFormat::FontFamilies);
      if (sinfo.m_hasOrigFamilies) {
        sinfo.m_origFamilies = cfmt.fontFamilies().toStringList();
      }
      sinfo.m_isInlineCode = isInlineCode;
      sinfo.m_explicitPtSize = explicitPt;

      const QString sentinel = nextSpanSentinel();
      spanBySentinel.insert(sentinel, sinfo);
      cfmt.setFontFamilies(QStringList{sentinel});
      rewrites.append({frag.position(), frag.position() + frag.length(), cfmt});
    }

    for (const auto &rw : rewrites) {
      cursor.setPosition(rw.start);
      cursor.setPosition(rw.end, QTextCursor::KeepAnchor);
      cursor.setCharFormat(rw.fmt);
    }
  }

  const QString rawHtml = copy->toHtml();

  // Post-process exported HTML:
  //  1. Resolve -qt-user-state:<N> on block tags:
  //     - Strip -qt-user-state:<N>;
  //     - Code block -> inject class="language-<encoded>" on <pre> if language non-empty
  //     - Non-code block exported as <pre> -> rewrite <pre ...>...</pre> back to <p ...>...</p>
  //       keeping white-space:pre in style
  //     - Blockquote -> inject class="vte-blockquote"
  //  2. Resolve font-family:'__vte_f_<id>__' on <span> tags:
  //     - Restore original font-family (or remove)
  //     - Inject class="vte-inline-code" and/or font-size:<pt>pt;
  QString result;
  result.reserve(rawHtml.size() + 256);

  static const QRegularExpression userStateRe(
      QStringLiteral("-qt-user-state\\s*:\\s*([0-9]+)\\s*;?"));
  static const QRegularExpression textIndentDeclRe(
      QStringLiteral("(?:^|;)\\s*text-indent\\s*:[^;]*;?"),
      QRegularExpression::CaseInsensitiveOption);
  static const QRegularExpression sentinelFamRe(
      QStringLiteral("font-family\\s*:\\s*['\"]?(__vte_f_[0-9]+__)['\"]?\\s*;?"));
  static const QRegularExpression hasWhiteSpaceRe(QStringLiteral("white-space\\s*:"));
  static const QRegularExpression hasFontSizeRe(QStringLiteral("(?:^|;)\\s*font-size\\s*:"));

  // Track rewritten block tags so closing tags match:
  //   preRewrittenToP: <pre> rewritten to <p> -> </pre> becomes </p>
  //   pRewrittenToPre: <p> rewritten to <pre> -> </p> becomes </pre>
  QVector<bool> preRewrittenToP;
  QVector<bool> pRewrittenToPre;
  const int len = rawHtml.size();
  int pos = 0;
  while (pos < len) {
    const int lt = rawHtml.indexOf(QLatin1Char('<'), pos);
    if (lt < 0) {
      result.append(QStringView(rawHtml).mid(pos));
      break;
    }
    if (lt > pos) {
      result.append(QStringView(rawHtml).mid(pos, lt - pos));
    }
    const int gt = findTagEnd(rawHtml, lt);
    if (gt < 0) {
      result.append(QStringView(rawHtml).mid(lt));
      break;
    }

    QString tag = rawHtml.mid(lt, gt - lt + 1);
    pos = gt + 1;

    int nameIdx = 1;
    bool isClosing = false;
    if (nameIdx < tag.size() && tag.at(nameIdx) == QLatin1Char('/')) {
      isClosing = true;
      ++nameIdx;
    }
    const int nameStart = nameIdx;
    while (nameIdx < tag.size() && !tag.at(nameIdx).isSpace() &&
           tag.at(nameIdx) != QLatin1Char('>') && tag.at(nameIdx) != QLatin1Char('/')) {
      ++nameIdx;
    }
    const QString tagName = tag.mid(nameStart, nameIdx - nameStart).toLower();

    if (isClosing) {
      if (tagName == QLatin1String("pre") && !preRewrittenToP.isEmpty()) {
        if (preRewrittenToP.takeLast()) {
          tag = QStringLiteral("</p>");
        }
      } else if (tagName == QLatin1String("p") && !pRewrittenToPre.isEmpty()) {
        if (pRewrittenToPre.takeLast()) {
          tag = QStringLiteral("</pre>");
        }
      }
      result.append(tag);
      continue;
    }

    // Check for block -qt-user-state:<N>.
    HtmlAttrSpan styleSpan;
    if (findAttribute(tag, nameIdx, QStringLiteral("style"), styleSpan) &&
        styleSpan.m_valStart >= 0) {
      QString style = tag.mid(styleSpan.m_valStart, styleSpan.m_valEnd - styleSpan.m_valStart);
      const auto stateMatch = userStateRe.match(style);
      if (stateMatch.hasMatch()) {
        const int idx = stateMatch.captured(1).toInt() - 1;
        style.remove(stateMatch.capturedStart(), stateMatch.capturedLength());
        tag.replace(styleSpan.m_valStart, styleSpan.m_valEnd - styleSpan.m_valStart, style);

        if (idx >= 0 && idx < blockInfos.size()) {
          const auto &binfo = blockInfos.at(idx);
          int curAttrStart = nameIdx;
          if (tagName == QLatin1String("pre")) {
            if (binfo.m_isCodeBlock) {
              preRewrittenToP.append(false);
              if (!binfo.m_language.isEmpty()) {
                tag = addClassToTag(tag, curAttrStart,
                                    QStringLiteral("language-") +
                                        RichTextHtmlCodec::encodeLanguageToken(binfo.m_language));
              }
            } else {
              // Unmarked preformatted paragraph: rewrite <pre> back to <p> preserving
              // white-space:pre.
              preRewrittenToP.append(true);
              tag.replace(nameStart, 3, QStringLiteral("p"));
              curAttrStart = nameStart + 1;
              if (!hasWhiteSpaceRe.match(style).hasMatch()) {
                tag = appendStyleDecl(tag, curAttrStart, QStringLiteral("white-space:pre;"));
              }
            }
          } else if (tagName == QLatin1String("p")) {
            if (binfo.m_isCodeBlock) {
              // Qt exported a code block as <p> (e.g. nonBreakableLines cleared by style):
              // rewrite back to <pre> so it round-trips as a code block.
              pRewrittenToPre.append(true);
              tag.replace(nameStart, 1, QStringLiteral("pre"));
              curAttrStart = nameStart + 3;
              if (!binfo.m_language.isEmpty()) {
                tag = addClassToTag(tag, curAttrStart,
                                    QStringLiteral("language-") +
                                        RichTextHtmlCodec::encodeLanguageToken(binfo.m_language));
              }
            } else {
              pRewrittenToPre.append(false);
            }
          }
          if (binfo.m_hasTextIndent) {
            // QTextHtmlExporter formats large text-indent with scientific notation (e.g. 1e+06px)
            // or truncates fractional precision; re-emit exact decimal pixels.
            if (findAttribute(tag, curAttrStart, QStringLiteral("style"), styleSpan) &&
                styleSpan.m_valStart >= 0) {
              QString curStyle =
                  tag.mid(styleSpan.m_valStart, styleSpan.m_valEnd - styleSpan.m_valStart);
              curStyle.replace(textIndentDeclRe, QStringLiteral(";"));
              tag.replace(styleSpan.m_valStart, styleSpan.m_valEnd - styleSpan.m_valStart,
                          curStyle);
            }
            QString fixed = QString::number(binfo.m_textIndent, 'f', 7);
            while (fixed.contains(QLatin1Char('.')) && fixed.endsWith(QLatin1Char('0'))) {
              fixed.chop(1);
            }
            if (fixed.endsWith(QLatin1Char('.'))) {
              fixed.chop(1);
            }
            tag =
                appendStyleDecl(tag, curAttrStart, QStringLiteral("text-indent:%1px;").arg(fixed));
          }
          if (binfo.m_isBlockquote) {
            tag = addClassToTag(tag, curAttrStart, QStringLiteral("vte-blockquote"));
          }
        }
      } else if (tagName == QLatin1String("pre")) {
        preRewrittenToP.append(false);
      } else if (tagName == QLatin1String("p")) {
        pRewrittenToPre.append(false);
      }
    } else if (tagName == QLatin1String("pre")) {
      preRewrittenToP.append(false);
    } else if (tagName == QLatin1String("p")) {
      pRewrittenToPre.append(false);
    }

    // Check for inline span font-family sentinel.
    if (tagName == QLatin1String("span") &&
        findAttribute(tag, nameIdx, QStringLiteral("style"), styleSpan) &&
        styleSpan.m_valStart >= 0) {
      QString style = tag.mid(styleSpan.m_valStart, styleSpan.m_valEnd - styleSpan.m_valStart);
      const auto famMatch = sentinelFamRe.match(style);
      if (famMatch.hasMatch()) {
        const QString sentinel = famMatch.captured(1);
        auto it = spanBySentinel.constFind(sentinel);
        if (it != spanBySentinel.constEnd()) {
          if (it->m_hasOrigFamilies && !it->m_origFamilies.isEmpty()) {
            QStringList quoted;
            for (const auto &f : it->m_origFamilies) {
              quoted.append(QLatin1Char('\'') + escapeHtmlAttr(escapeCssSingleQuoted(f)) +
                            QLatin1Char('\''));
            }
            const QString restored =
                QStringLiteral("font-family:") + quoted.join(QLatin1Char(',')) + QLatin1Char(';');
            style.replace(famMatch.capturedStart(), famMatch.capturedLength(), restored);
          } else {
            style.remove(famMatch.capturedStart(), famMatch.capturedLength());
          }

          if (it->m_explicitPtSize > 0.0 && !hasFontSizeRe.match(style).hasMatch()) {
            QString trimmed = style.trimmed();
            if (!trimmed.isEmpty() && !trimmed.endsWith(QLatin1Char(';'))) {
              style.append(QLatin1Char(';'));
            }
            style.append(QStringLiteral(" font-size:%1pt;").arg(it->m_explicitPtSize));
          }

          tag.replace(styleSpan.m_valStart, styleSpan.m_valEnd - styleSpan.m_valStart, style);

          if (it->m_isInlineCode) {
            tag = addClassToTag(tag, nameIdx, QStringLiteral("vte-inline-code"));
          }
        }
      }
    }

    result.append(tag);
  }

  return result;
}
} // namespace

QString RichTextHtmlCodec::toHtml(const QTextDocument *p_doc) {
  if (!p_doc) {
    return QString();
  }
  std::unique_ptr<QTextDocument> copy(p_doc->clone());
  return exportOwnedDocumentToHtml(copy.get());
}

QString RichTextHtmlCodec::selectionToHtml(const QTextCursor &p_cursor) {
  if (p_cursor.isNull() || !p_cursor.hasSelection() || !p_cursor.document()) {
    return QString();
  }
  const QTextDocumentFragment frag(p_cursor);
  if (frag.isEmpty()) {
    return QString();
  }
  QTextDocument tmp;
  tmp.setDefaultFont(p_cursor.document()->defaultFont());
  QTextCursor ins(&tmp);
  ins.insertFragment(frag);
  // When an ordinary (non-table-cell-range) selection starts at a nonzero document position,
  // Qt's QTextCursor::insertFragment() does not transfer the leading block's QTextBlockFormat
  // onto tmp's first block (for both single-block and multi-block selections). Restore it
  // unless tmp's first block is a table/frame boundary created by a multi-cell table selection.
  const int lo = p_cursor.selectionStart();
  const QTextBlock startBlock = p_cursor.document()->findBlock(lo);
  // Only restore when the leading block is a code block (the case where Qt's
  // fragment copy drops our custom code-block properties on nonzero-offset starts),
  // preserving Qt's own list/objectIndex remapping on non-code leading blocks.
  if (startBlock.isValid() && !p_cursor.hasComplexSelection() &&
      startBlock.blockFormat().boolProperty(c_richTextCodeBlockProperty)) {
    const QTextBlock firstTmpBlock = tmp.firstBlock();
    if (firstTmpBlock.isValid() && tmp.rootFrame()->childFrames().isEmpty()) {
      QTextBlockFormat restored = startBlock.blockFormat();
      const int tmpObjectIndex = firstTmpBlock.blockFormat().objectIndex();
      if (tmpObjectIndex >= 0) {
        restored.setObjectIndex(tmpObjectIndex);
      } else {
        restored.clearProperty(QTextFormat::ObjectIndex);
      }
      QTextCursor bcur(firstTmpBlock);
      bcur.setBlockFormat(restored);
    }
  }
  return exportOwnedDocumentToHtml(&tmp);
}

QString RichTextHtmlCodec::normalizePastedHtml(const QString &p_html) {
  if (p_html.isEmpty() || !p_html.contains(QLatin1String("font-size"), Qt::CaseInsensitive)) {
    return p_html;
  }

  QString out;
  out.reserve(p_html.size());
  bool modified = false;

  const int len = p_html.size();
  int pos = 0;
  while (pos < len) {
    const int lt = p_html.indexOf(QLatin1Char('<'), pos);
    if (lt < 0) {
      out.append(QStringView(p_html).mid(pos));
      break;
    }
    if (lt > pos) {
      out.append(QStringView(p_html).mid(pos, lt - pos));
    }

    if (QStringView(p_html).mid(lt).startsWith(QStringLiteral("<!--"))) {
      const int close = p_html.indexOf(QStringLiteral("-->"), lt + 4);
      const int end = (close < 0) ? len : (close + 3);
      out.append(QStringView(p_html).mid(lt, end - lt));
      pos = end;
      continue;
    }

    const int gt = findTagEnd(p_html, lt);
    if (gt < 0) {
      out.append(QStringView(p_html).mid(lt));
      break;
    }

    QString tag = p_html.mid(lt, gt - lt + 1);
    pos = gt + 1;

    int nameIdx = 1;
    bool isClosing = false;
    if (nameIdx < tag.size() && tag.at(nameIdx) == QLatin1Char('/')) {
      isClosing = true;
      ++nameIdx;
    }
    if (isClosing || (nameIdx < tag.size() && (tag.at(nameIdx) == QLatin1Char('!') ||
                                               tag.at(nameIdx) == QLatin1Char('?')))) {
      out.append(tag);
      continue;
    }

    const int nameStart = nameIdx;
    while (nameIdx < tag.size() && !tag.at(nameIdx).isSpace() &&
           tag.at(nameIdx) != QLatin1Char('>') && tag.at(nameIdx) != QLatin1Char('/')) {
      ++nameIdx;
    }
    const QString tagName = tag.mid(nameStart, nameIdx - nameStart).toLower();
    const bool isSelfClosing = tag.endsWith(QStringLiteral("/>"));

    if (!isSelfClosing &&
        (tagName == QLatin1String("script") || tagName == QLatin1String("style"))) {
      out.append(tag);
      const QString closePat = QStringLiteral("</") + tagName;
      const int closeIdx = p_html.indexOf(closePat, pos, Qt::CaseInsensitive);
      if (closeIdx < 0) {
        out.append(QStringView(p_html).mid(pos));
        pos = len;
        break;
      }
      const int closeGt = findTagEnd(p_html, closeIdx);
      if (closeGt < 0) {
        out.append(QStringView(p_html).mid(pos));
        pos = len;
        break;
      }
      if (tagName == QLatin1String("style")) {
        const QString cssBody = p_html.mid(pos, closeIdx - pos);
        const QString cleanedCss = stripPixelFontSizeFromCss(cssBody);
        if (cleanedCss != cssBody) {
          modified = true;
        }
        out.append(cleanedCss);
        out.append(QStringView(p_html).mid(closeIdx, closeGt + 1 - closeIdx));
      } else {
        out.append(QStringView(p_html).mid(pos, closeGt + 1 - pos));
      }
      pos = closeGt + 1;
      continue;
    }

    const QString cleanedTag = (tagName == QLatin1String("body"))
                                   ? stripFontSizeFromStyleAttr(tag, nameIdx)
                                   : stripPixelFontSizeFromStyleAttr(tag, nameIdx);
    if (cleanedTag != tag) {
      modified = true;
    }
    out.append(cleanedTag);
  }

  return modified ? out : p_html;
}

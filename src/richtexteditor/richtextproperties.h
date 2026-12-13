#ifndef RICHTEXTPROPERTIES_H
#define RICHTEXTPROPERTIES_H

#include <QTextFormat>

namespace vte {
// Custom QTextFormat::UserProperty keys for VRichTextEditor semantic state.
// Keep distinct from 0x5654..0x5657 (concealment / cursor-line / syntax selection).
constexpr int c_richTextInlineCodeProperty = QTextFormat::UserProperty + 0x5700;
constexpr int c_richTextBlockquoteProperty = QTextFormat::UserProperty + 0x5701;
constexpr int c_richTextCodeBlockProperty = QTextFormat::UserProperty + 0x5702;
constexpr int c_richTextCodeBlockLanguageProperty = QTextFormat::UserProperty + 0x5703;
constexpr int c_richTextExplicitFontSizeProperty = QTextFormat::UserProperty + 0x5704;
} // namespace vte

#endif // RICHTEXTPROPERTIES_H

# Markdown editor internals

This guide describes the current cmark-based `VMarkdownEditor` implementation for
contributors. It follows an edit from parsing through source highlighting, folding, and
in-place preview painting, with particular attention to `TextDocumentLayout` and preview
resource lifecycles.

For the public project overview, see [README](../README.md). The
[PEG highlighter guide](peg-markdown-highlight.md) and
[cmark replacement gap analysis](cmark-replacement-gap-analysis.md) describe historical
implementation and migration context; they are not descriptions of the current pipeline.

## Component map

`VMarkdownEditor` specializes `VTextEditor`. Its constructor creates the Markdown-specific
components in this order:

| Component | Construction and ownership | Role |
|-----------|----------------------------|------|
| `DocumentResourceMgr` | `VMarkdownEditor::m_resourceMgr`, `QScopedPointer` | Maps preview resource names to `QPixmap` values. |
| `TextDocumentLayout` | Installed on the `QTextDocument` | Lays out source text, preview space, folded blocks, markers, and cursor. |
| `EditorMarkdownHighlighter` | `QScopedPointer` adapter | Gives `MarkdownHighlighter` access to editor state. |
| `KSyntaxCodeBlockHighlighter` | QObject-managed | Highlights fenced-code source through an editor-owned `SyntaxHighlighting` context. |
| `MathBlockHighlighter` | QObject-managed | Shares that context, with independent/reset grammar state, for display-math source. |
| `MarkdownHighlighter` | `m_highlighter`, QObject-managed | Schedules cmark parsing, applies source formats, and emits semantic regions. |
| `EditorPreviewMgr` | `QScopedPointer` adapter | Gives `PreviewMgr` access to the document, layout, resources, base path, and editor. |
| `PreviewMgr` | QObject-managed | Converts image regions or host pixmaps into per-block preview metadata. |
| `MarkdownFoldingProvider` | `QScopedPointer` | Converts semantic folding regions into `TextFolding` ranges. |

`setupDocumentLayout()`, `setupSyntaxHighlighter()`, and `setupPreviewMgr()` establish this
graph. `MarkdownHighlighter::foldingRegionsUpdated` is then connected to
`MarkdownFoldingProvider::updateFoldingRegions()`.

### Configuration

The Markdown-specific configuration is in `MarkdownEditorConfig`:

| Field or method | Effect |
|-----------------|--------|
| `m_inplacePreviewSources` | Enables the `ImageLink`, `CodeBlock`, `Math` and/or `Table` preview sources. The first three are enabled by default; `Table` is opt-in, because its sheet writes back to the document. |
| `m_concealRules` | Typed per-kind rules. URL shortening and syntax hiding are both opt-in. An empty rule set disables concealment. |
| `m_constrainInplacePreviewWidthEnabled` | Allows block preview images to shrink to the text layout width. |
| `m_mathHighlightSyntax` | Selects LaTeX (default) or Typst source syntax independently of math typesetting. |
| `m_autoFoldPreviewedBlocksEnabled` | Folds a foldable region as soon as it first gets a valid in-place preview. Default on. See [Preview driven folding](#preview-driven-folding). |
| `VMarkdownEditor::setInplacePreviewEnabled()` | Temporarily enables or disables configured preview sources. |

`VMarkdownEditor::setConfig()` reapplies the base editor configuration, Markdown/native syntax
themes, math syntax, preview width/sources, concealment, line spacing and space width. Theme
or math-syntax changes invalidate both provider and applied-format caches, then rehighlight
the existing parse without changing source, undo history, cursor or parse identity.

## Edit-to-semantics pipeline

The current parser is the bundled cmark implementation, reached through
`md::walkAndConvert()` and the AST adapter. No current class in this path has a `Peg` prefix.

```
QTextDocument::contentsChange                         GUI thread
  |
  v
MarkdownHighlighter::handleContentsChange()
  |  increment m_timeStamp; restart adaptive timers
  |
  +--> startFastParse() --> md::walkAndConvert()      GUI thread
  |      partial range, at most 15 blocks
  |      per-block highlight units only
  |
  +--> startParse() --> MarkdownParser
         |
         +--> one of two MarkdownParserWorker threads
                |
                +--> cmark parse and AST walk
                +--> MarkdownParseResult
                         |
                         v
                 handleParseResult()                  GUI thread
                         |
                         +--> block formats and states
                         +--> code/math source highlight
                         +--> image/header/table/math signals
                         +--> folding regions
```

`handleContentsChange()` increments `m_timeStamp` for a real character change. Fast parsing
runs synchronously after an adaptive delay: 100 ms during rapid typing and initially 50 ms for
other eligible edits. A successful fast parse sets the next interval to 0 ms for a range of at
most five blocks or 30 ms for a larger eligible range. It expands around the edit without exceeding
15 blocks. Fast mode asks `walkAndConvert()` only for per-block `HLUnit` data, not semantic
region vectors.

Full parsing starts from a 150 ms timer, except for the initial immediate parse. `MarkdownParser`
owns exactly two `MarkdownParserWorker` threads. A new request replaces the pending request. If
both workers are busy, one is asked to stop; cancellation is cooperative after
`walkAndConvert()` returns rather than interrupting cmark itself.

`walkAndConvert()` parses with the effective `MarkdownParseConfig::m_parseOptions`, walks
the AST once, and produces both
per-block highlight units and semantic regions. cmark reports one-based lines and byte-based
columns. `LineOffsetTable` converts those positions into Qt UTF-16 positions, including
two-`QChar` surrogate pairs, before document-global offsets are formed.

The effective parse profile reaches both full and fast parses, list helpers and table snippets.
Standalone callers retain `CMARK_OPT_DEFAULT`; VNote opts into the viewer feature union.
`HighlighterConfig::m_mathExtEnabled` and `isMathEnabled()` separately gate downstream math signals.

Full parse results can retain a shared immutable `MarkdownDocument` on demand. The highlighter
accepts it only for its exact source generation/profile and exposes it through `currentDocument()`
and `documentReady`. `requestDocument()` joins pending work rather than forcing synchronous
highlighting. Retention is normally disabled for EditOnly. Direct document parsing and HTML
rendering omit editor projections; render-only option changes can reuse the same tree.

`MarkdownHighlighter::handleParseResult()` rejects a result whose timestamp no longer matches
the document. A current result updates `TextBlockData`-backed highlight state, code-block user
states, source highlighting, and semantic signals. In particular:

- `imageLinksUpdated` carries image regions to the internally connected `PreviewMgr`.
- `codeBlocksUpdated`, `mathBlocksUpdated`, `headersUpdated`, and `tableBlocksUpdated` expose
  semantic data but do not themselves create rendered previews.
- `headersUpdated` carries only the heading *regions* (`ElementRegion`). `headingsUpdated`
  additionally publishes typed `md::HeadingInfo` per heading — level plus the AST-derived
  rendered title and slugify input — so a host can build an outline without re-parsing the
  source lines. Both are emitted from the same accepted result.
- `foldingRegionsUpdated` refreshes `MarkdownFoldingProvider`.

## Preview model

In the note's source document, rendered previews are side metadata and pixmaps. They do not
insert document characters or replace editable Markdown. Interactive table sheets use a separate
document with transient image objects, as described below.

```
cmark image regions                   host-rendered code/math
        |                                  PreviewItem pixmaps
        v                                          |
MarkdownHighlighter::imageLinksUpdated             |
        |                                          v
        +-----------------------> PreviewMgr <-----+
                                      |
                         resource name + QPixmap
                                      v
                            DocumentResourceMgr
                                      |
                       PreviewData / BlockPreviewData
                                      v
                  TextBlockData (QTextBlockUserData)
                                      |
                 TextDocumentLayout computes geometry
                                      v
           BlockLayoutData: block rect, offset, images, markers
                                      |
                                      v
                              QPainter output
```

`TextBlockData` is owned by `QTextDocument` through `QTextBlockUserData`. It holds shared
`BlockPreviewData` and `BlockLayoutData` objects alongside highlighting, folding, and spell-check
state. `BlockPreviewData` owns its `PreviewData` pointers, and each `PreviewData` owns one
`PreviewImageData`. `BlockLayoutData` stores derived geometry: the block rectangle, document Y
offset, image paint rectangles, resource names, backgrounds, and marker lines. Its submitted
block-local conceal ranges and source revision are persistent state, separate from that cache.

`DocumentResourceMgr` is only a `QHash<QString, QPixmap>`. Preview timestamps live in
`PreviewData` and `PreviewMgr::PreviewSourceData`, where they identify the latest update and
resource use for each source.

### Preview sources

`PreviewData::Source` has three values: `ImageLink`, `CodeBlock`, and `MathBlock`. There is no
diagram-specific preview source or signal. A host may represent a rendered diagram as a generic
code-block `PreviewItem` when that contract fits.

Only image links are connected end to end inside `VMarkdownEditor`:

```
MarkdownHighlighter::imageLinksUpdated
  -> PreviewMgr::updateImageLinks

PreviewMgr::requestUpdateImageLinks
  -> MarkdownHighlighter::updateHighlight
```

`PreviewMgr::updateCodeBlocks()` and `updateMathBlocks()` accept host-produced `PreviewItem`
vectors, but the editor does not connect an internal renderer to those slots. Likewise,
`requestUpdateCodeBlocks()` and `requestUpdateMathBlocks()` require host connections if refreshes
are expected.

### Interactive table-cell highlighting

The opt-in table sheet is a live `QTextDocument`, separate from the note's source
highlighting. `TablePreview` snapshots carry text, grid and source metadata, but no
resolved character formats. `TablePreviewDocument` highlights each origin's current
single-line Markdown through `md::parseInlineSnippet()` and the editor's shared
`md::resolveFormatRuns()` precedence rules. The same parse also identifies image and math spans.

Each table caches typed snippet results by exact live source text, including empty parse
results. Duplicate texts share an entry; entries absent from the live grid are pruned.
Rebuilds retain matching entries. A coherent cell edit refreshes synchronously before
source commit; structural changes repaint the final grid while reusing unchanged text.
Physical formatting is restored even for a byte-identical replacement. Resetting the
first block uses `QTextTableCell::setFormat()` so Qt's row/column spans survive.

`MarkdownHighlighter::getSyntaxStyles()` supplies the existing zoom-adjusted vector.
`syntaxStylesChanged()` schedules the host's blocked-aware publication drain, which
restyles realized tables and invalidates their measurements without rebuilding cells
or moving the caret. Style-only changes reuse cached units. Empty style vectors leave the
baseline alignment/header formatting; inline preview validation can still parse typed spans.

For Markdown-backed HTML tables, decoded `vte-md` payloads remain authoritative;
comment-less cells in a backed table are Markdown too. One malformed payload leaves
the whole table HTML-only and unhighlighted. Covered slots, empty cells and unexpected
multiline text do no snippet work. Full note parses and unrealized tables do none either.

### Inline images and math in table sheets

For Markdown pipe tables, `PreviewMgr::previewDataUpdated()` publishes complete image/math
records after updating source resources. `InteractivePreviewHost` copies those records and
pixmaps synchronously, validates the live source revision and cell offsets, and supplies
`TableCellInlinePreview` records to realized sheets. Enable `Table` together with `ImageLink`
and/or `Math`; applications keep their existing `updateMathBlocks()` renderer connection.
There is no separate sheet base path, network loader, or resource reader.

The sheet installs tagged `QTextImageFormat` objects beside the corresponding source spans.
Its source projection excludes only those decorations from editing, clipboard output,
serialization and undo; an authored object-replacement character remains source text. Input-mode
and IME edits suspend and revalidate decorations without committing presentation-only changes.
HTML tables, including pipe tables converted by merging cells, remain source-only for these
inline previews.

Clearing previews or disabling a source invalidates captured copies and pending bindings.
A clear remains pending even if fresh data arrives before a guarded operation or IME transaction
finishes. Publication generations prevent reentrant callbacks from replaying stale copied data.
The existing exclusive `setResourceReader()` policy therefore also governs table resources;
revoking it must not leave a copied image available for later revalidation.

Table image actions emit `VMarkdownEditor::imageInsertionRequested(requestId, selectedText)`.
The application completes the captured target with
`completeImageInsertion(requestId, singleLineImageReference)` or calls
`cancelImageInsertion(requestId)`. Completion is one-shot and validates the original cell even
when a dialog or asynchronous upload moved focus. Rejection never falls back to the source
cursor. Embedded data URLs must be inline references, not separate reference definitions.

## Image preview lifecycle

### Region to resource

`PreviewMgr::buildImageLinksForLayout()` joins the parsed image links with the layout
information only the live document supplies. For a multiline image construct, preview metadata
is attached to the final `QTextBlock`; its start is clamped to that block, while indentation
padding is calculated from the first block. The whole construct is blockwise only when
everything before it on the first block and after it on the last block is whitespace. Otherwise
it is inline.

The destination is not re-extracted from the source text. The highlighter publishes
`md::ImageLinkInfo` — region, cmark-resolved destination, and the declared `=WxH` size — and
`PreviewMgr` consumes that directly, so escaped (`a\_b.png`), angle-bracketed (`<a b.png>`) and
entity-encoded (`a&amp;b.png`) destinations all resolve. Backslash-containing destinations are
still explicitly rejected after cmark's unescaping, which leaves Windows-style
`vx_images\a.png` rejected while `a\_b.png` resolves to `a_b.png`; use `/` for local paths.

A destination whose resolved value is empty is skipped. A reference-style image has no
destination span, but its resolved destination is known, so it previews like any other.

> This used to be a regex re-extraction via `MarkdownUtils::fetchImageLinkUrl()`. Removing the
> `=WxH` group from that expression did not make it ignore the size token — it made it fail to
> match, and every sized image silently lost its preview for three and a half months.
> `tests/utils/test_image_parser_drift.cpp` in vnote now fails the build on any string literal
> that looks like an image-link regular expression.

`MarkdownUtils::linkUrlToPath()` returns an empty I/O path for a relative destination without
an explicit base; it must not resolve that destination against the process working directory.
With a base, it checks encoded and decoded candidates and returns a base-path-qualified local
path only when one already exists. Otherwise it converts the original destination through
`QUrl`. Preview resource identity is separate from I/O permission: an empty I/O path still
allows the parsed destination to identify bytes supplied by the application.

Resource lookup follows this order:

1. Reuse an existing pixmap keyed by the short destination and declared size.
2. Ask the resource reader using the parsed destination. An exclusive reader's failure,
   including a revoked/empty reader, is terminal; no seed, file, or network lookup follows.
3. If the nonempty resolved I/O path exists according to `QFileInfo`, load it as local data
   or a pixmap.
4. Use bytes handed over through `seedImageData()`, keyed by the resolved path or, when that
   path is empty, the `QUrl`-normalized parsed destination. Rootless seeds never authorize
   filesystem access, even when a same-named image exists in the working directory.
5. On a seed miss, an empty I/O path is terminal. Otherwise pass the path to
   `NetworkAccess::requestAsync()`, without resolving a relative URL against a network base.

Changing the resource-reader policy clears cached resources, seeds, and pending downloads.
Exclusive policies reject new seeds as well, so reseeding cannot bypass revocation.

There is no dedicated qrc loader branch in `PreviewMgr`; a value not accepted by the file check,
including the commented `qrc://` case, follows the asynchronous request path.

Loaded image-link pixmaps are scaled by `MarkdownUtils::scaleImage()` using
`TextEditorConfig::m_scaleFactor`. `PreviewMgr::imageResourceSize()` divides the stored pixel
size by the same scale factor so layout uses logical dimensions. This is configured editor
scaling, not a separate device-pixel-ratio query in the preview manager.

### Metadata and cleanup

For each accepted image, `PreviewMgr` adds a resource name to the source's timestamp map and
inserts `PreviewData` into the final block's `BlockPreviewData`. It removes source entries whose
timestamp does not match the current update, removes resources not marked during that update,
and relayouts affected blocks. `EditorPreviewMgr` forwards relayout to `TextDocumentLayout`,
updates the indicators border, and then `PreviewMgr` restores cursor visibility.

Network completion adds a successfully decoded pixmap and emits `requestUpdateImageLinks()`,
which triggers a new highlighter update and image-preview pass.

## TextDocumentLayout

`TextDocumentLayout` is a `QAbstractTextDocumentLayout` specialized for plain editable blocks
plus side-metadata previews. It maintains document width and height from cached per-block
rectangles rather than embedding preview objects in the document.

The optional `VTypstEditor` is also a consumer of the existing `WidgetPreviewSpec`
reservation API. Its source editor installs this layout with an empty, lifetime-owned
`DocumentResourceMgr`; a Typst-only host reserves inline-above-line/block-after-source
space for compiled image cards and follows the layout's busy/idle publication contract.
A narrow inline source span can opt into `WidgetPreviewSpec::m_fullWidth`: it reserves
an exclusive band above its owning visual line, but the finite widget rectangle starts
at the source span's X, not the line margin. With wrapping, preferred width is clamped
to the remaining line width; with `QTextOption::NoWrap`, its right edge contributes to
the scrollable document width. A positive page width alone does not imply wrapping.
`inlinePlacementWidth()` optionally returns the same source X used during layout, so
host measurement and assigned geometry agree. The marker stays on the exact source
span. Ordinary inline reservations keep their shared span-aligned band; block placement
ignores the flag.
This shares geometry, not Markdown parsing or host behavior: Typst does not use the
Markdown preview model, painted-preview pipeline, or interactive table/source-rewriting
host. No Typst preview kind is added to the Markdown preview enums.

### Block geometry and wrapping

Each visible block gets a `QTextLayout`. The available line width starts from
`QTextDocument::pageSize().width()` minus margins and cursor allowance. If page width is not
positive, the effective width is unbounded. Every block wraps, including the blocks of a parsed
table: suppressing wrapping there glitched while the table preview widget was being edited.

Layout is lazy when a caller asks for an uncached `blockBoundingRect()`: the block is laid out
and preceding offsets are established as needed. `BlockLayoutData::m_rect` is block-local;
`m_offset` is its document Y position. Document height is the last block's bottom, while width is
the maximum cached block width.

Folding keeps only the first `QTextBlock` visible: inclusive source range `[first, last]`
hides `(first, last]`, including the closing fence or final table row. Visible-line conversion
uses the same interval. An invisible block receives an empty text layout, line count zero,
and a non-null rectangle with zero height. The non-null width preserves `BlockLayoutData`
sentinel semantics while letting following blocks share its Y position.

### Source-preserving inline concealment

`MarkdownEditorConfig::m_concealRules` is the single selection and configuration table.
Missing kinds are disabled; `clear()` disables all concealment. `set()` rejects an invalid
kind/operation pairing. The default table is empty, so URL shortening and syntax hiding
are disabled. Opt into `ImageUrl`, `LinkUrl` or `ReferenceUrl` with `set(kind)` or an explicit
`MarkdownConcealShortenDestination{}`: threshold 20, five retained prefix graphemes, three
U+00B7 middle dots and twelve retained suffix graphemes (20 total). For example,
`abcdefghijklmnopqrstuvwxyz` displays as `abcde···opqrstuvwxyz`. A destination must exceed
both the threshold and the compact spelling's grapheme count; 20 graphemes stay visible
and 21 shorten. Negative thresholds act as zero; invalid lengths or multiline replacements
leave the source visible.

`setPreset(MarkdownConcealPreset)` replaces the complete rule set and resets its options:

| Preset | Syntax markers | Link syntax | URL shortening |
|--------|----------------|-------------|----------------|
| `Passive` | Always visible | Visible | `LinkUrl`, `ImageUrl`, `ReferenceUrl` |
| `Moderate` | Hidden away; reveal on caret entry | Hidden; reveals on caret entry | `ImageUrl`, `ReferenceUrl`; **not** `LinkUrl` |
| `Aggressive` | Persistently hidden | Hidden; reveals on caret entry | `ImageUrl`, `ReferenceUrl`; **not** `LinkUrl` |

Moderate and Aggressive conceal emphasis, strong, strike, mark, inline code, headings and inline
formula markers. Moderate reveals the complete group when the caret is in its content or markers,
including both source boundaries; it never forces markers to stay hidden or skips them during
cursor navigation. Moderate is the demo default. Aggressive keeps those markers hidden while editing.
Both leave link destinations unshortened when their link syntax reveals.
All presets use the default shortening rule above. Applying any preset discards previous
custom rules/options; `set()` and `remove()` afterward can customize the chosen rules. No preset
is selected by default, and `clear()` still disables concealment. To update a live editor:

```cpp
config->m_concealRules.setPreset(MarkdownConcealPreset::Moderate);
editor->setConfig(config);
// Or keep syntax markers hidden while editing:
config->m_concealRules.setPreset(MarkdownConcealPreset::Aggressive);
editor->setConfig(config);
// Or choose URL shortening only:
config->m_concealRules.setPreset(MarkdownConcealPreset::Passive);
editor->setConfig(config);
```

Syntax kinds are opt-in. `set(kind)` installs the kind's default rule: the marker
kinds below use `MarkdownConcealHideSyntax{true}` (`m_keepHidden`), while `LinkSyntax`
keeps reveal-on-entry. The two-argument `set(kind, rule)` selects an explicit policy;
`MarkdownConcealHideSyntax{false}` (also the default-constructed value) retains the
revealable behavior for any syntax kind:

| Kind | Concealed source | Visible content |
|------|------------------|-----------------|
| `EmphasisMarkers`, `StrongMarkers` | Matched opening/closing `*` or `_` runs | Emphasized text |
| `StrikethroughMarkers`, `MarkMarkers` | Matched `~~` or `==` delimiters | Formatted text |
| `InlineCodeMarkers` | Actual matched backtick runs, of any accepted length | Original code contents |
| `LinkSyntax` | Opening `[` and the complete closing/destination or reference suffix; explicit autolinks hide only `<` and `>` | Link label or autolink destination; image syntax is not included |
| `HeadingMarkers` | ATX opening hashes/separator and any recognized closing hash suffix/separator | Heading text, indentation and section numbers; Setext underlines are untouched |
| `InlineFormulaMarkers` | `$...$` or single-line `$$...$$` delimiters | Formula source, not a new rendered preview; multiline math blocks are untouched |

For example, opt into heading and formula markers while leaving URL shortening disabled:

```cpp
config->m_concealRules.set(MarkdownConcealElement::HeadingMarkers);
config->m_concealRules.set(MarkdownConcealElement::InlineFormulaMarkers);
```

`MarkdownHighlighter::concealRangesUpdated()` publishes timestamp-matched full-parse
`md::ConcealRanges` snapshots: flat element descriptors plus exact syntax spans, in absolute
half-open UTF-16 positions. `getConcealRanges()` is empty while the complete result is stale.
URL candidates retain their raw destination extents, including unused/duplicate reference
definitions and HTML image `src` values. Syntax recognition belongs to cmark, not a second
Markdown parser. Escaped/unmatched delimiters, comments, raw-text HTML contents and syntax
inside code do not become marker candidates; enabled grammar extensions remain authoritative.

Full editor projections opt into cmark's `CMARK_OPT_SOURCE_SYNTAX` only while at least one
syntax rule is selected. URL-only, disabled, fast and render-only paths avoid this metadata.
Changing syntax-rule demand retires stale projection generations without changing source or
the host grammar profile. The parser records exact
per-line input mappings and consumed syntax bytes at recognition, including container prefixes,
tabs, table cells and multiline spans. The adapter verifies those bytes and grapheme boundaries
before publication. Stripped indentation and paragraph separators are never hidden by a
multiline suffix. The internal projection option does not change the immutable document's
host grammar/profile identity.

The editor translates selected policies into a generic `TextDocumentLayout::ConcealSnapshot`.
Each group owns a source extent, a reveal region, optional compact formatting/tooltip and a
slice of replacement runs. Each run replaces an exact block-local source span with arbitrary
single-line text, including an empty string or text longer than its source. Groups may span
blocks; neither source nor replacement may consume or introduce a paragraph separator.
Shortening thresholds and delimiter recognition never enter the layout engine.

A group is not concealed if its replacements and surviving source would be empty after trimming
Unicode whitespace. Empty headings (`# `), empty-label links (`[](https://aa.com)`) and
whitespace-only code spans therefore keep their source visible, even with persistent rules.
This check is per element/group, not per paragraph; a multiblock group with visible content
elsewhere can still hide a whole paragraph. Eligibility is cached on publication and body edits,
not recomputed on caret movement. Dormant groups retain ownership so inserting nonblank content
can restore concealment before the next parse. Source text and undo history are unchanged.

For revealable rules, the caret reveals an entire group on entering its reveal region or any
run. These syntax groups also reveal at their exclusive end, including at EOF; URL groups retain
their half-open boundary behavior. Selection alone does not reveal a
group. IME preedit uses its source anchor and the same reveal boundaries: composing inside a
multiblock group reveals all its runs, but unrelated groups on that line stay concealed.
Conceal overlays and glyph patches account for Qt's temporary UTF-16 preedit insertion;
source ownership remains unchanged. A nonempty replacement hit maps to its source start
(including preedit in Qt's native hit-test coordinates); zero-width boundaries use visible
neighbor affinity and an exclusive-end fallback. Completely hidden paragraphs retain an
editable line height. Copy and search remain source-based.

Persistent groups (`m_keepHidden`) stay hidden during caret entry and IME composition.
An insertion caret immediately before the first closing marker of a connected hidden cluster
stays inside through source edits and full-parse publication. Slow typing from `**|**` therefore
produces `**bold|**`, not `**b**old`. Fuzzy mouse hits at that collapsed boundary prefer the same
inside position; opening-only spans, character hits and URL replacements are unchanged.

In `**bold**a`, a right-edge click and completed insertion-caret navigation choose position 6.
Left from 9 visits 6 then 5; Right from 5 visits 6 then 9. Word, vertical and line-end movement
use the same first-closer policy. Vi `a` on `d` and `i` on the following plain `a` both enter at
6; `A`/`I` resolve their insertion destinations too. Normal/Visual/Replace character carets
still rest on visible characters. Later closers in a nested cluster are not stable inside
positions; at adjacent formatted spans the first closer wins.

The existing bold action (`Ctrl+B` when bound by the host) explicitly skips to 8. That outside
position survives typing and publication; no-op keys and ordinary Insert/Overwrite toggles
do not revoke it. Backspace retains the
starting side: deleting backward from outside does not resume formatting, including in Vi
Insert mode. Character traversal still steps once per visible gap, canonicalizing to the outside
before stepping; only the final insertion caret prefers inside. Starting a Shift selection
canonicalizes its anchor before taking the visible step, so Shift+Right from 6 selects only `a`,
not the hidden `**`. Selection endpoints never receive the insertion preference.

`MarkdownConcealRules::hasPersistentSyntaxRules()` derives cursor amendment from configured
`HideSyntax.m_keepHidden` rules, not from a preset name or a nonempty parse. `VMarkdownEditor`
sets `VTextEdit::setCursorProjectionEnabled()` before configuration can reactivate an input mode.
Moderate, Passive, URL-only, reveal-on-entry-only and empty rules bypass navigation checkpoints and
move/normalization/replacement projection requests; ordinary URL reveal and hit testing remain
active. Standalone `VTextEdit` consumers must explicitly enable these optional hooks. Enabling
the flag alone does not move the cursor, and Markdown configuration owns its subsequent value.

For handled insertion-mode Left/Right moves, `VTextEdit` resolves the temporary destination before
installing it, so observers see the final inside caret rather than an intermediate outside caret.
A stack-only expected-install token skips only its first matching position-change normalization;
it is consumed before other receivers run. Nested cursor/source changes still receive Preserve.
Key completion skips repeated work only if source revision, position, anchor and mode still match.
Native word/vertical/line-end movement and Vi insertion commands retain the completion fallback,
including `i` without a position change. Typed edits and explicit formatting exits retain their
chosen source side; ordinary Insert/Overwrite toggles do not request inside affinity.

Mouse and keyboard share `persistentConcealClusterAt()`: a binary lookup over sorted, merged,
block-relative persistent spans. Each cluster stores its exclusive end and earliest closing
boundary, with that end included only for inside affinity. One lookup serves Skip, Preserve and
PreferInside; no text projection, document-wide search, parse or relayout is requested. Empty
indexes return immediately. Index vectors and generation stamps survive geometry resets. Accepted
snapshots and persistent ownership/activity changes invalidate the generation; the next query
rebuilds only that block from live groups and reuses capacity. Pure preceding-block shifts preserve
relative coordinates, and revealable URL/caret flips do not invalidate the index. The tradeoff is
retained per-block index storage and a possible rebuild on first use after invalidation; steady-state
lookup does not allocate or scan the block's groups.

IME preedit excludes keyboard inside preference, and mouse composition endpoints retain native
hit coordinates rather than jumping into an adjacent group. Coverage includes
`testPersistentConcealRuleSwitch`, `testPersistentConcealCursorPublication`,
`testPersistentConcealCursorReentrancy`, `testPersistentConcealIndexEdits`, the keyboard/shortcut
cases and the existing nested, selection, deletion and IME cases.

A movement's landing range is not its deletion range. The shared removal planner subtracts
persistent marker spans, includes wrappers whose last visible content is removed, and applies
reverse-order source edits in one undo block. Typed/pasted replacement preserves the wrapper
containing the insertion point. Empty heading cleanup also covers a single opening marker;
initially empty headings are not automatically deleted. Known disjoint edits are registered
before mutation and checked against Qt's coalesced notification and retained source bytes.

`MarkdownConcealController` owns source mutation; layout owns only coordinates and geometry.
Direct Qt/IME deletions queue exact marker-only source and its body gap independently of parse
snapshots. Cleanup waits for idle/composition completion, rechecks its source, and cancels on
restored content, changed marker bytes, reset or undo/redo replay. It joins the original undo
command only with matching history/revision evidence; otherwise a still-valid cleanup is a
separate undo step. Qt can report zero redo steps while its final command is redoable, so the
replay guard also tracks redo availability. Coverage: `testPersistentConceal*` in
`tests/test_markdowneditor`.

Nested empty hides combine without losing ownership; a containing hide suppresses an inner
replacement. Revealing the outer group allows independent inner rules to apply. Incompatible
partial replacements leave the implicated groups visible, not unrelated groups. Submission
always replaces the previous snapshot, and validation/shaping succeeds for every run of a
group or reveals the whole group. Source edits map untouched groups, including edits elsewhere
in the same block. Intersecting edits invalidate revealable groups. Persistent groups retain
unchanged marker bytes through visible-body edits and rebind their source/block coordinates;
unknown edits touching a marker invalidate its ownership instead. Unhandled dependency revisions
also invalidate the group. Unrelated edits and edits in already revealed groups retain the
same-height single-block layout fast path.

Qt coalesces IME commits and preedit formatting into a whole-paragraph replacement notification.
Before a source-changing IME event, the layout retains the exact event-derived edit and expected
paragraph text. It reduces that notification only when the source revision, block identity,
position, lengths and resulting text match. Repeated delimiters therefore never require a guessed
text diff. Preedit-only updates do not copy source; compound or multiblock replacements retain
conservative invalidation. Coverage: `testConcealIme*` in `tests/test_markdowneditor`, plus raster,
selection, hit-test and multiblock cases in `tests/test_markdownfolding`.

The canonical document-attached `QTextLayout` remains the sole geometry source. The Qt-private
adapter changes cached glyph advances/clusters, never source text or document formats; temporary
line-breaking attributes are restored after line creation. Busy transitions defer until safe,
and `concealmentChanged()` fires after complete geometry at the outermost idle boundary.
That passive notification refreshes cursor width, never scrolls or recenters the editor.
`concealCursorSettled()` separately completes caret-driven reveal/rehide after geometry is
ready, including the existing deferred cursor path. Only that navigation completion requests
cursor visibility and configured centering. A superseding deferred cursor owns completion;
no obsolete request may scroll after a newer caret arrives during layout.
Highlight completion is passive too: it refreshes cursor width and honors an owned heading
numbering viewport restoration, but never requests caret visibility or centering. A late
parse/highlight publication after scrolling or unfolding must not navigate back to the caret.

`Theme::ConcealedText` styles compact destinations, including retained ends. Syntax hiding keeps
ordinary syntax formats. Markdown source painting treats the tagged cursor-line background as
passive: actual syntax backgrounds (including mark and compact-destination fills) remain above
it, while selection/search and untagged explicit overlays retain their normal precedence.
This also applies with concealment disabled. Synthetic replacements never inherit full-width
selection geometry or cursor-line fill; an explicit cursor-line foreground still applies.
Hovering compact URL text shows its complete escaped raw source without changing selection or layout;
`concealedSourceAt()` excludes revealed/invalid groups and nearby whitespace. Configuration
reapplication preserves text and history. Builds require matching `Qt6::GuiPrivate` headers
and runtime kit; the private dependency is not exposed through public headers.

### Inline previews

Inline preview processing is selected when the first preview in a block is inline. Preview ranges
are mapped to `QTextLine` cursor X positions. The image is shrunk, preserving aspect ratio, to fit
both the source span width and the 400-pixel maximum inline height. The layout reserves image
height, marker thickness, and top/bottom padding before the corresponding source text line.

For an inline preview crossing wrapped lines, the starting line paints the image if its portion
contains at least half of the source range. Otherwise the next intersecting line paints it. Other
portions receive marker placeholders. Every image-bearing block also gets a vertical dashed
marker, while inline spans get horizontal dashed markers below their reserved image space.

### Block previews

A block preview is considered only when a block has exactly one preview and that preview is not
inline. It is placed below the source text using the producer-provided indentation padding. The
maximum width passed to preview sizing is the current `QTextLayout::boundingRect().width()`.

When `m_constrainInplacePreviewWidthEnabled` is false, the original logical size and padding are
used. When it is true and the image is wider than the available width after padding, the image is
scaled with `Qt::KeepAspectRatio`. If that available width is below 400 pixels, padding is dropped
and the image is scaled against the full text-layout width instead.

### Painting, selection, and hit testing

For each visible block, `draw()` paints in this order:

1. Block background.
2. Source text and selection formats through `QTextLayout::draw()`.
3. Preview pixmaps, including an optional forced background.
4. Preview marker lines.
5. Text cursor.

Selections remain text selections; preview metadata does not add selectable document content.
`PreviewImageData::contains()` is currently unused, and the layout has no preview-specific mouse
interaction. `hitTest()` ignores image rectangles and the requested `Qt::HitTestAccuracy`; it
maps the point through the block's text lines. A click in preview-only vertical space therefore
usually resolves near a source-line boundary rather than to an image object.

### Targeted relayout

Preview updates call `TextDocumentLayout::relayout(const OrderedIntSet &)`, preserving ascending
block order:

```
PreviewMgr identifies changed block numbers
  |
  v
EditorPreviewMgr::relayout()
  |
  +--> TextDocumentLayout::relayout(sorted blocks)
  |      |
  |      +--> clear and rebuild each touched block layout
  |      +--> update offsets for each discontinuous touched block
  |      +--> recompute document size
  |      +--> repaint from the first touched block's offset to document end
  |
  +--> VTextEditor::updateIndicatorsBorder()
  |
  v
PreviewMgr::ensureCursorVisible()
```

`updateOffsetAfter()` propagates a changed bottom offset through already laid-out following blocks
until it reaches an uncached block or an offset that is already correct. Recomputing each touched
block is necessary because the input set may be discontinuous.

## Source highlighting versus rendered previews

Source highlighting changes `QTextCharFormat` ranges for visible Markdown characters. Rendered
previews reserve layout space and paint pixmaps. The two contracts are independent.

### Fenced code source

`KSyntaxCodeBlockHighlighter` always uses the public `SyntaxHighlighting` component. It borrows
physical lines, skips fence indentation through views for grammar input, then maps UTF-16 token
ranges back to original line offsets. No complete source split/unindent copy is needed.

The context owns its repository on the editor thread. Common resolution preserves host custom
definitions, extension-first lookup, native aliases and per-language style overrides. Resolved
styles are shared with non-widget preview/export consumers; no browser is involved in source
highlighting. Theme snapshots fully load before worker dispatch; repositories and line State
never cross threads. Generated CSS uses fixed properties, native colors and stable style hashes.

Source-text LRUs and parsed/applied-format caches are invalidated together for theme or syntax
changes, including replacement of a theme file. Completions retain the document parse timestamp.
A pending parse obtains fresh tokens only when its matching result arrives. No highlighting
operation writes document text or creates an undo step.

### Display-math source

`MathBlockHighlighter` uses the same editor context and `m_mathHighlightSyntax`: LaTeX for
KaTeX/MathJax, Typst for Typst rendering. Each formula starts fresh grammar state; Markdown's
double-dollar delimiters are mapped to a borrowed single-dollar Typst view without moving
physical output offsets. Exact-source caches are invalidated when theme or syntax changes.
Only blockwise display formulas whose physical document lines exactly match parser text are
eligible. Indented/list-contained formulas that lost indentation are skipped, not misaligned.
Inline math and single-line display formulas keep their existing Markdown source formatting.
This formats source only, not a rendered math image.

### Rendered code and math

A host renderer supplies `QVector<QSharedPointer<PreviewItem>>` to
`PreviewMgr::updateCodeBlocks()` or `updateMathBlocks()`. Each item identifies its document and
block positions, padding, pixmap, resource name, optional background, and inline/blockwise mode.
This rendered-preview path is independent of native source highlighting.

## Contributor invariants

### Ranges and layout assumptions

`BlockPreviewData::insert()` keeps entries sorted by source range and non-overlapping. A new entry
deletes every intersecting entry, regardless of preview source. Exact image-data equality replaces
the complete old `PreviewData`; this normally refreshes its timestamp, but source is not part of
the equality comparison and can also change.

The layout has stricter assumptions than the data type expresses:

- If the first preview is inline, inline layout asserts that every preview it visits is inline.
- Block preview geometry is produced only when the block has exactly one non-inline preview.
- Producers should therefore avoid mixed inline/blockwise entries and multiple blockwise entries
  in one block.

### Resource identity

Image links use only the short destination string as their `DocumentResourceMgr` key. Changing the
editor base path, replacing a local file, or changing remote content while keeping that string can
reuse stale pixels.

Code and math resources use `QString::number(source) + "_" + PreviewItem::m_name`. If that key
already exists, `PreviewMgr::imageResourceNameForSource()` reuses it without replacing the
pixmap. A host must therefore change `PreviewItem::m_name` whenever rendered content changes.

### Timestamps and asynchronous work

Each preview source owns an increasing timestamp. A full update stamps all current block entries
and resource names, then deletes older entries for that source. This assumes producers submit the
complete current set, not a delta.

The network path has observed fragile cases:

- `m_urlMap` has one entry per resolved URL, so duplicate requests overwrite shared tracking.
- Failed downloads establish no explicit retry state; a later semantic refresh is needed to try
  again.
- Requests carry no preview timestamp or cancellation token. A response arriving after its source
  was removed can add a resource that is no longer tracked by the source's cleanup map.
- `PreviewMgr::checkBlocksForObsoletePreview()` has no internal caller.

Treat these as current implementation constraints, not API guarantees.

### Threads and ownership

cmark full-document parsing runs on `MarkdownParserWorker` threads and returns immutable result
data to the GUI thread. Fast parsing, `QSyntaxHighlighter` updates, `QPixmap` management, preview
metadata mutation, layout, and painting occur on the GUI side. Hosts should deliver rendered
`PreviewItem` updates to `PreviewMgr` on its owning thread.

Safe extension points are the public highlighter signals/slots for source HTML, the preview refresh
signals, and the `PreviewMgr::updateCodeBlocks()` / `updateMathBlocks()` pixmap slots. Although
`VMarkdownEditor::getDocumentResourceMgr()` exposes an incomplete pointer, its header is internal;
external consumers should normally use `findImageFromDocumentResourceMgr()` or `PreviewMgr`
instead of depending on that private type.

## Preview driven folding

`MarkdownFoldingProvider` owns both halves of this: it turns the parser's folding regions
into `TextFolding` ranges, and it decides the initial fold state of every region which has
a valid preview.

### Reconciliation

`TextFolding` stores numeric character anchors and block extents, never persistent
`QTextBlock` handles. A deleted handle can still pass `QTextBlock::isValid()`; neither that
check nor a plausible `blockNumber()` establishes surviving source identity. Edit deltas
move anchors with right insertion affinity and invalidate an endpoint inside the removed
half-open span. At `contentsChanged`, surviving ranges are reinserted into a sorted,
non-overlapping tree; deleted endpoints, collapsed ranges and conflicting extents are
dropped. Visibility walks resolve fresh blocks from the current document. Layout-only
revision changes without edit deltas do not move anchors or discard folds. An aggregate
edit span that covers an anchor is treated conservatively as deleting it.

`updateFoldingRegions()` rebuilds the complete parser-owned tree from each settled parse.
It matches prior entries by surviving live extents from `TextFolding::foldingRangeBlocks()`,
region type, and heading level. Only these survivors retain their ids, fold state and
settled auto-fold decisions; replaced source does not inherit state merely by occupying
the old extent. A `RangeSpec` snapshot replaces all three core indexes without callbacks,
then the provider installs its accepted-entry index before one change notification.
Unmatched and orphan ranges are retired together, with no intermediate removal signals.
Ids are never recycled, and parsing while folding is disabled does not create ranges.
Single-range restoration uses the same boundary: `insertFoldingRange()` is silent, the
provider installs its typed entry, then `notifyFoldingRangesChanged()` commits visibility
and advances the folding revision before callbacks. Rewrite observers can restore a fold
synchronously from that notification before geometry is invalidated. No range pointers or
block handles survive those callbacks.

Two regions covering exactly the same blocks - a blockquote wrapping nothing but a table,
for instance - are de-duplicated before matching, in favour of the preview-bearing type
(`FencedCode`, `Math`, `Table`) over the wrapper types (`Heading`, `Blockquote`,
`FrontMatter`). Only one of them can become a range, and which one owns it decides which
element owns the fold state.

### Preview display anchors

Source ownership and display placement are separate. A widget retains its full live source
anchor; a painted code/math preview retains its `PreviewData` on the terminal source block.
Neither folding nor unfolding reparents a widget, moves preview metadata, copies a pixmap,
changes source, or adds an undo step.

`MarkdownFoldingProvider` indexes eligible parser-owned elements by their live endpoints.
A widget matches the exact element extent; a non-inline painted `CodeBlock` or `MathBlock`
preview matches its unique typed terminal owner. Wrappers and ambiguous matches never
become preview owners. This uses the existing host contract; VNote need not supply new
metadata. Changed raster contents still require a new `PreviewItem::m_name`.

`TextDocumentLayout::previewAnchorBlock()` chooses the element's first block while folded
and its last block while unfolded. The layout reads the committed provider directly; its
widget index also keys on the folding revision, since folding need not change document
revision. With no provider, the ordinary last-block placement remains unchanged. An outer
fold hiding the chosen block hides the preview too, rather than hoisting it onto a heading.

Painted claim checks continue using the original source block's offsets. Resource refresh,
removal and claim invalidation include the visible display anchor even when the terminal
source block is hidden. Inline images/math inside table cells are not relocated as table
previews. Table sheets keep their identity, focus and pending edits across placement changes.
Per-scroll placement summaries are not logged, even with preview layout debug logging enabled;
placement counters and the other layout diagnostics remain available.

Keyboard, gutter and programmatic folds share caret recovery: a hidden caret moves to the
visible fold header with its column clamped to that line. A fold-marker click does not send
a synthetic column-zero source click. Leaving a sheet upwards targets its visible source
anchor; leaving downwards skips the complete source, or returns to the anchor at EOF.
Unfolding does not request cursor visibility or centering: keyboard and gutter paths leave
the caret and selection unchanged and do not scroll to an off-screen caret. Normal layout
changes and scrollbar range clamping still apply. This includes syntax-concealed source:
unfolding a table with inline code or emphasis may publish new conceal geometry, but is not
caret navigation. Regression coverage includes the demo's syntax rules, Vi mode and a caret
parked above the table, as well as long-URL navigation that reveals text past the viewport.

### The initial fold state

`applyPreviewAutoFold()` is the pass which takes and enforces that decision - the only one
which ever folds a range that already exists. It is always reached through
`InteractivePreviewHost::scheduleFoldRefresh()`, never synchronously: `completeHighlight()`
emits `foldingRegionsUpdated` *before* `previewElementsUpdated`, so at the moment the
regions land the host still describes the previous generation. The refresh is re-armed
from the host's existing unblock points, so it can never run against a half-reconciled item
set.

A region is settled the first time a pass sees it together with a valid preview - a widget
whose block extent and type match the region exactly, or a painted, non-inline `PreviewData`
of the mapped source on the region's first block or uniquely owned last block. The latter
is displayed at the first block after folding. Once settled, the option is never re-read
for that range: unfolding by hand is never undone, and a region whose hidden interval
`(first, last]` holds the caret when the preview appears is left open for good. Changing the
option at runtime therefore only affects regions which have not been settled yet.

### Keeping the state across a rewrite

`TextFolding` destroys a range the moment the blocks it spans are replaced, which is exactly
what an accepted in-place rewrite does. The fold state therefore lives on the
`InteractivePreviewHost` item, whose identity and anchor survive that edit, and is carried
across every rebuild of the same logical element. `handleSourceReplacementRequested()`
samples the *live* state before the edit - a manual fold made since the last queued refresh
is not on the item yet - and re-creates the range already folded straight after it, in the
same event-loop turn, so the source never visibly expands. Both the query and the restore
use the element's extent, trimmed of the trailing whitespace a replacement may carry but
the parsed element does not.

Nothing folds while text folding itself is off: `applyPreviewAutoFold()`,
`restoreFoldedRange()` and `tryRegionFolded()` all return early, so what a preview
remembers survives a disable/enable cycle and is restored on the next parse.

Deciding and enforcing are two separate phases inside the pass, because `foldRange()`
emits `foldingRangesChanged()` synchronously and that reaches application code (the
layout's `widgetPreviewGeometryChanged` is delivered straight to the preview host, which
hands a geometry context to every widget). Nothing may therefore hold an iterator into the
entry table across a fold; every settled decision is re-resolved by id afterwards.

Undo and redo are the documented exception. An undo of a rewrite performs the inverse
destructive replacement with no post-edit retarget hook, so the next generation is a fresh
element and the option decides again.

## Current limitations

- Preview image extraction supports one direct `![alt](url)` match, not every image region that
  cmark can identify.
- Backslashes in image destinations are rejected.
- A nonexistent relative image destination is passed to the asynchronous path as a relative URL;
  it is not qualified with the editor base path first.
- Image-link cache identity does not include base path, file modification time, or content hash.
- External code/math pixmap renderers are not wired internally.
- Network request deduplication, cancellation, retry, and late-response cleanup are incomplete.
- The fenced-code source backend is selected only during construction.
- The obsolete-preview checker is present but unconnected.
- Mixed inline/blockwise previews and multiple blockwise previews do not satisfy current layout
  assumptions.
- Hit testing and selection are text-oriented rather than preview-aware.
- A region `TextFolding` refuses - one sharing its start block with a strictly larger
  wrapper region - never gets a range, and therefore never auto-folds.
- An element rendered only by a painted preview has no durable identity, so a destructive
  edit over it, or a text-folding disable/enable cycle, re-decides its initial fold state.

## Test coverage

Current parser coverage is substantial: `test_markdownparser` exercises direct
`walkAndConvert()` behavior and includes one real `VMarkdownEditor` source-format integration
case; `test_astwalker` verifies golden highlight output, regions, folding extraction, and UTF-16
position handling; `test_cmark_probe` and `test_goldenmaster` cover parser behavior and migration
fixtures. `test_markdownfolding` covers folding-provider behavior and one custom-layout geometry
case confirming zero-height folded blocks and restoration after unfolding. Preview driven
folding is covered at three levels: `test_textfolding` for the range accessors,
`test_markdownfolding` for reconciliation, the auto-fold decision and the restore, and
`test_interactivepreview` end to end on a real `VMarkdownEditor`. Folded preview regressions
cover first/last geometry, nested wrapper suppression, source-owned claims, focused sheet
rewrites and navigation, and terminal-caret recovery. `test_previewscrollstability` also
exercises late graph arrival, rerendering and removal while its source is already folded,
checking both native viewport pixels and scroll anchors.

`test_interactivepreview` also exercises image/math resource publications, table-cell mapping,
image-insertion tokens, source flags, geometry, resource retirement and reader-policy revocation.
`test_tablepreview` covers decorated source projection, clipboard/serialization, undo and IME
transactions, including clear-then-publish ordering. `test_tablepreviewinputmode` checks decorated
cells under the editor's input modes. These tests supply rendered math pixmaps through the host
API; they do not exercise an application's external KaTeX/MathJax renderer.

## Source index

| Area | Main files |
|------|------------|
| Façade and configuration | `src/include/vtextedit/vmarkdowneditor.h`, `src/markdowneditor/vmarkdowneditor.cpp`, `src/include/vtextedit/markdowneditorconfig.h` |
| Parser and AST conversion | `src/markdowneditor/markdownparser.{h,cpp}`, `src/markdowneditor/markdownastwalker.{h,cpp}`, `src/markdowneditor/cmarkadapter.{h,cpp}` |
| Source highlighter | `src/include/vtextedit/markdownhighlighter.h`, `src/markdowneditor/markdownhighlighter.cpp`, `src/markdowneditor/markdownhighlighterresult.{h,cpp}` |
| Code/math source and reusable engine | `src/markdowneditor/ksyntaxcodeblockhighlighter.cpp`, `src/markdowneditor/mathblockhighlighter.cpp`, `src/texteditor/syntaxhighlighting.cpp`, `src/include/vtextedit/syntaxhighlighting.h` |
| Preview manager and adapter | `src/include/vtextedit/previewmgr.h`, `src/markdowneditor/previewmgr.cpp`, `src/markdowneditor/editorpreviewmgr.cpp` |
| Preview and block metadata | `src/include/vtextedit/previewdata.h`, `src/markdowneditor/previewdata.cpp`, `src/include/vtextedit/textblockdata.h`, `src/textedit/textblockdata.cpp` |
| Resource storage | `src/markdowneditor/documentresourcemgr.{h,cpp}` |
| Layout and paint cache | `src/markdowneditor/textdocumentlayout.{h,cpp}`, `src/markdowneditor/textdocumentlayoutdata.h` |
| Image utilities and network | `src/utils/markdownutils.cpp`, `src/utils/networkutils.cpp` |
| Folding bridge | `src/markdowneditor/markdownfoldingprovider.{h,cpp}` |

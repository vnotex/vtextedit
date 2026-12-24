# Changelog

## Unreleased

- Applying or removing a rich-text text or background color places the caret after the colored
  text. Other styles keep the text selected.
- Open a normal paragraph above or below a rich-text heading with Vi `O` / `o` or VSCode
  `Ctrl+Shift+Enter` / `Ctrl+Enter`. Enter at the end of a heading also starts a normal paragraph.
- New rich-text tables use 12 px of padding on each side of a cell, left and right.
  Columns grow with their contents instead of filling the editor.
- Add `VAsciiDocEditor` and immutable `AsciiDocDocument` with native HTML rendering,
  section navigation, syntax and source-block highlighting, folding, AsciiDoc typing
  actions and optional in-place previews. Code blocks preview only through a host renderer.
  Foldable blocks with a preview collapse by default, as in Markdown. Initialize the new
  `libs/asciiquack` submodule.
- Share the Markdown table sheet with AsciiDoc, including cell selection, input modes,
  inline previews, merge/split and column alignment. AsciiDoc writes native table syntax.
  Both editors leave tables above 300 grid slots or 200 columns visible as source.
- Keep unaffected AsciiDoc previews, concealment and embedded highlighting in place
  while typing. Reuse unchanged inline parse results and rebase live preview ranges.
- Add an AsciiDoc read-mode HTML overload with title and anchor controls, source-line
  mapping, native syntax CSS, math and diagram hooks, and resolved link/image metadata.
- Vi search highlights the current and other matches and reports position, counts and wrapping.
  Use `/` or `?` with Qt regex and smart case (`\c` / `\C` override), `*` / `#` for words,
  `g*` / `g#` for substrings and `:noh` or `:nohlsearch` to clear marks without losing repeat.
  Cancelling restores the viewport and previous highlights. Counts are computed off the UI thread.
- Vi edits and selections respect grapheme and paragraph boundaries, including in projected
  cells. Visual mode supports text objects, and lowercase local marks track document edits.
- Counted search no longer collects every match. Excessive editing counts and recursive
  macro or mapping expansion are bounded. Read-only editors allow navigation and yanking.
- Keep the Vi caret local to its editor, restore insertion on mode changes, and preserve
  mouse selection after AltGr. Report unsupported host, Ex and Visual block commands in
  the Vi status bar rather than silently accepting them.

## 13.0.0 (unreleased)

### Breaking changes

- Remove the external code/math highlighting request/reply and token-palette APIs and the
  Markdown web-highlighter configuration flag. Fenced-code and display-math source always
  use the native engine. Rebuild every consumer against VTextEdit SOVERSION 13.
- Add `MarkdownEditorConfig::m_mathHighlightSyntax`: LaTeX by default; hosts using Typst
  typesetting select Typst without adding a separate persisted renderer preference.

### Features and fixes

- Add public `SyntaxHighlighting` with thread-owned contexts, immutable native theme snapshots,
  language/theme enumeration, borrowed-source UTF-16 ranges, native Qt formats and safe CSS.
- Preserve custom search paths, per-definition format overrides and selection colors; generated
  classes are content-derived and deterministic across separately rendered documents.
- Unify language aliases, including shell/sh/bash and PowerShell/ps1. Unknown languages remain
  plain text; cooperative cancellation discards partial results.
- Share an editor-owned context between code and math with independent grammar state. Theme,
  theme-file replacement and math-syntax changes invalidate cached/applied formats without
  modifying document text, parse identity, undo history or the cursor.
- Extend the bundled engine with explicit source-derived cache retirement, without catalog
  reloads or definition invalidation. Update the syntax-highlighting dependency with this
  release; ordinary reuse and protected isolated batches must both release call-owned captures.
- Keep native selected-color metadata distinct from concealment/cursor-line paint properties,
  so source relayout preserves code/math syntax colors and selection styles.

## 12.0.0 (unreleased)

### Breaking changes

- Make Markdown URL shortening opt-in for links, images and reference definitions. Enabled
  default rules retain five prefix graphemes, three middle dots and twelve suffix graphemes
  (20 total); the shortening threshold remains 20.
- Add persistent hiding to syntax rules and source-projection input hooks, including the
  KateVi character-movement interface. Rebuild consumers; VTextEdit SOVERSION is 12.
- Add `bool p_preferInside = false` to `VTextEdit::normalizeCursorInProjection()` and a third
  boolean argument to `cursorNormalizationRequested`. Update connected handlers and rebuild
  consumers; ordinary normalization preserves the existing source-side cursor position.
- Cursor projection hooks on standalone `VTextEdit` now default to disabled. Consumers using
  those hooks must call `setCursorProjectionEnabled(true)` and rebuild;
  `isCursorProjectionEnabled()` reports the flag. `VMarkdownEditor` derives it from persistent
  syntax rules before activating a configuration, independently of parser publication.

### Features

- Add `MarkdownConcealPreset::{Aggressive, Moderate, Passive}` and `MarkdownConcealRules::setPreset()`.
  Moderate uses Aggressive's syntax and URL rules but reveals markers when the caret enters
  their content or marker boundaries, without persistent marker skipping. Moderate matches
  the demo; Passive shortens only link, image and reference URLs. Applying a preset replaces
  custom rules/options; default concealment remains disabled.
- Configure the demo with Moderate: Markdown markers and link syntax reveal on caret entry,
  while image and reference-definition URLs shorten; inline link URLs remain unshortened.
- `MarkdownConcealRules::set(kind)` selects default policies: heading, emphasis, strong,
  inline code/math, mark and strikethrough markers stay hidden while editing. Link syntax
  and destination shortening retain reveal-on-entry. Explicit `MarkdownConcealHideSyntax`
  rules select the behavior through `m_keepHidden`; syntax rules remain opt-in.
- Arrow/Shift and counted Vi character movements skip persistent markers. Deletion removes
  visible text without damaging crossed markers; deleting the last content removes its
  wrappers in the same owned edit. Typed/pasted replacement preserves surrounding formatting.
- Keep marker ownership through body edits before reparsing. Direct Qt/IME cleanup validates
  exact source lineage and cancels on undo/redo, restored content, changed markers or reset.
  Deferred cleanup joins undo only when proven safe; otherwise it is a separate undo step.

### Fixes

- Keep elements visible when concealment would leave empty or whitespace-only output, including
  empty headings and empty-label links. Apply the same guard to generic text-layout groups and
  persistent editing, without changing source text or nonempty concealment.
- Insert native Markdown `==` markers for the mark action instead of HTML `<mark>` tags,
  including table cells and multiline selections. Existing document content is not converted.
- Keep insertion carets inside concealed closing markers across full parses and prefer that
  boundary on mouse clicks, so slow typing continues the formatting. Preserve existing explicit
  marker-action exits, visible-character navigation, selection anchors and IME hit coordinates.
- Apply that same inside preference after insertion-mode keyboard navigation and Vi `a`/`i`/`A`/`I`.
  Explicit `Ctrl+B` marker exits remain outside through typing and reparsing. Reuse block-local
  concealment metadata without allocating another projection or scanning unrelated blocks.
- Skip cursor amendment for Passive, URL-only, reveal-only and empty rule sets. Index persistent
  marker clusters per block for binary cursor lookup and resolve handled arrow destinations
  before installation, avoiding transient outside notifications and repeated normalization.
  Index storage is reused across edits and invalidated by snapshot/ownership changes; URL
  reveal, selection semantics and reentrant source/cursor changes retain their behavior.

## 11.0.0 (unreleased)

### Breaking changes

- Replace `MarkdownEditorConfig::m_concealElements` and `m_concealLengthThreshold` with
  `m_concealRules`, an enum-indexed typed rule set. Use `MarkdownConcealShortenDestination`
  for URL kinds and `MarkdownConcealHideSyntax` for syntax kinds; missing entries are disabled.
- The highlighter concealment channel now carries `md::ConcealRanges`, containing flat
  element descriptors and source spans. Rebuild consumers; VTextEdit SOVERSION is 11.

### Features

- Expose AST-proven Typst source-heading ranges alongside the evaluated navigation outline,
  including hidden headings and depths above six. Invalidate both with the accepted snapshot
  and reject ambiguous generated, nested, imported, repeated or transformed source mappings.
- Generalize source-preserving concealment to grouped, variable-length display replacements,
  including zero-width hiding of both ends. Existing URL shortening remains the default.
- Add opt-in emphasis, strong, strikethrough, mark, inline-code and link-syntax rules. Links
  retain their label while hiding the destination/reference suffix; images remain independent.
- Add ATX heading hash/separator concealment, preserving indentation and section numbers,
  and inline formula delimiter concealment for both `$...$` and single-line `$$...$$`.
  Setext underlines, multiline math blocks and formula rendering are unchanged.
- Reveal grouped markers together on caret entry, including syntax end boundaries; retain
  original copy/cut/search/Vi/undo behavior and editable height for hidden-only paragraphs.
  Invalidate all runs when a dependent block changes and keep unrelated valid groups active.
- Record parser-proven syntax spans with exact container/tab/table mappings only for full
  editor projections with syntax rules enabled. URL-only, disabled, fast and render-only
  paths avoid the extra metadata; unrelated typing retains the single-block layout fast path.
- Opt the demo into the new syntax rules and include heading, variable-code and formula examples.

### Fixes

- Include optional closing ATX heading hashes and trailing whitespace in source ranges,
  so the closing markers receive the heading style without changing titles or rendered HTML.
- Preserve Markdown syntax backgrounds, including mark highlighting, above the passive
  cursor-line background with concealment enabled or disabled. Real selections and explicit
  overlays retain precedence; compact URL markers no longer propagate full-width fills.

## 10.0.0 (unreleased)

### Breaking changes

- Replace the Typst helper executable with a directly linked Rust shared library and C ABI 1.
  Hosts own `TypstRuntime`, set `TypstEditorConfig::m_runtime`, and keep it alive through
  editor/compiler destruction. Remove helper-path configuration and executable fallback.
- `TypstCompiler::collectImageReferences()` takes the runtime rather than an executable path.
  Rebuild consumers against the changed config layout and scanner API; VTextEdit SOVERSION is 10.
- Native calls run on two serialized compilation lanes and a separate scanner lane. Deadlines
  retire results rather than terminating calls; retries wait for active calls to return.
  Editor destruction is nonblocking, but runtime shutdown drains and can wait indefinitely.
  Native faults are no longer process-isolated, and a missing library can prevent startup.

### Preserved behavior

- Keep Typst 0.15.1, snapshots, diagnostics, navigation, previews and SVG/bitmap/PDF output.
  Parse-only image cleanup keeps its bounded wait and skips deletion on uncertainty.

### CI fixes

- Remove obsolete implicit-margin expectations from markup fragment tests after default margins were removed; retain authored-layout and rendering checks
- Make the Typst preview shrink test independent of word-boundary wrapping and wait for
  queued card replacement before testing stale-link menus and double-clicks.

## 9.0.0 (unreleased)

### Breaking changes

- Require Qt 6.9+, CMake 3.21+ and Python 3. Building the upstream syntax indexer
  requires C++20; public library headers require C++17. Qt 5 support is removed.
- Replace the 2019 KSyntaxHighlighting engine with upstream 6.30.0. Rebuild downstream
  consumers against the new engine and export definitions; VTextEdit SOVERSION is 9.
- Markdown code blocks now use native KSyntaxHighlighting by default. Hosts providing
  external highlighted HTML must set `m_webCodeBlockHighlighterEnabled = true` before
  constructing the editor. The embedded repository initializes automatically on first use;
  register custom syntax/theme search paths before constructing editors.

### Features and compatibility

- Keep the standalone `VSyntaxHighlighting` target without KDE Frameworks or ECM, with
  generated public headers and correct static/shared exports.
- Stage the configured Qt Core runtime beside the native Windows syntax indexer, fixing
  Qt Creator/MSVC Debug catalog generation when Qt's `bin` directory is absent from `PATH`.
- Refresh the project DLL beside both Windows demo targets on every demo build, including
  builds that do not relink the executable, so stale deployed libraries cannot mask native
  code-block highlighting and other library updates.
- Embed the current syntax catalog, including generated grammars, and remove the demo's
  obsolete XML copy. Custom syntax search paths and both public header include styles remain.
- Check in the 14 PHP/Twig/DoxygenLua/XSLT/JSONC generated definitions, removing Perl from
  normal builds and CI. Perl is only needed for explicit maintainer regeneration after
  grammar or generator updates; Python still generates Jinja definitions during builds.
- Add native PlantUML, Flowchart.js (`flowchart` / `flow`) and WaveDrom / WaveJSON grammars.
  Reuse the bundled Mermaid, Graphviz, LaTeX and Typst definitions; native language tags
  now fall back to case-insensitive catalog names and aliases after extension lookup,
  preserving host extension overrides. Mermaid flowcharts still use `mermaid` / `mmd`.
  Recognize Graphviz's `.gv` extension alongside `.dot`; diagram rendering is unchanged.
- Preserve `Repository::themeFromFile()` as an eager snapshot, including rejection of
  malformed files, and retain the named `Default` theme. Upstream default theme selection
  uses Breeze Light/Breeze Dark.
- Enrich the named `Default` syntax theme with current Breeze Light base styling and
  CSV/TSV column colors, plus INI/Python/Rust/XML/Odin semantic overrides adapted to its
  classic light palette. Modern editor-color roles retain the white background and
  selection color, with amber warning markers and softer separators.
- Grow the editor's format cache for upstream format IDs beyond the former 256-entry limit.
- Replace Qt 5 CI rows with Qt 6.9.3 and retain the Qt 6.10.3/Typst matrix.

## 8.0.0 (unreleased)

### Breaking changes

- `MarkdownEditorConfig` and `Theme` grow for inline concealment. Rebuild all consumers;
  the library SOVERSION is now 8. Matching Qt Gui private development headers are required,
  and the runtime must use the Qt build against which the library was compiled.

### Features

- Highlight tagged Typst raw/code blocks with the selected syntax-highlighting theme,
  retaining the editor's raw font, size and background. Preserve grammar/CST distinctions
  for control flow, imports, types, built-ins, constants, literals and documentation;
  syntax-theme decorations include explicit false resets. Reuse the preview engine's
  built-in grammars for multiline/inline snippets, including Typst markup/code/math,
  without evaluating document customizations. Tokens retain authored source positions
  and remain available when evaluation fails; theme changes and zoom preserve source,
  selection and undo history. Ordinary Typst styling still uses the editor theme.
- Add optional `TypstCompiler`: compile in-memory Typst text asynchronously to per-page
  vector SVG or native RGBA `QImage` bitmaps without an editor widget. Supports bitmap
  scaling, project imports and fonts, diagnostics, bounded all-or-nothing results and
  safe sequential reuse. Requires the matching helper with `svg`/`raster` capabilities.
- Add optional `VTypstEditor` and `TypstEditorConfig`: one source/undo history across
  in-place compiled cards, side-by-side selectable PDF and read modes, with unsaved
  project overlays, diagnostics and compiler-backed navigation. QWidget-only Qt Pdf
  previews use immutable in-memory buffers and page-local selection/copy; math copy
  returns PDF text, not source. Preview geometry excludes printer bleed.
- Add `VTEXTEDIT_ENABLE_TYPST` (default OFF), requiring Qt 6 with Qt Pdf and a helper
  built with pinned Rust 1.99.0, Typst 0.15.1 and Cargo.lock. Qt 5 remains supported
  with Typst disabled; enabling Typst on Qt 5 is a configuration error. Package downloads
  are opt-in; enabled distributions must deploy the helper, Qt Pdf and dependency notices.
- Add `typst-syntax-styles` to vtextedit themes: Typst parser kinds accept literal formats
  or `@markdown-syntax-styles:NAME` references to the same theme. Typst source highlighting
  uses `m_theme` for ordinary document tokens; custom editor themes must add the new
  section to style those tokens. Explicit font sizes follow zoom, and explicit false
  decoration flags are honored by theme format conversion. Compiled output and Markdown
  KSyntax code highlighting are unchanged.
- Add the dedicated `VTypstEditorDemo` target, starting Typst without flags. The existing
  `VTextEditDemo --typst` entry remains available; both accept optional `--typst-file`.
- Add `VTypstEditor::getHeadings()`, `headingsUpdated` and `TypstHeadingInfo`, following
  the Markdown editor's flat heading-list convention. Compiled outlines include imported
  and generated headings with evaluated titles, resolved levels and LF/UTF-16 source ranges;
  `outlined: false` entries are excluded. Input/compiler invalidation clears stale outlines.
  Requires the matching compiler helper with the new `headings` capability.

### Behavior changes

- Clicking a Typst live PDF preview element in Edit focuses its compiler-mapped source position
  without requiring Ctrl. Read-mode clicks and Ctrl-clicks stay in Read without jumping to source;
  pending source-mapping replies cannot switch back to Edit. Inactive in-place cards no longer
  restore an old scroll position over navigation. Drag selection, link activation and stale-preview
  navigation protection are unchanged.
- Move Typst mode/status/retry and PDF toolbar controls from `VTypstEditor` into both demos.
  Hosts can build their own controls through public PDF search, zoom, page navigation and
  pending-update APIs/signals. The widget retains its source/preview area and diagnostics;
  mode changes preserve PDF selection when hiding the pane transfers focus to source.
- Typst read and side-by-side PDF previews prioritize visible pages at physical screen
  resolution before off-screen prefetch. Reduced first-paint images automatically upgrade
  when old snapshots or render reservations release memory, without raising resource limits.
- Typst edits retain the last syntax highlighting and rendered in-place previews while
  parsing/compilation is pending instead of clearing the document on every keystroke.
  Cached source ranges follow edits; deleted/replaced spans and file/project identity
  changes clear the affected state. Failed compilation keeps last-good preview cards.
- Typst in-place previews now keep the last-good snapshot until all visible replacement
  page fragments are rendered. Rapid edits cancel superseded raster requests without
  showing “Preview unavailable”; snapshot geometry and cached images switch together
  within the existing memory budget, including across compiler restarts.
- Typst inline previews align to their source span's start, including in exclusive bands
  and wrapped continuations. Rows fit the remaining wrapped-line width; in no-wrap mode,
  their full source-aligned extent is reachable through the editor's horizontal scrollbar.
- Repeated Typst inline preview occurrences now appear horizontally in evaluation order,
  scaling together to fit the editor width. Block previews and page fragments within
  each occurrence remain vertically stacked.
- Shift+wheel scrolls horizontally in `VTextEditor` and `VMarkdownEditor`, including over
  the line-number gutter. Ordinary wheel scrolling and Ctrl+wheel handling are unchanged.
- Long Markdown image/link/reference destinations and HTML image `src` values display
  three graphemes at each end around three middle dots, without changing source. The default
  threshold is 20 graphemes; `m_concealElements` selects eligible URL kinds and an empty mask
  disables the feature. `Theme::ConcealedText` controls compact foreground/background.
- Hovering a concealed destination shows its full source text in a tooltip without moving
  the caret or expanding the line.
- Entering any part of a concealed range reveals it. Source cursor positions, counted Vi
  motions, selection, copy/cut, search and undo remain unchanged. IME preedit reveals its block.
- Reapplying unchanged line spacing no longer adds redundant formatting undo commands.
- The demo explicitly enables destination concealment and includes threshold, link, autolink,
  reference and offline image examples, including a base64-encoded PNG image reference.

## 2.0.0 (unreleased)

### Breaking changes

- **`TablePreview::cellFormats()` has been removed.** Table snapshots carry text
  and structure, not resolved syntax formats. `MarkdownHighlighter::getSyntaxStyles()`
  exposes the current, zoom-adjusted formats; `syntaxStylesChanged()` reports updates.

- **`VMarkdownEditor::tablePreviewVisibleRows()` and `setTablePreviewVisibleRows()`
  have been removed.** The built-in table preview no longer scrolls internally, so
  there is no visible-row budget to configure: the sheet renders at its full
  natural height and the editor scrolls past it. Remove the calls; there is no
  replacement.

  The library now carries a `SOVERSION`, so a consumer built against 1.x fails at
  link time rather than resolving against an incompatible build.

### Behavior changes

- Markdown source highlighting recognizes matched `<font color=...>` tags, including
  named/hex colors, nested tags, and multiline contents. Foreground changes preserve
  existing Markdown formatting and update on edits and undo. Tag tokens, code, comments,
  and raw-text HTML are excluded; unmatched tags do not color the rest of the document.

- Folding tracks numeric source anchors instead of retaining `QTextBlock` handles across
  edits, fixing crashes and unrelated folds after bulk deletion. Parser reconciliation
  replaces the whole folding tree atomically, preserving state only for surviving regions
  with matching extents, types and heading levels. Deleted or replaced endpoints never
  transfer their fold state to unrelated text.

- Table cells highlight their current Markdown synchronously while editing, before
  source write-back. Each realized table caches parsed units by live cell text;
  unchanged source parses and theme/zoom changes do not reparse those cells.
  Markdown-backed HTML cells use decoded comment payloads, while HTML-only cells
  remain literal. Theme changes preserve uncommitted text, selection and merged geometry.

- **The interactive table sheet is now offered only for tables of at most 300
  cells** (previously 200 000). Larger tables fall back to the static source
  rendering they already used when the limit was exceeded — nothing is lost, but
  a table which used to be editable in place may no longer be.

  The bound is a measured latency limit, not a policy choice. The sheet is now a
  `QTextEdit` hosting a `QTextTable`, which is not virtualized: every cell is a
  `QTextBlock`, the sheet renders at its full natural height, and Qt relays the
  whole table out on any change inside it. On a release build the cost is linear
  in the cell count and independent of the shape, at roughly 0.055 ms per cell —
  paid on construction, on every width reflow, and on **every keystroke**:

  | cells   | first layout | reflow   | one keystroke |
  |---------|--------------|----------|---------------|
  | 200     | 10 ms        | 10 ms    | 10.6 ms       |
  | 300     | 16 ms        | 16 ms    | 16.5 ms       |
  | 500     | 28 ms        | 29 ms    | 29.1 ms       |
  | 2 000   | 136 ms       | 140 ms   | 138 ms        |
  | 200 000 | 36 702 ms    | 36 367 ms| 36 386 ms     |

  300 cells is the last shape whose keystroke still costs about one 16 ms frame
  rather than a multiple of it. The previous `QTableView` sheet could afford
  200 000 because it was virtualized and fitted only the rows it showed.

- The table sheet behaves like a Word/OneNote table rather than a spreadsheet:
  one caret roams every cell with no edit mode, a click puts the caret at the
  exact character under the pointer, cells wrap natively, and edits are written
  back on a 1-second idle debounce (flushed immediately on cell-leave, focus-out
  and Escape). Selections are confined to a single cell.

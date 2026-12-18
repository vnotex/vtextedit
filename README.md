# vtextedit
This project contains the key editor components for [VNote](https://github.com/vnotex/vnote), including:

* `VTextEdit`: the basic edit widget derived from `QTextEdit`.
* `VTextEditor`: a fully-functional editor for plain text, with Vi and syntax highlight supports.
* `VMarkdownEditor`: a fully-functional editor for Markdown derived from `VTextEditor`, with in-place preview support.
* `VAsciiDocEditor`: native AsciiDoc source editing, document parsing and in-place previews.
* `VTypstEditor` (optional): a QWidget composition for Typst source and native compiled previews.

Check the `demo` project and VNote for details.

![Main Interface](pics/main.png)

## Native AsciiDoc editor

Use `VTextEditDemo --asciidoc` to open the bundled example. Initialize the
`libs/asciiquack` submodule along with the other dependencies; only its C++17
parser and C scanner are built, not its CLI, PDF backend or optional highlighter.

`VAsciiDocEditor` inherits `VTextEditor`. Construct `AsciiDocEditorConfig` around a shared
`TextEditorConfig`. The editor uses the AsciiDoc grammar immediately and a coalesced
background parse for outlines, folding, embedded language ranges and previews.
`headingsUpdated` distinguishes the document title from section levels 1–5.
Ctrl-click or `activateReferenceAt()` navigates local anchors and attributes;
`linkActivated` hands external destinations to the host, without launching them.
Use `handleTypeAction()` for AsciiDoc formatting and insertion.

During edits, unchanged listings and previews move with their source. The previous
display stays in place while the full parse runs. This is presentation only: stale
references cannot activate and table writes are suspended until verified. Reapplying
the editor configuration refreshes renderer callbacks even for unchanged source.

`AsciiDocDocument::parse(QString)` creates a standalone immutable document. Offsets
refer to LF-normalized UTF-16 source; ranges are half-open and lines start at zero.
`currentDocument()` returns null while source is stale.
`imagesDir()` returns the expanded `imagesdir` attribute even before the first image
is inserted. `effectiveHeadingIds()` resolves the default viewer's IDs without an HTML pass.
The default snapshot contains metadata, not the tree; rendering it reparses. Use `requestDocument()`
for an asynchronous tree-backed `documentReady`, or enable retention for repeated
rendering. Each `renderHtml()` owns its conversion state. Includes are disabled;
embedded HTML can contain authored passthrough markup and URLs. **Sanitize it before
inserting into a live viewer.**

### Read-mode HTML

`renderHtml()` retains the original embedded asciiquack output. Use the overload with
`AsciiDocHtmlOptions` for the Markdown viewer's DOM conventions. The options affect only
one render. Reuse a matching immutable snapshot from `documentReady` or call
`AsciiDocDocument::parse()` without constructing a widget.

```cpp
vte::AsciiDocHtmlOptions options;
// Optional: resolve the theme before dispatching the snapshot and options to a worker.
options.m_syntaxTheme = vte::SyntaxHighlighting::resolveTheme(themeNameOrFile, dark);
const auto result = document->renderHtml(options);
if (result.m_html.isNull()) {
  return; // Invalid options or rendering failed. An empty fragment is valid.
}
```

- `m_includeDocumentTitle`, `m_headingAnchors` and `m_sourcePositions` default to true.
  Mapped blocks carry `source-line` and zero-based inclusive `data-source-line` and
  `data-source-line-end`. The host may supply `m_headingIds` in `headings()` order.
  Include a slot for a hidden title. Empty entries use native IDs. Use the returned
  `m_headingIds` for the outline: omitted titles have empty IDs, and duplicate IDs
  are disambiguated. Local references and the table of contents follow the rendered IDs.
- A valid syntax theme emits `vx-codeblock` markup and returns generated CSS separately
  in `m_styleSheet`. Leave the theme unset when using VNote's code highlighting bridge.
  Use only one highlighting path. `m_diagramLanguages` excludes host-rendered languages
  from native token spans. Code is escaped text under `pre > code.lang-*`, including
  literal callout markers, so diagram renderers can consume `textContent` directly.
- `m_mathEnabled` emits `eq`/`eqn` with the Markdown `tex-to-render` class and `$`/`$$`
  delimiters. AsciiMath uses `asciimath-to-render` with a bare expression and requires
  a host that understands AsciiMath. Disable math hooks for escaped literal formulas.
- `m_resources` describes emitted links, cross-references and images, not arbitrary
  passthrough HTML. `m_target` is the expanded target (including `imagesdir` for relative
  images), `m_url` is the corresponding DOM attribute value, and `m_line` is the first
  line of the owning block, not an exact inline offset. The host supplies the base URL,
  authorizes resource access, sanitizes HTML and checks the current buffer generation.

### In-place previews

Set `m_inplacePreviewSources` to opt into admonition, table, image or STEM previews.
Image and STEM previews require GUI-thread callbacks; no implicit resource loading occurs.
`m_typedStemRenderer(formula, block, ascii)` receives the bare formula and the resolved
TeX (`false`) or AsciiMath (`true`) dialect, including inside tables. It takes priority
over `m_stemRenderer`. A callback may enqueue work and return an empty result. Once the
result is cached, call `refreshPendingPreviews()` on the GUI thread to retry misses without
resetting successful previews, focus, pending cell edits or manually opened folds.
Code blocks are highlighted and foldable in the source editor, without a duplicate preview.
Enable `AsciiDocEditorConfig::Source` to offer listings to `m_previewFactory`, which receives
the complete block including delimiters. Return a widget for supported languages such as
`[source,mermaid]` and `nullptr` for ordinary code. Only rendered blocks can auto-fold.
`m_tableEditingEnabled` enables write-back only for cells the editor can map losslessly;
other tables remain read-only. Foldable blocks collapse by default when their first preview
appears, unless the caret is inside. Manually opened blocks stay open. Set
`m_autoFoldPreviewedBlocks` to `false` to keep source visible alongside previews.
Markup concealment remains opt-in. Run `ctest --test-dir build -R '^test_asciidoceditor$' --output-on-failure`.

AsciiDoc and Markdown use the same `VTextEdit` table sheet, including text selection,
cell-local input modes, IME composition, undo, navigation and the **Table** submenu.
To keep rich-text layout responsive, tables larger than 300 grid slots or 200 columns
stay in the source editor. Inline images and STEM use the same opt-in callbacks as
the surrounding AsciiDoc document; preview objects are never saved as cell text.

In AsciiDoc, edits commit after a pause or on leaving the cell. In Normal and VSCode
modes, Enter commits and Escape discards an uncommitted edit. Vi retains its own Escape
handling. Drag across cells to merge them, or use Split Cell on an existing span.
The AsciiDoc writer uses native spans and `cols` alignment, not Markdown or HTML.
It preserves authored metadata and refuses ambiguous changes. Clipboard commands copy
the current cell, AsciiDoc table source or HTML without changing the note.

Observe `pendingEditsChanged(bool)` and `hasPendingEdits()` separately from the source
modification flag: sheet input and IME preedit are not yet in `getText()`. Before saving,
replacing the source, or retiring the editor, call `flushPendingEdits()` on the GUI thread.
Only `FlushOutcome::Settled` permits taking a snapshot. `Deferred` means input or a write
is still in progress; `Rejected` means the edit could not be applied safely. Preserve the
editor in both cases so the user can finish, correct or cancel the edit. A deliberate
document replacement (`setText()`) discards the previous binding.

## Building and syntax highlighting

Requires **Qt 6.9 or newer**, CMake 3.21+, Python 3 and a C++20-capable build
compiler. The syntax catalog indexer uses C++20; library consumers require C++17.
Qt 5 is no longer supported. Install Qt Core, Gui, Network, Svg, Widgets, LinguistTools,
Core5Compat and the matching Qt Gui private development headers. Neither KDE Frameworks
nor ECM is required. Perl is needed only by maintainers regenerating the checked-in
PHP/Twig/DoxygenLua/XSLT/JSONC definitions, not for normal builds; see the
[regeneration instructions](libs/syntax-highlighting/README.md#regenerating-checked-in-syntax-definitions).

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

On Windows, building either demo refreshes the adjacent `VTextEdit` DLL even when the
executable does not need relinking. This prevents stale deployed DLLs from shadowing the
current library. Qt runtime libraries and plugins still need the usual Qt Creator runtime
environment or deployment.

Set `CMAKE_PREFIX_PATH` to your Qt SDK if it is not discoverable. KSyntaxHighlighting is
based on upstream **6.30.0** and remains the `VSyntaxHighlighting` CMake target. Its complete
syntax catalog, including generated PHP/Twig/Jinja variants, and themes are embedded by
default. No setup call is needed for the embedded catalog. Register host paths with
`VTextEditor::addSyntaxCustomSearchPaths(paths)` **once, before any editor or syntax catalog
access**. Registration freezes the path list; late changes are rejected with a warning.
Each editor/batch owns its native repository; GUI repositories are never shared with workers.

Theme names and file paths remain supported by `TextEditorConfig::m_syntaxTheme`. Markdown
fenced code and display-math source always use KSyntaxHighlighting; there is no external
HTML-tokenizer backend or token palette API. `MarkdownEditorConfig::m_mathHighlightSyntax`
selects `LaTeX` (default, for KaTeX/MathJax) or `Typst`, independently of rendered previews.
Changing a syntax theme, replacing its file, or changing math syntax invalidates token and
applied-format caches without changing source, parser identity, undo history or selection.

`<vtextedit/syntaxhighlighting.h>` provides the same engine for non-widget consumers:

```cpp
const auto theme = vte::SyntaxHighlighting::resolveTheme(themeNameOrFile, dark);
// Copy the immutable theme to the thread that will own this reusable context.
vte::SyntaxHighlighting context(theme);
const auto result = context.highlight(QStringView(source), language, cancellationFlag);
```

`ThemeSnapshot` exposes read-only `name`, `className`, and safe base/selection/gutter `css`.
It fully loads native theme overrides before dispatch and has no public engine handle.
`themes()` and `languages()` enumerate display-name/canonical-identifier pairs. The result
contains sorted UTF-16 `Token { offset, length, styleIndex }` ranges into the unchanged,
borrowed input, deduplicated `Style { className, format }` values and safe token `css`.
Use the same `QTextCharFormat` for Qt painting; selected colors are preserved in its
`SelectedForeground`/`SelectedBackground` properties. Web consumers combine snapshot and
result CSS, attach `vx-codeblock` and the snapshot class to `pre`, and create token spans
inside its direct `code` child. Stylesheet values never contain source or theme metadata;
class keys derive from resolved style content, not repository-local IDs.

Contexts are thread-bound and noncopyable. Reuse one per editor/batch, never concurrently;
every call resets grammar state, borrows input only synchronously, and retains no result or
source. Cancellation is checked between lines and returns no partial payload. Unknown/empty
language tags are successful plain text. Sensitive callers own an isolated batch context
and destroy it before releasing their authorization lease; they must not use a shared pool
context or keep protected results after authorization ends.

The bundled syntax-highlighting dependency supplies `Repository::clearHighlightingState()`.
The wrapper invokes it on every owning-thread exit, including cancellation/errors, after
releasing call-local State. It drops source-derived state/dynamic-regexp caches without
reloading definitions or invalidating formats/themes. Caller-owned native State copies are
not erased; neither this nor destruction promises cryptographic memory zeroization.

Language tags first use filename-extension lookup, preserving host overrides and extension
case, then case-insensitive definition names/aliases. `sh` / `bash` / `shell`, `ps1` /
`powershell`, `js` / `javascript`, `ts` / `typescript`, `py` / `python`, and `rs` / `rust`
share the same policy for source, preview and export. Diagram dispatch remains host policy,
independent of source highlighting.

Diagram and typesetting code blocks support these tags:

| Language | Native code-block tags |
| --- | --- |
| PlantUML | `plantuml`, `puml`, `pu` |
| Mermaid | `mermaid`, `mmd` |
| Flowchart.js | `flowchart`, `flow` |
| Graphviz DOT | `graphviz`, `dot`, `gv` |
| LaTeX | `latex`, `tex`, `ltx` |
| Typst | `typst`, `typ` |
| WaveDrom / WaveJSON | `wavedrom`, `wavejson` |

`flowchart` means the Flowchart.js `node=>type` DSL, not Mermaid's flowchart syntax;
use `mermaid` for the latter. These are native source-highlighting definitions, not
new diagram renderers. Graphviz files also recognize the standard `.gv` extension.

Rebuild **all** downstream consumers: removal of external code/math symbols and the changed
`MarkdownEditorConfig` layout are a coordinated source/ABI cutover. VTextEdit's SOVERSION
is **13** in both project declarations. Standalone dependency build options are documented
in `libs/syntax-highlighting/README.md`.

## Font colors in Markdown

The source editor colors the contents of matched `<font color=red>text</font>` tags.
`color` accepts named colors and hex values such as `#008000` or `#0f0`, with or without
quotes. Nested colors restore the enclosing color when closed; contents can span lines,
but each tag must fit on one line. Bold, italic, and other Markdown formatting is retained.
The tags remain visible, and the source is not rewritten.

Invalid or missing colors inherit a matched enclosing font's color. Unclosed tags do not
color the rest of the document. Tags inside Markdown code, comments, or HTML raw-text
elements are not interpreted. This is `color`-attribute support, not general CSS styling.

## Typst editor (optional)

`VTypstEditor` is additive: it contains a `VTextEditor`, not a Markdown editor, and uses
one source document, undo history and compiler session across two modes:

| `VTypstEditor::Mode` | Presentation |
| --- | --- |
| `Edit` | Editable source with independent in-place and live previews. |
| `Read` | Source hidden and input disabled; the PDF fills the widget. |

`setInplacePreviewEnabled(bool)` controls source-attached compiled output cards;
`setLivePreviewEnabled(bool)` controls the side-by-side PDF in Edit. Either, both, or
neither can be enabled. Their getters are `isInplacePreviewEnabled()` and
`isLivePreviewEnabled()`, with corresponding `inplacePreviewEnabledChanged(bool)` and
`livePreviewEnabledChanged(bool)` signals. The library starts in Edit with in-place on
and live off. These runtime preferences survive Read and configuration changes; changing
them in Read does not reveal source or hide the PDF. They are not persisted settings.

Side-by-side mode synchronizes vertical scrolling in both directions, including PDF
keyboard and page navigation. Synchronization uses relative scrollbar progress, not
source-to-output mapping, so corresponding text may not line up in uneven layouts.
It preserves the source cursor, selections, focus and undo history. Horizontal scrolling
is independent, and synchronization pauses when either side has no vertical scroll range.
Synchronization is inactive in Read or with live preview off. Presentation changes,
zoom and PDF publication do not force alignment. The next scroll uses the current ranges.

Moving the source cursor in side-by-side mode also flashes an accent marker three times
at the corresponding PDF location, using Typst's source mapping rather than scroll ratios.
The first mapped location is revealed if off-screen; an already visible target does not
move the preview. Headings use their semantic document locations, so both cursor flashes
and **Show cursor in output** target the actual heading, not a copy of its text in an
outline. This also applies when the outline and heading share a page.
The marker does not change either selection, source history or focus.
Rapid cursor moves replace earlier requests. While the PDF is stale, highlighting waits
for the current compilation to be published; leaving side-by-side editing cancels it.
Read-mode PDF clicks keep the PDF-only presentation and do not navigate to source.
**Show cursor in output** enables Live Preview when needed in Edit, without changing
in-place preview; in Read it keeps the PDF-only presentation.

In-place previews have no panel background, navigation controls, title/page rows, or
internal scrollbar. Repeated inline occurrences appear left-to-right in evaluation order,
in a content-sized row aligned to the source span's start on its visual line. With wrapping,
the row scales down together to fit the remaining width to the right. In no-wrap mode,
it follows the source during horizontal scrolling and remains fully reachable.
Block occurrences and page fragments within each occurrence remain vertically stacked.
Scrolling over previews scrolls the source editor; existing layout reservations keep
previews separate from their source and neighboring content.
Clicking a preview does not select source or change modes. Authored backgrounds inside
the compiled output remain intact.

Changing modes or preview toggles does not reload source, clear undo or mark it modified.
`setReadOnly()` records the host's explicit policy; `isReadOnly()` returns that policy.
Effective source read-only is also true in `Read`, and leaving it restores the explicit
policy. Programmatic source updates remain possible while the source is hidden. Use
`getTextEditor()` for source editing, find/replace and input modes, and `document()` for
the shared `QTextDocument`.

`VTypstEditor` has no toolbar: it owns the source/preview area and diagnostic list.
Both demo entry points build the mode/status/retry row and PDF controls in `demo/main.cpp`.
Hosts can supply their own controls using `setMode()`, `compileStatusChanged`,
`retryCompilation()` and `showOutputAtCursor()`, plus the public PDF API:

* `pdfZoom()` / `setPdfZoom()`, `fitPdfWidth()` and `fitPdfPage()` control magnification.
* `setPdfSearchText()` and `findNextPdfMatch(backwards)` search the displayed PDF.
* `currentPdfPage()`, `pdfPageCount()` and `goToPdfPage()` use zero-based page indices;
  before publication the current page is `-1` and the count is `0`. `pdfNavigationChanged`
  notifies hosts after vertical navigation or PDF publication. Counts describe displayed
  output, not an update still held behind a selection.
* `hasPendingPdfUpdate()`, `pdfUpdateAvailableChanged` and `publishPendingPdfUpdate()`
  let hosts offer an explicit update action without discarding a PDF selection on arrival.
  In combined editing, cards can advance to the newest compilation while a selected PDF
  retains the prior output until publication is accepted.

Seed controls from the getters before relying on signals; initialization may have already
changed state. The demo exposes Edit/Read plus the two preview toggles, and shows PDF
controls in Read or live Edit. It blocks control signals while reflecting native state.
Modes and toggles preserve PDF selection even when hiding the preview transfers focus
to the source editor.

### Document outline

`VTypstEditor::getHeadings()` returns a `const QVector<TypstHeadingInfo> &`.
`headingsUpdated(const QVector<TypstHeadingInfo> &)` publishes each accepted compiled
outline, following `VMarkdownEditor`'s flat heading-list convention. Copy the vector to
retain it across updates; the getter's reference is borrowed until the next update.

Entries are in evaluated document order across the **whole main document**, including
imports and generated occurrences, regardless of the active source file or preview mode.
Each entry has:

* `m_title`: evaluated body plain text, without automatic heading numbering. Empty
  titles are retained.
* `m_level`: resolved positive nesting level, including Typst offsets and levels above six.
* `m_file`, `m_startPos`, `m_endPos`: source identity and half-open LF/UTF-16 offsets within
  that file. Paths are project-relative with `/` separators, or `@package` paths.
  Unmappable headings remain in the list with an empty file and `-1` offsets. Generated
  occurrences may share a source span; they are not deduplicated.

The list honors Typst's `outlined` property, not the PDF-only `bookmarked` property.
It is not a scan of literal `=` lines and does not contain copies of headings rendered
inside `#outline()`.

The getter is empty before the first successful compilation. Source/overlay/project changes,
active-file changes, dependency invalidation and compiler resets clear stale ranges immediately;
a nonempty list being cleared emits an empty update. Failed compilation leaves it empty.
A successful heading-free document also emits an empty update. Listen to `headingsUpdated`
for publication, rather than assuming `compileStatusChanged(Ready)` runs afterward.
Mode changes alone preserve the outline, and a PDF selection delaying preview publication
does not delay the current outline. Retrieval never edits source or undo history.

For source-editing commands, `getSourceHeadings()` returns a borrowed
`const QVector<TypstSourceHeadingInfo> &` from the same accepted snapshot. Each record contains
`m_startPos`, `m_endPos`, the syntactic `m_level`, and `m_headingIndex` into `getHeadings()`
(or -1 for a hidden `outlined: false` heading). Ranges use the active file's LF/UTF-16 offsets.

The source list is available only when **every** evaluated heading, including hidden ones,
matches one top-level `=` AST heading in active-file source order with the same level. Nested,
functional, generated, imported, repeated and transformed headings disable source mapping;
the navigation outline is unchanged. An empty source list is not permission to infer boundaries
from visible headings or text patterns. Source edits must preserve hidden section boundaries,
revalidate the accepted snapshot and permissions, and maintain their own undo transaction.
Listen to `headingsUpdated` for both lists; invalidation clears them together, including documents
whose source headings are all hidden.

Deploy the matching native Typst shared library with VTextEdit; its ABI and required
capabilities are checked before using compiled output.

### Compile text to SVG or bitmap

With Typst enabled, `<vtextedit/typstcompiler.h>` exposes `vte::TypstCompiler`, an
asynchronous compiler independent of `VTypstEditor`. A `QGuiApplication` and a running
Qt event loop suffice; no editor widget is constructed. Create and use the compiler on
the same thread, and keep it alive until `finished` is emitted. The application owns
`TypstRuntime` and must keep it alive until every editor/compiler has been destroyed.

```cpp
vte::TypstRuntime runtime; // Include <vtextedit/typstruntime.h>; after QGuiApplication.
vte::TypstEditorConfig config;
config.m_runtime = &runtime;
// Optional: config.m_projectRoot, m_mainFile, m_fontPaths, ...
vte::TypstCompiler compiler(config);
QObject::connect(&compiler, &vte::TypstCompiler::finished,
                 [](const vte::TypstCompiler::Result &result) {
    if (!result.isSuccess()) {
        qWarning() << result.m_error << result.m_diagnostics;
        return;
    }
    for (int page = 0; page < result.m_bitmapPages.size(); ++page) {
        if (!result.m_bitmapPages[page].save(QStringLiteral("page-%1.png").arg(page + 1)))
            qWarning() << "Could not save page" << page + 1;
    }
});
compiler.compileToBitmap(QStringLiteral(
    "#set page(width: auto, height: auto, margin: 6pt)\n"
    "$ integral_0^1 x^2 dif x = 1/3 $"), 2.0);
// Continue running this thread's Qt event loop with compiler still alive.
```

* `compileToSvg(text)` produces UTF-8 SVG documents in `Result::m_svgPages`.
  `compileToBitmap(text, pixelsPerPoint = 1.0)` produces native Typst RGBA `QImage`s
  in `m_bitmapPages`. One entry per page, in document order; only the requested format
  is populated. SVG is vector output, not an embedded raster. Bitmap scale 1 is 72 dpi;
  scale 2 is 144 dpi. Scale must be finite and positive.
* The source controls page size and background. Pages exclude printer bleed, but are
  not automatically cropped or made transparent. The example uses auto-sized pages
  for a formula; use `fill: none` in the page settings for transparency.
* Each accepted call returns `true` and emits `finished(Result)` asynchronously once.
  A busy instance returns `false` without queuing another job or emitting an extra
  completion. `isCompiling()` is false in `finished`; a slot can submit the next job
  immediately. Destruction retires pending work without a completion; the runtime
  retains any active native invocation until it returns.
* Results own their data and can outlive the compiler or later jobs. An empty `m_error`
  means success; `m_diagnostics` contains compilation warnings/errors with available
  source file and LF/UTF-16 offsets. Any failure clears both page vectors, including
  pages rendered before a later error. There is no partial-success result.
* Constructor settings are copied. Text overlays `m_mainFile` in memory, with CR/CRLF
  normalized to LF; disk source is never overwritten. An empty project root resolves
  to the current directory at construction. Imports/assets, font/package paths,
  download opt-in and the application-owned runtime follow `TypstEditorConfig`. No editor overlays
  are implicitly shared. File changes never trigger unsolicited export jobs; a
  dependency change during compilation fails the job instead of retrying it.
* `m_compileTimeoutMs` is a soft deadline for each operation, including queueing.
  Expiry discards output but cannot interrupt arbitrary native code; Retry waits for
  the active call to return. `m_maxRasterPixels` bounds each bitmap page.
  `m_maxCacheBytes` also bounds the sum of returned page bytes, and each binary payload
  is at most 128 MiB. Session budgets are not a process-wide memory ceiling. Native SVG
  generation builds its string before checking its size; oversized output is not copied
  or cached. `m_maxPdfBytes`, debounce and presentation settings do not control exports.

Export compilation skips highlighting, outlines and editor-only preview metadata.
The runtime uses two serial compile/render lanes and a separate parse-only scanner
lane; sessions stay on their assigned lane. Destroy editors/compilers first, then
drain the runtime before destroying the Qt application. Shutdown does not pump GUI
events and can wait indefinitely for a stuck native call. Catchable Rust panics become
errors and poison that session, but native faults, aborts and allocation failures
can terminate the host. A missing shared library can prevent application startup.

`TypstCompiler::collectImageReferences(sources, &runtime, &error)` parses one to three
sources without evaluation or filesystem access. Its synchronous caller waits at most
ten seconds without pumping events. A busy, stopped or timed-out scanner fails
conservatively; only complete scans may prove absence for image deletion.

### Building and running

`VTEXTEDIT_ENABLE_TYPST` defaults to **OFF**. Disabled builds do not build the Rust library or
`VTypstEditorDemo`, install the Typst headers, or require Rust/Qt Pdf. All editors require
Qt 6.9 or newer and the build dependencies listed above. Enabled builds additionally require
Cargo with pinned **Rust 1.99.0**, the locked backend dependencies (official Typst crates
pinned to **0.15.1**), and **Qt 6 Pdf**. On Windows use an MSVC Qt kit for Qt Pdf, not MinGW.

The preview is QWidget-only: it uses public Qt Pdf APIs, not PdfWidgets, Qt Quick/QML,
WebEngine, a browser, or a Tinymist/LSP server. The Typst CI baseline is Qt 6.10.3;
the native Windows/MSVC Qt 6.10.3 demo has been exercised. This is not a claim that
Linux or the full regression/packaging matrix has passed.

For a single-configuration Ninja build (replace the Qt prefix with your installed kit):

```sh
rustup toolchain install 1.99.0 --profile minimal
cmake -S . -B build-typst -G Ninja -DCMAKE_BUILD_TYPE=Release -DQT_DEFAULT_MAJOR_VERSION=6 -DCMAKE_PREFIX_PATH="/path/to/Qt/6.10.3/kit" -DVTEXTEDIT_ENABLE_TYPST=ON
cmake --build build-typst --target VTypstEditorDemo VTextEditDemo
./build-typst/bin/VTypstEditorDemo
./build-typst/bin/VTypstEditorDemo --typst-file /path/to/project/main.typ
./build-typst/bin/VTextEditDemo --typst
cmake --build build-typst # Build all installable targets before installing.
cmake --install build-typst --prefix install-typst
```

On Windows use the `.exe` names from a developer shell with the Qt runtime available.
Multi-configuration generators may place demos in a configuration subdirectory; build
and install with `--config Release`. `VTypstEditorDemo` starts Typst directly, without
`--typst`. `VTextEditDemo` retains its Markdown default and supports `--typst` when enabled;
it also accepts `--typst-file` after `--typst`. Without a file, the Typst demo uses an
embedded copy of `demo/data/example_files/example.typ` and an unsaved `lib.typ` import.
With a file, its directory becomes the project root and its basename the main entry;
the demo is not a project-root discovery tool.

The bundled showcase covers text and show rules, headings/outline/lists, math, tables,
figures, SVG/raster images, a computed sine graph, layout/templates, programming/imports,
CSV/JSON data, counters/state, cross-references, footnotes and citations/bibliography.
All example data is embedded; no package downloads are needed. In **In-place preview**,
try **Repeated occurrences** (red and blue formulas shown together) and **Sequential page
fragments** (scroll the editor through one multi-page equation to its final row).

CMake builds the `cdylib` with locked Cargo dependencies and links it through
`VTextEditTypst`. Windows deploys `vtextedit_typst.dll` beside consumers; Linux installs
`libvtextedit_typst.so.1` in `CMAKE_INSTALL_LIBDIR`; macOS uses
`libvtextedit_typst.1.dylib` with an `@rpath` install ID. VNote stages the macOS library
in `Contents/Frameworks`. For cross compilation set `VTEXTEDIT_TYPST_RUST_TARGET`
to the matching Rust target triple; Apple universal builds combine both slices.
There is no helper executable, configurable backend path or executable fallback.
Hosts must supply `TypstEditorConfig::m_runtime` explicitly; demos own it before
their windows. Installing targets does not itself bundle all Qt/native dependencies.

### Typst editor and document fonts

Add `typst-editor-styles.Text` to your `text-editor.theme` to set the source editor's
base style and default document fonts:

```json
{
  "typst-editor-styles": {
    "Text": {
      "font-family": "Consolas, DejaVu Sans Mono",
      "font-size": 14
    }
  }
}
```

Merge this section into the existing theme. `font-family` is an ordered, comma-separated
list; blank entries are ignored. `font-size` is a positive integer in points. The source
editor inherits omitted properties from `editor-styles.Text`; other editors are unaffected.
Only font properties explicitly set in `typst-editor-styles.Text` become document defaults
for PDF and in-place previews and `TypstCompiler` SVG/bitmap exports. Omitted font properties
retain native Typst defaults in compiled output, so existing themes keep their behavior.

Authored Typst `set`, `show`, and `text(...)` styles take precedence. Source zoom and
`m_enableThemeStyleInPreview` do not change these document font defaults. Source colors and
decorations in this section are editor-only; the existing preview-color defaults remain
preview-only. Exported typography therefore depends on the supplied theme unless the
Typst document explicitly specifies its fonts.

### Typst source highlighting themes

Typst elements use `TypstEditorConfig::m_textEditorConfig->m_theme`, the same vtextedit
JSON theme as the Markdown editor. Add `typst-syntax-styles` alongside
`markdown-syntax-styles`. Each entry is either a format object or a reference to an
explicitly defined Markdown style in that same file:

```json
{
  "metadata": {"type": "vtextedit", "name": "Shared"},
  "markdown-syntax-styles": {
    "H1": {"text-color": "#222222", "font-size": 17, "bold": true},
    "STRONG": {"bold": true},
    "EMPH": {"italic": true}
  },
  "typst-syntax-styles": {
    "heading": "@markdown-syntax-styles:H1",
    "strong": "@markdown-syntax-styles:STRONG",
    "emph": "@markdown-syntax-styles:EMPH",
    "keyword": {"text-color": "#0057ae", "bold": true},
    "string": {"text-color": "#bf0303"}
  }
}
```

This is a partial theme example; keep your existing `editor-styles` and other sections.
Typst keys are lowercase parser kinds: `comment`, `punctuation`, `escape`, `strong`,
`emph`, `link`, `raw`, `label`, `ref`, `heading`, `listmarker`, `listterm`,
`mathdelimiter`, `mathoperator`, `mathgroupingparens`, `keyword`, `operator`, `number`,
`string`, `function`, `interpolated`, and `error`. The parser currently has one `heading`
kind for all levels, one `listmarker` kind for list markers, and one `raw` kind for inline
and block raw text.

References use the exact, case-sensitive `@markdown-syntax-styles:NAME` spelling and
resolve when the theme is loaded. The target must be a known Markdown style with a
format object in the same file. References cannot chain or add property overrides;
use a literal object instead. Missing entries, invalid values, and unresolved references
add no syntax formatting. An empty object uses the base `editor-styles.Text` format with
any `typst-editor-styles.Text` overrides. Custom themes without the syntax section leave
Typst syntax unstyled; the
bundled default theme supplies mappings and Typst-specific colors.

Formats support the existing foreground/background colors, font family, point size,
bold, italic, underline, and strike-through properties. Explicit `false` disables a
decoration; unspecified properties inherit the base text format. Explicit syntax font
sizes follow editor zoom (minimum 2 points); unspecified sizes inherit the editor font.
Load the theme with `Theme::createThemeFromFile()`, assign it to `m_textEditorConfig->m_theme`,
and apply it through `VTypstEditor::setConfig()`.

`m_syntaxTheme` remains the KSyntaxHighlighting theme for code highlighting elsewhere;
it no longer controls Typst elements. Syntax-specific formats do not change compiled output;
only the document font defaults in `typst-editor-styles.Text` do.

### Host API and project identity

Link your host against the enabled `VTextEdit` target; it publishes the
`VTEXTEDIT_ENABLE_TYPST` compile definition. For example, within an initialized QWidget
application, with `parent` supplied by the host:

```cpp
#include <vtextedit/typsteditorconfig.h>
#include <vtextedit/vtexteditor.h>
#include <vtextedit/vtypsteditor.h>

auto config = QSharedPointer<vte::TypstEditorConfig>::create();
config->m_projectRoot = QStringLiteral("/absolute/path/to/project");
config->m_mainFile = QStringLiteral("main.typ");
config->m_allowDownloads = false; // Default: installed packages only.
auto editor = new vte::VTypstEditor(
    config, QSharedPointer<vte::TextEditorParameters>::create(), parent);
editor->setFileOverlay(QStringLiteral("lib.typ"), QStringLiteral("#let mass = 7\n"));
editor->setFileOverlay(QStringLiteral("main.typ"),
    QStringLiteral("#import \"lib.typ\": mass\n$ E = #mass c^2 $\n"));
editor->setMode(vte::VTypstEditor::Mode::Edit);
editor->setInplacePreviewEnabled(true);
editor->setLivePreviewEnabled(true);
```

`TypstEditorConfig` wraps `m_textEditorConfig` and provides helper/root/main-entry paths,
`m_fontPaths`, `m_packagePaths`, `m_allowDownloads`, `m_debounceMs`, `m_compileTimeoutMs`,
`m_maxPdfBytes`, `m_maxCacheBytes`, `m_maxRasterPixels`, `m_previewMaxHeight` and
`m_initialZoom`. Apply changes through `VTypstEditor::setConfig()`, not the contained
source editor's `setConfig()`, so Typst highlighting and preview settings are refreshed.
`m_previewMaxHeight` bounds the scaled height of each page fragment, including padding,
not the total sequential preview. The host reserves the complete sequence while only
painting and requesting rasters for the visible editor slice.

Overlay paths are project-root-relative. Unsaved overlays take precedence over disk;
the host supplies other open buffers with `setFileOverlay()`/`removeFileOverlay()`.
Updating the active file overlay replaces its source text. `setProject(root, mainFile)`
changes compilation root/entry, while `setActiveFile(file)` changes this editor buffer's
identity, not its contents. For Save As or switching files, the host must explicitly
update project/active identity, supply the appropriate text and remove obsolete overlays.
The active buffer stays an overlay while open; switch identity before removing it.
The helper does not save or rewrite source. Compiler snapshots use LF text and UTF-16
half-open source offsets; source saving still follows the host's line-ending policy.

Local files and installed packages work offline. `m_allowDownloads` defaults to false;
missing packages produce diagnostics rather than implicit network access. Opting in
allows helper-side Typst package downloads. File access is constrained to the selected
project and package roots, but a separate helper process is **not an OS sandbox**.
`compileStatus()`, `compileMessage()`, `diagnostics()` and their signals expose state;
`retryCompilation()` explicitly retries after a failure. Missing helpers or compilation
errors leave source editing available; failed updates retain last-good output marked stale.

### Preview and navigation semantics

In-place cards show crops of the original compiled pages for supported equations, images,
tables and figures, including page backgrounds, clipping and surrounding overlap. They
are not independently compiled formula strings or editable generated pixels. Source stays
visible. Inline cards sit above their source line; when a short source span cannot fit
the rendered content, the layout reserves an exclusive band above that line while the
preview itself stays content-sized and source-aligned, rather than moving to the line margin. Repeated inline evaluations share a horizontal row
without wrapping; block evaluations and split-page fragments within an evaluation flow
vertically. There are no buttons, labels or nested scrolling.
Nested figure/table ownership avoids redundant cards. Unmapped/generated/imported objects
remain in the page preview rather than being attached to guessed active-source offsets.
While edits are being parsed, the last syntax highlighting and rendered in-place cards
stay visible. Their source ranges follow insertions and deletions, including line changes;
only spans deleted or replaced in full lose their cached display. Current parser results
replace the provisional highlighting. A compiled preview is staged until all its visible
page fragments have rendered, then its geometry and images replace the old cards together.
Superseded raster requests are cancellations, not “Preview unavailable” failures; continuous
typing keeps the last-good output through both compilation and rasterization. Compilation
or rendering failures retain that output. Displayed and pending images share the bounded
in-place cache budget; lowering configured limits may evict images to honor the new limits.
Changing the active file or project identity clears source-attached cached state rather
than applying it to another file.

Both PDF modes use Qt Pdf text extraction for **page-local** drag selection, Copy,
Select page text, search, zoom/fit and links. A drag is clamped to its owning page;
Select page text is not whole-document Select All. Math copies as PDF-extracted plain
text, not Typst or LaTeX source; reading order, ligatures and equations follow the PDF
text model. Active selection defers new output until the selection is cleared, pending
output is explicitly published, or focus returns to source editing. Switching between
read and side-by-side keeps the same pane and selection.

Visible PDF pages request physical screen resolution at the current zoom and display DPI.
Off-screen prefetch uses only spare capacity after visible pages are sharp; it does not
lower their resolution. If retained output and in-flight work leave too little room for
a full first paint, the new page can appear at reduced resolution and automatically
sharpen when that memory is released. Existing pixels remain visible during upgrades.
The byte/pixel limits and maximum raster dimensions still apply, including the temporary
space needed for both the retained image and its replacement.

PDF bytes are immutable, bounded in-memory buffers loaded through owned `QBuffer`s;
previewing does not write temporary PDFs. Each PDF document retains its buffer until
its renderer and document are retired. Compilation/export runs in the Rust helper;
Qt renders the PDF pages. In-place raster crops and PDF pages come from the same finished
document. Preview coordinates are **trim-page** points (1/72 inch), top-left origin,
y down, with the original page order. Printer bleed is excluded from preview PDF/raster
geometry; this viewer is not a print-production export UI. Resizing/zooming does not
change authored page settings or reflow the Typst document.

In Edit mode, click an element in the live PDF preview to move and focus the source cursor at
its compiler-mapped position; Ctrl-click also navigates to source. In Read mode, neither gesture
jumps to source or switches modes, including a mapping reply received after switching to Read.
Dragging still selects PDF text, and ordinary clicks on links still follow their destinations.
In-place cards remain passive.

`showOutputAtCursor()` and preview clicks use the displayed snapshot's compiler source mapping,
which is not guaranteed to map every generated object to editable source. Stale-output source
navigation is disabled. Imported-file navigation emits `sourceLocationRequested(file, start, end)`
for the host to handle. External URLs emit `externalLinkRequested(url)`; the host decides
whether/how to open them.

## License
This project is licensed under [GNU LGPLv3](https://opensource.org/licenses/LGPL-3.0).

Enabled Typst distributions must also deploy the matching Qt Pdf runtime and its actual
native dependencies, plus applicable Qt/PDFium notices. The helper declares LGPL-3.0-only;
Typst and other Cargo dependencies, embedded/system fonts, and installed/downloaded Typst
packages retain their own licenses. Review the locked dependency graph and the fonts/packages
you distribute, and ship required license texts, attribution and source/relinking materials
as applicable. CMake installation and Cargo.lock are not an automated complete license or
runtime-dependency bundle; deployment and license compliance remain the distributor's responsibility.

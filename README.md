# vtextedit

Reusable Qt 6 editor widget library powering [VNote](https://github.com/vnotex/vnote).

## Components

- **`VTextEdit`** — Base `QTextEdit` subclass with custom cursor, selection, auto-indent, scrollbar, and IME support.
- **`VTextEditor`** — Plain-text and source editor wrapping `VTextEdit`, with Normal, Vi (`katevi`), and VSCode input modes, code folding, syntax highlighting, completion, find/replace, indicators border, and spell checking (Hunspell via Sonnet).
- **`VMarkdownEditor`** — Markdown editor (`cmark`) with `MarkdownDocument`, concealment presets, in-place image previews, interactive table sheets (GFM pipe and HTML tables), host-rendered math and diagram previews, heading section numbering, and `<font color>` styling.
- **`VAsciiDocEditor`** — Native AsciiDoc editor (`asciiquack`) with `AsciiDocDocument`, outlines, code folding, concealment presets, shared interactive table sheets, opt-in in-place previews, and Read-mode HTML rendering.
  - Sanitize rendered AsciiDoc HTML before inserting it into a live viewer.
  - Call `flushPendingEdits()` on the GUI thread and confirm `Settled` before saving, replacing source, or closing the editor; keep the editor open if flushing does not settle so unresolved input is not lost.
- **`VRichTextEditor`** — WYSIWYG rich-text editor with Normal, Vi, and VSCode modes, inline/block formatting commands and state, task lists, tables, highlighted code blocks, optional fail-closed resource loading via `setResourceLoader()`, and semantic HTML serialization.
- **`VTypstEditor`** *(optional, `-DVTEXTEDIT_ENABLE_TYPST=ON`)* — QWidget-only Typst editor with `Edit` and `Read` modes, source-attached in-place previews, side-by-side live PDF preview, source↔PDF navigation, outlines, and native formatting commands. Also provides widget-independent `TypstCompiler` (SVG, bitmap, PDF, HTML, headings) and `TypstFragmentRenderer` (isolated math and markup SVG).
  - Requires an application-owned `TypstRuntime` (via `TypstEditorConfig::m_runtime` for editors/compilers, or directly in `TypstFragmentRenderer`) that outlives all consumers.

## Screenshots

| Markdown (`VMarkdownEditor`) | AsciiDoc (`VAsciiDocEditor`) |
| --- | --- |
| ![Markdown Editor](pics/markdown.png) | ![AsciiDoc Editor](pics/asciidoc.png) |

| Rich Text (`VRichTextEditor`) | Typst (`VTypstEditor`) |
| --- | --- |
| ![Rich Text Editor](pics/richtext.png) | ![Typst Editor](pics/typst.png) |

## Requirements

- **Qt 6.9+** — Core, Gui, Network, Svg, Widgets, LinguistTools, Core5Compat, matching Qt Gui private headers, and Qt Test (unless `-DVTEXTEDIT_BUILD_TESTS=OFF`). Qt 5 is not supported.
- **CMake 3.21+**, **Python 3**, and a **C++20-capable compiler** (the syntax catalog indexer uses C++20; library consumers need C++17). Neither KDE Frameworks/ECM nor Perl is required for normal builds.
- **Optional Typst support** — Cargo with pinned **Rust 1.99.0** (locked Typst **0.15.1** crates) and **Qt 6 Pdf** (on Windows, use an MSVC Qt kit).

Current development version: **17.0.0** (`SOVERSION 17`). Downstream consumers should rebuild when updating across ABI versions.

## Building and Testing

Initialize submodules first:

```sh
git submodule update --init --recursive
```

Configure, build, and run tests:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Set `CMAKE_PREFIX_PATH` if your Qt 6 SDK is not automatically discovered.

### CMake Options

| Option | Default | Description |
| --- | --- | --- |
| `VTEXTEDIT_ENABLE_TYPST` | `OFF` | Build the native Rust Typst backend (`vtextedit_typst`), `VTypstEditor`, `TypstCompiler`, `TypstFragmentRenderer`, and `VTypstEditorDemo`. |
| `VTEXTEDIT_BUILD_DEMOS` | `ON` | Build `VTextEditDemo` (and `VTypstEditorDemo` when Typst is enabled). |
| `VTEXTEDIT_BUILD_TESTS` | `ON` | Build QtTest unit test targets. |

### Building with Typst

```sh
rustup toolchain install 1.99.0 --profile minimal
cmake -S . -B build-typst -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_PREFIX_PATH="/path/to/Qt/6.x/kit" \
  -DVTEXTEDIT_ENABLE_TYPST=ON
cmake --build build-typst --parallel
ctest --test-dir build-typst --output-on-failure
```

## Demos

Run `VTextEditDemo` to try each editor mode:

```sh
./build/demo/VTextEditDemo                # Markdown (default; --markdown)
./build/demo/VTextEditDemo --asciidoc     # AsciiDoc
./build/demo/VTextEditDemo --richtext     # Rich text
./build-typst/bin/VTextEditDemo --typst        # Typst (when VTEXTEDIT_ENABLE_TYPST=ON)
./build-typst/bin/VTextEditDemo --typst --typst-file /path/to/main.typ
```

When Typst is enabled, `./build-typst/bin/VTypstEditorDemo` also launches the Typst showcase directly (and accepts `--typst-file <path>`).

## Syntax Highlighting

`vtextedit` bundles **KSyntaxHighlighting 6.30.0** (`VSyntaxHighlighting`) with its syntax catalog and themes embedded by default. To add custom syntax or theme directories, call `VTextEditor::addSyntaxCustomSearchPaths(paths)` once before creating any editor or accessing the catalog.

For non-widget consumers, `<vtextedit/syntaxhighlighting.h>` exposes the same engine:

```cpp
const auto theme = vte::SyntaxHighlighting::resolveTheme(themeNameOrFile, dark);
vte::SyntaxHighlighting context(theme); // Thread-bound, reusable per batch.
const auto result = context.highlight(QStringView(source), language, cancellationFlag);
```

Native code-block highlighting includes diagram and typesetting languages (`plantuml`/`puml`/`pu`, `mermaid`/`mmd`, `flowchart`/`flow`, `graphviz`/`dot`/`gv`, `latex`/`tex`/`ltx`, `typst`/`typ`, `wavedrom`/`wavejson`). Maintainers regenerating the checked-in Perl-generated definitions can see [libs/syntax-highlighting/README.md](libs/syntax-highlighting/README.md#regenerating-checked-in-syntax-definitions).

## Bundled Dependencies and Translations

| Dependency | Role | Source |
| --- | --- | --- |
| `libs/syntax-highlighting` | KSyntaxHighlighting 6.30.0 | Submodule |
| `libs/cmark` | Markdown parser | Submodule |
| `libs/asciiquack` | AsciiDoc parser and scanner | Submodule |
| `libs/katevi` | Vi input mode engine | Bundled |
| `libs/sonnet` & `libs/hunspell` | Spell checking | Submodules |
| `tools/typst-backend` | Optional native Typst Rust `cdylib` | Bundled |

Translation catalogs are provided for Simplified Chinese (`zh_CN`), Japanese (`ja`), and Korean (`ko`) under `src/data/translations/`.

## License

Licensed under [GNU LGPLv3](https://opensource.org/licenses/LGPL-3.0).

Distributions with Typst enabled must also comply with the licenses and runtime deployment requirements of Qt Pdf, PDFium, the locked Rust/Typst Cargo dependencies (`tools/typst-backend`), and any bundled or distributed fonts and Typst packages.

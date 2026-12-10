# AGENTS.md – darktable

Instructions for AI coding agents working on darktable. It covers what agents
specifically get wrong; it is not an overview of the codebase.

**Read [`dev-doc/`](dev-doc/README.md) before changing a subsystem.** It is
darktable's in-tree developer documentation -- IOP module API, pixelpipe,
introspection, GUI helpers, shortcuts, the AI subsystem -- versioned with the
code, so it describes the checkout you have. Prefer it over the wiki wherever
the two disagree. Most bad agent patches come from inferring an API instead of
opening the page that documents it.

The [Developer's guide](https://github.com/darktable-org/darktable/wiki/Developer's-guide)
has the coding style, and [CONTRIBUTING.md](CONTRIBUTING.md) the social side.

## The one rule that matters most

**Every commit must compile on its own.**

`git bisect` is how darktable developers find regressions, and it is useless
across commits that do not build. A series where only the last commit compiles
is worse than one squashed commit, because it silently poisons the history for
everyone else.

If you produce a series, build at each step:

```bash
git rebase --exec 'cmake --build build' <base>
```

If you cannot or will not do that, squash into a single commit that builds.

Do not commit a "checkpoint" or "work in progress" state. Do not split a change
so that the halves only work together.

## Boundaries

Go ahead without asking: read anything, build, run the test suites, run
`darktable-cli`, and edit the files the task is about.

Ask first: adding a dependency, changing a public API or the database schema,
touching a subsystem the task did not name, and anything CONTRIBUTING.md calls
substantial -- discuss those before writing them, not after.

Finish at a staged change, and a drafted commit message if one was asked for.
Committing, pushing and opening the PR are the human's steps, and they will
usually not be asked for at all. Stage only the files the task touched -- never
`git add -A` over a tree you have not looked at -- and keep build output,
editor files and scratch notes out of it.

Never reformat, rename or tidy code the task did not touch, and never fix an
unrelated bug you notice in passing: mention it instead. Do not add a comment,
file or abstraction that nobody requested.

## Commits

Subject on one line, under about 72 characters, no full stop. Prefix with the
area (`history:`, `exif:`, `bauhaus:`, `cmake:`, `ci:`) when the subject alone
would not say which part of darktable moved. Common here, not required.

Both a bare subject and a subject plus body are normal; roughly half of recent
commits carry a body. A subject alone is enough when the diff explains itself
-- data additions, translation updates, version bumps, typos. Anything
behavioural earns a body saying what was wrong before and what the change does
about it, wrapped at about 72 columns. If you cannot tell which applies, write
the body: an unnecessary paragraph costs far less than a behavioural change
nobody can account for later.

```text
cmake: link libwayland-client when GTK3 has the Wayland backend

gui/gtk.c calls into libwayland-client directly to detect server-side
decoration support, but gtk+-3.0.pc does not list wayland-client. The
symbols were only resolved by accident, via libgdk-3's own DT_NEEDED,
which breaks on distros linking with `-Wl,--no-undefined`.

Fixes #1234
```

Close issues with `Fixes #1234` or `Closes #1234` on its own line at the end,
or `Related: #1234` when the commit does not resolve the issue. In a series,
only the commit that completes the fix carries the closing keyword. A
reference never replaces the explanation: "fix #1234" alone is useless to
anyone reading `git blame` without a browser, and the history outlives the
issue tracker.

Describe the change, not the process that produced it. "address review
comments" and "second attempt" mean nothing to a later reader who cannot see
the thread.

Commit trailers are rare here. Disclose AI assistance in the pull request
description instead of inventing a trailer convention.

## Build

The README's Compile section has the commands, for the `build.sh` route and
for driving cmake by hand. What it does not say:

- `--enable-ai` and `-DUSE_AI=ON` are the same switch: `build.sh` uppercases
  the feature name and prefixes `USE_`. The features are `ai`, `camera`,
  `colord`, `gmic`, `graphicsmagick`, `imagemagick`, `jxl`, `kwallet`,
  `libsecret`, `lua`, `mac_integration`, `map`, `mcp`, `opencl`, `opencv`,
  `openexr`, `openmp`, `unity`, `wayland` and `webp`. Left alone, cmake
  enables what it autodetects; a flag forces one feature either way
- to check that a change compiles you need neither prefix nor install: drop
  `--install --sudo`, or stop after `cmake --build`
- on Windows, build in the MSYS2 UCRT64 shell, not a plain Windows prompt --
  the toolchain and every dependency come from `mingw-w64-ucrt-x86_64-*`.
  `build.sh` works there with `--build-generator Ninja` and no `--sudo`
- if `AGENTS.local.md` gives its own build or run commands, use those instead:
  how a checkout is built is a local matter, not a project convention

Verify with a real build before proposing changes. A change that has only been
reasoned about is not finished. If you touch code behind an `#ifdef`, build
with that feature both on and off. The disabled path is where broken stubs
hide.

## Testing

Unit tests use cmocka and need `-DBUILD_TESTING=ON` plus `libcmocka-dev`.

Integration tests live in `src/tests/integration/` and check pixel output
against a reference within dE < 2, with OpenCL both off and on:

```bash
cd src/tests/integration && ./run 0001-exposure
```

They need ImageMagick's `compare` and python3 with `opencv`, `numpy` and
`colour-science`. **Run them if you touch the pixelpipe or any `src/iop/`
module.** They are the only thing that catches a change which builds, runs, and
quietly alters everyone's images.

`darktable-cli` runs the pipeline headless and is the fastest way to exercise a
change without the GUI:

```bash
darktable-cli <input> [<xmp>] <output>       # render one image
darktable-cli ... -d perf                    # timing output
darktable-cli ... --bench-module <module>    # run a module 50x, report timing
```

## Verify what you claim

The most common failure is confident output that was never executed.

- Read the code you are changing before changing it. Do not infer an API from
  its name
- When you state a fact about the codebase, cite the file and line you read it
  from
- Run the app, or at least the code path, when the change is user-visible.
  `darktable-cli` runs headless
- Say plainly what you did not verify. "This builds but I have not run it" is
  useful; silence is not
- Do not invent file paths, function names, config keys or CMake options. If
  you are unsure whether something exists, check
- Do not claim something works because it should

## Code style

The rules are in the
[Developer's guide](https://github.com/darktable-org/darktable/wiki/Developer's-guide),
and the file you are editing shows most of them. The parts you would not
infer:

- **There is no `.clang-format` for darktable's own code, and no
  `tools/beautify_style.sh`.** Both were removed deliberately (`46b054cf15`,
  `b734b014cf`), though the wiki still mentions the script. The
  `.clang-format` files under `src/external/` belong to vendored projects; do
  not apply them to darktable code
- **SQL is formatted by hand.** Do not reflow, re-indent or tidy a query
- parallel loops use darktable's macros (`DT_OMP_FOR`, `DT_OMP_FOR_SIMD`), not
  bare `#pragma omp`
- file-local functions are `static` and start with an underscore, as in
  `_version_compare()`; public ones take a `dt_` prefix
- the vim/kate modeline footer is maintained by `tools/update_modelines.py`.
  Keep it when editing and do not hand-write one

Match the file you are editing, and do not reformat lines you did not
otherwise need to change.

## Comments

Comment the *why*, not the *what*. A comment restating the code is noise; a
comment explaining a non-obvious constraint saves the next person an hour.

- Record why a surprising choice was made, and what breaks without it
- Cite `file.c:line` when the reason lives in another file
- Do not narrate your process, leave TODO notes about your own work, or
  describe what the code "will" do
- Delete comments your change makes untrue. A stale comment is worse than none
- `FIXME` and `TODO` are established here, but use them for real pre-existing
  problems that outlive your change, not as a reminder to finish work you are
  in the middle of

Keep them short. If a comment needs five lines, usually the code needs
restructuring.

### Language and casing

**American English.** The tree uses `color`, never `colour`; likewise `center`,
`normalize`, `gray`, `canceled`. This covers comments and translatable strings
alike, and in strings it is not cosmetic: the `po/` catalogues translate from
American English, so a British spelling silently breaks the msgid that every
translation is keyed to.

**Comments and user-visible strings start lowercase, with no full stop at the
end:**

```c
// the encoder emits 1024x1024 regardless of the requested size
```

For strings this matters beyond style. `po/en@truecase.po` is a translation
whose whole purpose is to capitalize darktable's interface for English users
who want that, and it works only because the source strings are lowercase.
Capitalizing at the source both duplicates and defeats it. Normal
capitalization and punctuation inside a longer comment are fine; the rule is
about how it opens and closes.

**Plain ASCII punctuation.** Write `-`, not `–` or `—`, and straight quotes,
not curly ones. A typographic dash is correct in a numeric range such as `2–4`
or `0°–360°`, but not as a general substitute for other punctuation. Long
em-dashed asides read as machine-written and make an agent's comments stand out
from the code around them. Each one is standing in for punctuation that reads
better:

- an explanation or expansion becomes a **colon**:
  `// bail out early: the pipe has no input buffer yet`
- an aside becomes **commas**, or **parentheses** for a real digression:
  `// the decoder, which always emits 1024x1024, ignores the requested size`
- a contrast or abrupt turn becomes a **semicolon** or two sentences:
  `// it builds; it crashes on the OpenCL path`
- an afterthought tacked onto the end becomes a **full stop**, or gets cut

If none of those fit, the sentence is carrying two ideas, so split it. Short
declarative comments age better anyway.

## Pixelpipe code

**Reuse shared code before writing your own.**
  Search `src/common/`
  (`colorspaces_inline_conversions.h`, `math.h`, `imagebuf.h`,
  `iop_profile.h`, `darktable.h`) for the C path, and `data/kernels/`
  (`common.h`, `colorspace.h`, `color_conversion.h`, `rgb_norms.h`,
  `noise_generator.h`) for OpenCL. Do not re-implement colour conversions,
  clamping, norms, matrix multiplies, noise or buffer copies inline. If a
  shared function does not fit, say why in the PR

Read [`dev-doc/IOP_Module_API.md`](dev-doc/IOP_Module_API.md) and
[`dev-doc/pixelpipe_architecture.md`](dev-doc/pixelpipe_architecture.md) first;
[`dev-doc/New_Module_Guide.md`](dev-doc/New_Module_Guide.md) walks through
adding a module.

Most `src/iop/*.c` modules have a C `process()` and an OpenCL `process_cl()`.
Keep both in sync, or explain why not.

- input and output are different buffers; no in-place pixel work
- flat indexing over nested loops, `restrict` on pointers, `const` where
  possible
- pixels are 4-channel RGBA; align on 64 bytes, use `DT_ALIGNED_PIXEL`
- no branches, casts or function calls in inner loops

`src/iop/useless.c` is the annotated boilerplate for a new module.

## GUI code

Read [`dev-doc/GUI.md`](dev-doc/GUI.md),
[`dev-doc/imageop_gui.md`](dev-doc/imageop_gui.md) and
[`dev-doc/GUI_Recipes.md`](dev-doc/GUI_Recipes.md) first, and prefer
darktable's helpers (`dt_gui_*`, `dt_bauhaus_*`, `dt_ui_*`) over raw GTK: a
widget built the wrong way looks wrong under the themes.

darktable still builds against GTK3 only, but the GUI is moving to calls that
GTK4 keeps (#15920, #20433). Write new GUI code that way, so the migration does
not have to rewrite it. The compiler will not tell you: `GTK_DISABLE_DEPRECATED`
flags only what GTK3 deprecated, and most of what GTK4 removed never was. The
helpers in `src/gui/gtk.h` hide the GTK3/GTK4 difference, so only they change
at the switch.

| Instead of (gone in GTK4) | Use |
|---|---|
| `"button-press-event"`, `"button-release-event"` | `dt_gui_connect_click()`; `dt_gui_connect_click_secondary()` for right-click popups |
| `"motion-notify-event"`, `"enter-notify-event"`, `"leave-notify-event"` | `dt_gui_connect_motion()`, `dt_gui_connect_drag()` |
| `"scroll-event"` | `dt_gui_connect_scroll()` |
| `"key-press-event"` | `dt_gui_connect_key()` |
| `"focus-in-event"`, `"focus-out-event"` | `dt_gui_connect_focus()` |
| `gtk_get_current_event()`, `GdkEventButton` fields | the controller callback's arguments, `dt_gui_current_button()`, `dt_gui_current_state()` |
| `GtkMenu`, `"populate-popup"` | a `GMenu` and an action group on the parent, shown with `dt_gui_popover_menu_from_model()` |
| `gtk_dialog_run()`, `gtk_native_dialog_run()` | `dt_gui_dialog_run()`, `dt_gui_native_dialog_run()` |
| `gtk_box_pack_start()`, `gtk_box_pack_end()` | `dt_gui_box_add()`, `dt_gui_hbox()`, `dt_gui_vbox()`; set `hexpand`/`halign` on the child |
| `gtk_container_get_children()`, `gtk_container_foreach()` | `dt_gui_container_*()` |
| `gtk_widget_get_toplevel()` | `gtk_widget_get_ancestor(widget, GTK_TYPE_WINDOW)` |
| cursors through `gtk_widget_get_window()` | `dt_gui_cursor_set()` with a CSS cursor name |
| `gtk_widget_set_app_paintable()` | the `dt_transparent_background` CSS class |
| a `GTK_WINDOW_POPUP` window, `gtk_window_move()` | a `GtkPopover` placed with `gtk_popover_set_pointing_to()` |
| `gtk_button_set_image()` | an image in a box, as the button's child |
| widget style properties, `gtk_widget_style_get()` | CSS |
| the `destroy` and `*_event` vfuncs in a new widget class | `GObject` `dispose`, controllers |

Traps in those helpers:

- `dt_gui_connect_click()` reports every button. Check
  `dt_gui_current_button()`, which also gives the intended button when a
  shortcut synthesizes the press. `dt_gui_connect_click_secondary()` listens
  to the right button only, and routes right-click shortcut effects to the
  widget
- on GTK3 a controller on a widget without its own `GdkWindow`, such as a
  `GtkLabel` or a `GtkBox`, only hears events that reach one of its windowed
  children
- a `dt_gui_connect_focus()` callback can be neither disconnected by function
  nor used to stop the event. An entry that ends itself both on enter or
  escape and on focus loss needs a "done" flag, as the rename entries in
  `src/develop/blend_gui.c` have
- popover menu labels are read with mnemonics: pass any name a user typed
  through `dt_str_unmnemonic()`, or its underscores disappear
- `src/gui/gtk.h` redefines `g_signal_connect()` as a statement with a
  return-type check, so it returns no handler id. Use `g_signal_connect_data()`
  where you need one, or `g_signal_handlers_disconnect_by_data()`

Nothing GTK4-ready replaces `GtkEventBox`, `gtk_widget_show_all()` and
`gtk_widget_set_no_show_all()`, `gtk_container_add()` outside boxes, drag and
drop or `GtkClipboard` yet. Use them where you must, but no more:

- add a `GtkEventBox` only where GTK3 needs a window for the input at all, and
  attach a controller to it rather than a signal
- draw custom content only in a `GtkDrawingArea`, or a dtgtk widget built on
  one, never with a `"draw"` handler on a box or other container: GTK4 draws
  only through a drawing area's draw function or a widget's `snapshot`

No build compiles the `#if GTK_CHECK_VERSION(4, 0, 0)` branches yet; say so
when you add or change one. Converting existing GTK3 code is a `gtk4-prep:`
change of its own, not part of a feature.

## Pitfalls

- `dt_film_t` must be zeroed with `dt_film_init()` before `dt_film_new()`. It
  holds a mutex, and an uninitialised one SIGKILLs on macOS in a way that looks
  like OOM
- `synch_all` starts every pipeline node at its module's `default_enabled`
  before replaying history, so auto-applied modules run whether or not the
  history asked for them
- masks: raster masks are mutually exclusive with drawn and parametric ones in
  `blend.c`; they do not compose
- `piece->data` is sized by `params_size` unless the module implements
  `init_pipe()`. A `data_t` larger than the `params_t` then overflows the
  allocation, silently: `contrastntexture` shipped that way. Size the
  allocation by `sizeof(data_t)` rather than relying on the two structs
  staying in a fixed size relation
- pair the allocators: `free()` releases `malloc`/`calloc`, `dt_free_align()`
  releases the aligned family (`dt_alloc_aligned`, `dt_calloc1_align_type`,
  `dt_alloc_align_float`, ...). A mismatch does nothing on an ordinary Linux
  release build, where `dt_free_align` is a macro for `free()`, and is
  undefined on debug builds and Windows. Debug builds crash on purpose:
  `dt_alloc_aligned` returns an offset pointer so that plain `free()` fails
- the trap that follows: an `init_pipe()` using an aligned allocator must ship
  its own `cleanup_pipe()`. The default one calls `free(piece->data)`, which
  is the mismatch above
- a `params_t` is stored as raw bytes -- database blob, XMP, embedded history
  in exports -- and hashed whole for the pipe cache. Leave no byte
  indeterminate, padding included: `legacy_params()` should `calloc()` its
  result, not `malloc()` it
- CMake 4.x refuses `file()` writes into the source tree; write to
  `${CMAKE_BINARY_DIR}`
- data files copied with `FILE(COPY ...)` are only copied at configure time, so
  editing them does not refresh the build tree

## Pull requests

- One logical change per PR. A PR that fixes a bug *and* adds a feature *and*
  reformats a file cannot be reviewed or reverted cleanly
- Say in the description what you ran, and what you did not, keep it short. 
- Disclose that the change was written with AI assistance
- New user-visible strings need `_()`; new preferences need an entry in
  `data/darktableconfig.xml.in`
- Use the [PR template](https://github.com/darktable-org/darktable/blob/master/.github/pull_request_template.md)

### Release notes

A PR that changes what a user experiences needs an entry in
`RELEASE_NOTES.md`, in the same PR: maintainers will not merge without one.

The file's own sections are the guide to what qualifies -- *The Big Ones*,
*UI/UX Improvements*, *Performance Improvements*, *Other Changes*, *Bug
Fixes*, *Lua*, *Changed Dependencies*. Put the entry under the heading that
already fits rather than adding one.

Nothing a user cannot observe needs an entry: refactors, test-only changes,
CI, comments, typos, translation updates. Neither does a regression fixed in
the same cycle that introduced it, since no release ever carried it. Leave
the camera-support sections alone -- `Base Support`, `White Balance Presets`
and `Noise Profiles` are filled in at release time, not per PR.

Keep the entry in its own commit (`RELEASE_NOTES.md: <what changed>`), so a
fix cherry-picked to a release branch does not drag a note written for a
different version with it.

Write it to read like its neighbours, and say what the user gets rather than
how it was done:

```text
- Fixed a crash at the end of neural restore's raw denoise on certain
  sensor sizes, where blending the tile seams wrote past the edge of
  the image.
```

If you cannot tell whether an entry is needed, open the PR without one and
ask, rather than inventing one or skipping it quietly.

## Local instructions

If `AGENTS.local.md` exists in the repo root, read it too and follow it
alongside this file. It is untracked: one developer's own instructions for
this checkout, not the project's.

It can change how you work -- the build and run commands above, for instance.
It does not change what a PR may contain: the conventions in this file still
govern that.

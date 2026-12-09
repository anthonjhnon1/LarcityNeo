# Hybrid build: the Rust GPU layer under the C++ runtime

The C++ `larp.exe` runs titles before the C++ GPU port is finished: the Rust
`larp-gpu` (the released source by default, or the pinned reference in
`ref/src`; see "Which Rust source the bridge builds against") is linked into it
as a static library behind a C ABI, and answers everything the C++ side has
not taken over yet. Parts move from Rust to C++ one at a time (strangler
fig); the hybrid is the default `larp.exe` until the last one has moved.

## What is Rust, what is C++

| Part | Runs as | Where |
|---|---|---|
| CLI, config, log, loader, PE, formats, game tables | C++ | `apps/larp`, `larp_core`, `larp_loader`, `larp_pe`, `larp_formats`, `larp_game` |
| Console system API (kernel, files, xmem, input, audio, storage, ...) | C++ | `larp_hle` |
| `d3d12_xs.dll` imports | C++ functions that pass on to the installed layer | `hle/modules/d3d12x.h` (`GpuEntry`) |
| What the runtime tells and asks the GPU layer | C++ table of function pointers | `hle/gpu_hooks.h` (`GpuHooks`) |
| The device and every object it creates (queues, lists, resources, heaps, descriptors, pipelines, shader translation, presentation, upscalers, overlay) | **Rust** | `ref/src/crates/larp-gpu` (+ `larp-shader`, `larp-formats`, `larp-pipeline`, `larp-tracy`) |
| C++ `larp_gpu`, `larp_shader` ports | C++, checked against the Rust by refdiff and unit tests; **not on the title's path** in the hybrid until a slot is flipped | `src/gpu`, `src/shader` |

The cut is clean because `larp-gpu` does not depend on `larp-hle`: the Rust
runtime reached it through about a hundred plain functions, and the title
reaches it through object tables (the device's 160 slots and the tables of
the objects it hands out), which are Win64 function pointers either way.

## The pieces

- `ffi/larp-gpu-ffi` — Rust crate, `crate-type = ["staticlib"]`, path
  dependency on `ref/src/crates/larp-gpu`. Its own workspace root with a
  copy of the reference's `Cargo.lock` and release profile (thin LTO, line
  tables). Exports `larp_rs_*` functions: thin calls with C types. Where the
  Rust takes a closure, an `Option`, a `String` or a guard, the wrapper takes
  a callback, a flag plus a value, the caller's buffer, or keeps the guard
  per thread. Nothing in `ref/src` is edited; where the layer's item is
  private the wrapper goes through a public one.
- `include/larp/ffi/gpu_rust.h` — the C declarations, kept in step by hand.
- `include/larp/ffi/rust_gpu.h`, `src/ffi/rust_gpu_win.cpp` — the adapter
  (library `larp_rust_gpu`). `ffi::rust_gpu::install()` sends the layer's log
  to the C++ log, tells it the console model, and sets both tables
  (`hle::d3d12x::set_gpu_entry`, `hle::set_gpu_hooks`). What the C++ runtime
  keeps on its own side (the window-input handler, the every-report and
  present callbacks, xmem's mapped-pages answer) is registered with the Rust
  as functions that ask the runtime at each call.
- `src/ffi/rust_gpu_app.cpp` — `larp::app::install_gpu()` for a `larp` built
  with the option; `apps/larp/gpu.cpp` defines the pure C++ one otherwise.
- `include/larp/ffi/gpu_rust_runtime.h`, `ffi/larp-gpu-ffi/src/{opus,upscale}.rs` —
  what the C++ runtime takes from the library that is not the GPU layer's own
  interface: Opus decoding for `xapu.dll` (the `opus-pure` crate, as the Rust
  runtime; `hle::apu::set_decoder`) and the frame generators' lines for the
  upscaler import hook. `apps/larp/imports.cpp` installs them and the layer's
  side of the settings (`hle::settings::set_layer`), and hooks the upscaler's
  and the ray-tracing builder's imports. `tools/apu_smoke.cpp` checks the
  decoding against the Rust's output (`--target apu_smoke`).
- `cmake/RustGpu.cmake` — option `LARP_RUST_GPU` (default ON, affects only
  `larp.exe` and `rust_gpu_smoke`). Runs `cargo build --release --offline
  -j 4` with `RUSTUP_TOOLCHAIN=1.98.1` and imports the `.lib`. `larp_unit`,
  `refdiff` and the other tools never link it.
- `tools/rust_gpu_smoke.cpp` — the bridge with no title: installs the layer,
  makes the console device through `D3D12XboxCreateDevice`, calls the Rust
  device's table, calls the hooks, and checks that both sides' lines are in
  one log file. `cmake --build --preset <p> --target rust_gpu_smoke`.

### Build details

- Target folders beside the build trees, shared by the presets:
  `<build root>\ffi-target` (release C runtime: `msvc-release`) and
  `ffi-target-mdd` (debug C runtime: `msvc-debug`). Two, because the Rust
  crate compiles C++ (D3D12 Memory Allocator through `cc`), and MSVC does
  not link `/MD` and `/MDd` objects together; the Debug flavour passes
  `CXXFLAGS=-MDd` to `cc` and links with `/NODEFAULTLIB:msvcrt`. The Rust
  code is optimized in both.
- First build of a flavour: about 1.5 minutes at `-j 4`; afterwards cargo
  runs only when a file under `ffi/larp-gpu-ffi` changed.
- System libraries (from `rustc --print native-static-libs`): user32,
  shcore, wintrust, kernel32, ntdll, userenv, ws2_32, dbghelp (+ bcrypt,
  advapi32). D3D12 and DXGI are bound by name by the `windows` crates.
- A test release is `-DNEO_RELEASE=ON`: the build is named `neo-t<NEO_TEST>` and its window title ends in
  `Test <NEO_TEST>`. `NEO_TEST` (CMakeLists.txt, default 2) is the one place the number is written, so Test N
  is `-DNEO_TEST=N` or a new default, with no edit in the code. `-DLARP_BUILD` and `-DLARP_BUILD_TITLE` name a
  build by hand and are taken instead when given.
- A named build, `-DLARP_BUILD=<name>` (a release, as `neo-t2`), is also given to cargo as `LARP_BUILD`: the
  layer's window caption and its `larp build` line then say that name instead of `dev`, and over the released
  source the program writes no second `larp build` line of its own. `-DLARP_BUILD_TITLE=<text>` is the release's
  name in the window title (`apps/larp/edition.h`: `LarpCity Neo`, the edition's name everywhere a user looks;
  the adapter sets the text of the layer's own window at its first message, before the layer reads it for its
  caption).
- `-DLARP_RUST_GPU=OFF` gives the pure C++ `larp.exe` (the C++ layer as far
  as it is ported; unported methods fail with E_NOTIMPL).
- A diagnostics build of the Rust (`--features diagnostics`) is not wired
  into CMake yet; the pass recorder and `texevents::mips` exports need it.

### Log

The Rust layer logs with `tracing`. `larp_rs_log_init` installs a small
subscriber of our own (no `tracing-subscriber`): each event becomes one line,
`message key=value ...`, handed with its level and target to the C++
`larp::log_text`, which writes it in the C++ line form to the same file
(`play.log`), under the same level cap. A panic's message is sent as an error
first. Rust lines are written by the calling thread, C++ records by the
writer thread, so neighbours can be a few lines out of order; the times
tell.

## Which Rust source the bridge builds against

`cmake -DLARP_RUST_SRC=release|pinned|amd` (`cmake/RustGpu.cmake`; default `release`; `amd` is the AMD flavor,
in its own section below).

| | `release` (default) | `pinned` |
|---|---|---|
| Source | the released Rust source, commit 06c7b857, checked out at `LARP_RUST_RELEASE_DIR` (default the tree's `third_party/larp` when it is there, else `<build root>/rel-src`; never edited) | `ref/src`, the snapshot the C++ ports were checked against |
| Manifest | written at configure time to `<build root>/ffi-manifest-rel/Cargo.toml`: the crate's own `Cargo.toml` with larp-gpu's path and the library's source path replaced, the release's `Cargo.lock` beside it | `ffi/larp-gpu-ffi/Cargo.toml` |
| Target folders | `<build root>/ffi-target-rel`, `ffi-target-rel-mdd` | `<build root>/ffi-target`, `ffi-target-mdd` |
| Crate feature | `release-src` | none |

The crate's sources are the same files for both; where the layer's interface
differs the wrapper is under `#[cfg(feature = "release-src")]`. Without the
release checkout the configure step warns and uses the pinned source. By hand:
`RUSTUP_TOOLCHAIN=1.98.1 CARGO_TARGET_DIR=<build root>/ffi-target-rel cargo build --release --offline -j 4 --manifest-path <build root>/ffi-manifest-rel/Cargo.toml --features release-src`.
Every crate the release needs is in the local registry (it adds `larp-core`
with `tracing-subscriber` and `thiserror` to larp-gpu's dependencies).

Why: with the pinned source the hybrid's shader cache matched no Rust cache
(the cache key hashes the translator's sources), so a user of the released
build would compile everything again. With the release source and the
Agility SDK exports below, a copy of the released build's cache is taken
whole: 19,391 shader cache hits, 0 misses, 5,938 pipelines loaded from their
blobs, 0 made without.

### What differs between the two sources, and what was adapted

Of the 193 layer functions the wrappers call, 5 no longer compiled and 24
compile unchanged with a changed body. The `#[repr(C)]` mirrors, `GpuHooks`
and the `d3d12_xs.dll` entry points (`d3d12x::exports`, `device::create`,
`root::*`) are unchanged in signature.

| Item | Pinned | Release | Adaptation |
|---|---|---|---|
| Window messages of the layer's own window | `on_window_input(fn -> Option<isize>)`, first call wins; the procedure returns the handler's result | `on_presenter_message(Option<fn -> bool>) -> Option<fn>`, replaceable; the procedure returns 0 for a handled message. Before it, the procedure now swallows `SC_KEYMENU` and Alt+Enter | `larp_rs_on_window_input` registers a `bool` handler that drops the C++ handler's result. Its only result is 1, for `WM_SETCURSOR`, which stops a parent window's handling; the layer's window has no parent |
| `fsr::prepare`, `ffx::prepare` | no argument | `(ffx::Library)`: `Amd` or `Ditto` (a second FidelityFX runtime, upscaler number 3) | `larp_rs_upscaler_prepare`: 1 and 2 pass `Amd`; 3 is new and passes `Ditto`. `apps/larp/imports.cpp` readies all three, each by itself, as run.rs's `dlss` |
| `mips::Loaded` | 4 fields | + `row_prefix_len` (the start of the placed bytes kept for the title's row reader, read back with `mips::placed_row_prefix`) | `larp_rs_mip_loaded_t` has the field and `larp_rs_mips_placed_row_prefix` reads the kept bytes back (the released source only; with the pinned one nothing is kept and the rows are rebuilt). `apps/larp/mips.cpp` follows mips.rs: the row reader takes the placed prefix while the layer has it |
| `nvprofile` (the driver's shader heap setting) | a module of larp-gpu, applied at the host device's start; `nvprofile::command` | moved to the program (`apps/larp/src/nvprofile.rs`: `own_name`, `query_heap_mb`, `install`, `remove`, `status`; `advisor.rs`); the layer no longer touches the driver's profile | `larp_rs_nvprofile_command` returns 3 (nothing to do here). Not ported to C++: the hybrid neither reads nor sets the shader heap size |
| Output size | the swap chain has the size of the largest presented plane | `set_present_size(w, h)` from the settings' output size, else the largest plane, capped by `set_default_present_cap` | new export `larp_rs_set_present_size`; the adapter (`src/ffi/rust_gpu_win.cpp`, `create_device`) gives it `hle::settings::output_size()`. Without it the picture is 3840x2160 (the UI plane) scaled down where the Rust build shows 2560x1440 |
| Agility SDK runtime | not in the C++ program (neither source: it is `apps/larp/src/agility.rs`) | the same, plus `agility::choose` | new `apps/larp/agility.cpp`: the program exports `D3D12SDKVersion` (620) and `D3D12SDKPath` (`.\D3D12\`), `d3d12.dll` is delay-loaded and `choose_agility` runs first in `main` (`LARP_AGILITY=0`, a missing folder or another version handled as in the Rust). Without it the layer ran on Windows' own runtime: no `ID3D12Device15`, and the host refused 5,334 of 5,938 cached pipeline blobs |

Exports added for the release, and where the C++ start calls each as run.rs does (each does nothing with the
pinned source):

- `larp_rs_set_default_present_cap`: `apps/larp/run.cpp`, 1920x1080 for the smaller console when no size is
  named (`hle::d3d12x::set_default_present_cap`).
- `larp_rs_configure_graphics_pipeline_residency`: `run.cpp`, the settings' `keep_graphics_pipelines` or
  `LARP_KEEP_GRAPHICS_PIPELINES` (`start::keep_graphics_pipelines`), before the shader cache is named.
- `larp_rs_render_phases_hooked`: `apps/larp/hooks.cpp`, after the detour of the render phases' build is
  placed. Only read with `LARP_KEEP_WORLD_LOAD=1`.
- `larp_rs_set_native_output`: `run.cpp`, where run.rs sets `larp_core::NATIVE_OUTPUT`, after the native
  ultrawide output (3440x1440, 5120x1440) is hooked into the title. The same call sets the C++ layer's own
  (`gpu::dxgi::set_native_output`). In the crate it is the feature `native-output` with an optional dependency
  on larp-core, which `cmake/RustGpu.cmake` turns on for `LARP_RUST_SRC=release` and whose path it rewrites
  with larp-gpu's.
- `larp_rs_hdr_display_info`: `hle/modules/display` reports HDR mode when the layer says the display shows it.
- `larp_rs_mips_placed_row_prefix`: see the table above.

What the release's front end tells the layer that has no export yet (none is
needed to reach the world):

- `on_alt_enter` (the settings keep the window mode), `set_borderless`,
  `hud_layout::*`, `planes::ask_exposure`, `nvapi::ask`,
  `overlay::perf::{key, size, set_size}`, `overlay::panels::set`,
  `overlay::show_painted`, `mfg`, `slfg` (the settings menu's rows and the
  frame generators of the release).
- `larp_core::i18n::initialize` (the layer's status texts are English
  without it).
- `hud_layout::virtual_hud` and its sizes (`LARP_EXPERIMENTAL_VIRTUAL_HUD=1`): the virtual HUD of
  hud_virtual.rs is not ported, so the legacy UI plane of a native ultrawide output stays 3840x2160 and the
  map's hover hook of mapmouse.rs is not placed.

(No longer here: the pipelines folder, which `start::pipelines_dir` chooses as run.rs does,
`LARP_PIPELINE_CACHE_DIR` before `pipeline_cache_dir` before `<cache>/pipelines`, and gives to
`use_pipeline_cache`; `hdr::display_info`; `larp_core::NATIVE_OUTPUT`.)
- `Counting<A>` (the program's allocator counted for the F9 panel's memory
  row).

Behaviour that changed inside functions the wrappers call unchanged:
`dlss::*` and `dlssfg::*` (DLSS frame generation through NGX, not
Streamline, which is gone: no `streamline\` folder is looked for; a third
upscaler), `shader_replace::open` (logs the folder taken; variant folders),
`regions::reserved` and `slotfree::defer` (new tables, same meaning),
`pager::alloc_map`, `pieces::make`, `mips::hand_out_loaded`,
`overlay::perf::toggle` (the panel now has sizes), `reflex::*`,
`alt_enter` (also the layer's own borderless messages), the status texts
(through `larp_core::i18n`).

### Ported C++ modules whose Rust file differs between the two sources

For a later re-check; nothing was re-ported. Changed lines (both sides, tests
inside the file included) between `ref/src` and the release, for every Rust
file a C++ module was ported from:

| Crate | Rust files (changed lines) |
|---|---|
| `larp-shader` | `emit/lower.rs` 2304, `emit/bitcode/opt.rs` 943, `emit/shader.rs` 180, `emit/mod.rs` 128, `lib.rs` 2: ported since from the release itself (the lowering, the clean-up passes, the shader builder, the translate driver), so nothing here is left to re-check but the list of sources |
| `larp-gpu` | `host.rs` 7379, `draw.rs` 1106, `shadow.rs` 672, `mips.rs` 151, `barriers.rs` 69, `queues.rs` 20, `texevents.rs` 8: what is left is not ported yet, or is ported only as the hooks the C++ modules call (`descriptor/stage.rs` 22, and the recording half of `query.rs` 55) |
| `larp-hle` | `modules/audio.rs` 2092, `modules/xasync.rs` 1485, `settings/menu.rs` 1312, `modules/apu.rs` 1086, `modules/dstorage/store.rs` 864, `modules/xmem.rs` 842, `modules/dstorage.rs` 834, `settings.rs` 797, `modules/gameinput.rs` 760, `modules/dsp.rs` 432, `modules/files.rs` 404, `modules/gameinput/stats.rs` 379, `modules/lifecycle.rs` 357, `modules/waits.rs` 334, `modules/xgamesave.rs` 204, `modules/placement.rs` 169, `settings/file.rs` 112, `modules/gameinput/script.rs` 84, `modules/media.rs` 74, `lib.rs` 59, `modules/gameinput/sdl.rs` 52, `modules/xstore.rs` 42, `modules/d3d12x.rs` 26, `modules/display.rs` 18, `runtime.rs` 10, `modules/kernel.rs` 4 |
| `larp-loader` | `crash.rs` 472, `detour.rs` 162, `callhook.rs` 130, `stacks.rs` 125, `relocate.rs` 103, `windows.rs` 88, `replay.rs` 70, `tls.rs` 58, `hooks.rs` 24, `lib.rs` 9, `after.rs` 7 |
| `larp-pe` | `image.rs` 177 |
| `larp-game` | `hooks.rs` 355, `settings.rs` 270, `lib.rs` 14 |
| `larp-core` | `config.rs` 182, `policy.rs` 56 |
| `apps/larp` | `hooks.rs` 777, `run.rs` 695, `main.rs` 277, `heap_events.rs` 173, `mips.rs` 83, `copyback.rs` 7 |

Brought to the release since (the C++ re-ported from the release's file and
checked against it again; design/PROGRESS.md has the numbers per row):
`larp-shader` `ir.rs`, `structure.rs`, `emit/by_hash.rs` with `by_hash/code.rs`,
`idle_lds_reads.rs` and `whole.rs`, `emit/bitcode.rs` (`existing_dx_op`); and, changed
in the Rust without a change in what they compute (run again, identical),
`gfx10/mod.rs`, `gfx10/fields.rs`, `emit/container.rs`, `emit/sites.rs`,
`resource.rs` (rows 18a to 18p). Of `emit/mod.rs` and `lib.rs` the ported items
are as in the release.
`larp-gpu` `object.rs`, `dxgi.rs`, `fence.rs`, `heaps.rs`, `resource.rs`, `queue.rs`,
`list.rs`, `descriptor.rs`, `descriptor/host.rs`, `pipeline.rs`, `pipeline/make.rs`,
`pipeline/created.rs`, `pipeline/blobs.rs`, `pipeline/host.rs`, with the release's new
`residency.rs`, `perf_flags.rs`, `pipeline/manifest.rs`, `pipeline/samplers.rs` and the
types of `pix/` (its module behind `PixHooks`); `frame.rs`, `shader_cache.rs` and the
heap half of `query.rs` needed no change (rows 17a to 17s; the unit tests of each, the
real-device ones through the host d3d12.dll included, were brought to the release's
behaviour, and `design/GPU-PORT-ORDER.md` is made from the release).
`larp-pipeline` `cache.rs` (row 14).
`larp-formats` `xma.rs`, `texture.rs`, `bcpack.rs` (rows 8, 9, 9b).
`larp-core` `config.rs`, `policy.rs` (row 4), with the release's `pad.rs` and `switch.rs`.
`larp-pe` `image.rs` (row 7).
`larp-loader` `crash.rs`, `stacks.rs`, `detour.rs`, `callhook.rs`, `replay.rs`, `relocate.rs`, `tls.rs`,
`windows.rs`, `hooks.rs`, `after.rs` (rows 10d to 10h, 10).
`larp-game` `hooks.rs`, `settings.rs`, `lib.rs` (row 13b), with the release's `prompts.rs`, `prompts/font.rs`
and `prompts/hook.rs` (row 13c).
`larp-hle`: every file of the table above (rows 16a to 16h, 19, 19a), `settings/menu.rs` excepted (not ported:
the menu draws with the layer's panel types), and the release's new `modules/gameinput/mouse.rs`, `taps.rs`,
`mapmouse.rs`, `mousehook.rs`, `inputnames.rs`, `modules/dstorage/destinations.rs`, `dsp/fft.rs`,
`dsp/convolution.rs` and `theme.rs`.
`apps/larp` `run.rs`, `main.rs`, `hooks.rs`, `heap_events.rs`, `mips.rs`, `copyback.rs` (rows 19 to 19d).
So of the table above only the `larp-shader` and `larp-gpu` rows still name files whose port is behind the
release, and those are the files not ported yet.

Removed in the release, and their C++ ports retired with them:
`larp-hle` `modules/gameinput/mnk.rs`, `modules/gameinput/menumouse.rs` and
`mouselook.rs` (the release has `modules/gameinput/mouse.rs`, `mapmouse.rs`,
`mousehook.rs`, `inputnames.rs` instead, all ported). Removed from larp-gpu:
`nvprofile.rs`, `streamline.rs`, `pix.rs` (now `pix/`).

Unchanged, so their checks stand: every file of `larp-tracy`; in
`larp-shader` `dxbc.rs`, `dxil.rs`, `native.rs`, `spill.rs`, `gfx10/sp3.rs`,
`emit/wave.rs`, `emit/counted.rs`, `emit/threading.rs`,
`emit/bitcode/pairs.rs`, `emit/sampler.rs`; in larp-gpu `primitive.rs`,
`sampler.rs`, `root.rs`, `device.rs`, `signature.rs`, `console.rs`.

The shader port and the released cache: the ported part of `larp_shader` is
the release's now. With the release's sources as the translator's identity,
`refdiff emit key` (tools/refdiff_rules.cpp) names the entries the released
build wrote: for 3 of the 10 containers in the title's executable the file is
there in a v1.2.5 cache (`cache/shaders/<hex[..2]>/<hex[2..]>`; key = BLAKE3 of
`shader.dxil`, 0, version 2, then the build, the wave mode, the diagnostics
mark, `rules_for` and the container). Two things stand between the C++ and a
shared cache still: `shader::sources()` lists the C++ library's sources, so a
C++ build names itself differently from every Rust build (by design, until
the translator is one), and the hybrid still translates with the Rust. The
translation itself (`emit/lower.rs`, `emit/shader.rs`, `emit/bitcode/opt.rs`,
the driver of `emit/mod.rs`) is ported: `refdiff translate-cache` holds what
the C++ makes of a container against the released build's entry, and for those 3
containers it is the cache's file byte for byte. The rest of that cache was
written from shaders inside the title's archives and is not checked yet.

## The AMD flavor (`-DLARP_RUST_SRC=amd`)

The regular AMD builds come from their own line of the Rust source. `cmake -DLARP_RUST_SRC=amd` builds Neo
for AMD cards: the bridge is compiled against that line, and the C++ is compiled with `LARP_FLAVOR_AMD`
(`include/larp/core/flavor.h`), which every library, tool and test gets through `larp_core`. What the AMD
line does differently outside the GPU layer is chosen by that definition, when the program is compiled; the
C++ never looks at the card to decide it. The NVIDIA flavor (`release`, the default) compiles none of it.

| | `amd` |
|---|---|
| Source | the commit of `v1.2.4-amd`, 15c6efcd (the newest AMD release: `v1.2.4` plus the AMD branch, 88 commits), checked out at `LARP_RUST_AMD_DIR` (default `<build root>/amd-src`; never edited). The older date-named `amd-4.x` tags are another line of 5 and 6 December whose fixes (`heap_first_lane` among them) are in this one; `release/amd-v1.2.4` has two commits after the tag that no release was built from |
| Manifest | `<build root>/ffi-manifest-amd/Cargo.toml`, made as the release's, with the AMD line's `Cargo.lock` (the same as the release's: no crate to fetch) |
| Target folders | `<build root>/ffi-target-amd`, `ffi-target-amd-mdd` |
| Crate features | `release-src` and `amd-src` |
| Without the checkout | the configure step stops; an AMD program is never built over another source |

### What differs between the release and the AMD line in the bridge

The AMD line is older than the release (06c7b857) in everything but the AMD changes, yet of all the layer
functions the wrappers call, one does not exist in it; the rest compile unchanged under `release-src`
(`set_present_size`, `hdr::display_info`, `ffx::Library`, `mips::Loaded::row_prefix_len` and the others
were in `v1.2.4` already). Their bodies are the AMD line's.

| Item | Release | AMD line | Adaptation |
|---|---|---|---|
| Messages of the layer's own window | `on_presenter_message(handler)`: the window's procedure refuses the keyboard's menu mode, takes Alt+Enter, asks the handler, then does the default | no handler: the procedure takes Alt+Enter and does the default | `amd::window_class` (ffi/larp-gpu-ffi/src/amd.rs): the layer registers its window class `larp` just before it creates the window and goes on when the class exists, so `larp_rs_on_window_input` registers that class first, the same but with the release's procedure written out over the public `larp_gpu::alt_enter`. The layer's window is then created with it: the C++ window input (mouse and keyboard, the edition's window title at the first message) works as over the release. Nothing of the layer is edited or patched |
| Anti-Lag 2 | none | `antilag::{set, status, tick_start}` | exports `larp_rs_antilag_set`, `larp_rs_antilag_status`, `larp_rs_antilag_tick_start` (amd.rs, declared in `include/larp/ffi/gpu_rust_amd.h`, which only the AMD flavor may include) |
| The frame clock under a cap above 60 | none | `frame::setting_rate` | export `larp_rs_frame_setting_rate` |

The AMD changes inside the layer need no wrapper and are in the program as they are in `v1.2.4-amd`: the
shader translation (`heap_first_lane`, coherent views, the quads fix, loop exits, joined edges, deferred
discards), the pipeline workers' compiler guard and `warm-bad.txt`, the FSR frame generation version pin,
even pacing. The layer picks the defaults that depend on the card from the adapter it made its device on,
as the regular AMD build does.

### What the C++ does differently in the AMD flavor

| Part | NVIDIA flavor (the release) | AMD flavor (the AMD line) | Where |
|---|---|---|---|
| `LARP_CORES` | `fast`, `title`, `free`; `fast` binds the title to one die of a symmetric processor of several | also `ccd`; `fast` takes such a processor's cores as all alike and binds nothing, `ccd` binds to the first die that holds the console's processors | `hle/modules/placement.h` (`parse_mode`, `one_domain`, `largest_cache_mask`) |
| Settings table | 103 options | 104: `antilag2` (`LARP_ANTILAG2`, off or on, also 0 and 1) after `reflex`; `frame_rate` also takes 120 and 240 | `src/game/settings.cpp`, `src/hle/settings_win.cpp` |
| The layer's side of the settings | | `antilag::set`, and `frame::setting_rate` with the cap the title's settings block takes | `hle::settings::Layer` (`antilag_set`, `frame_setting_rate`), `apps/larp/imports.cpp` |
| The tick hook | Reflex's markers | the Anti-Lag 2 update first, then Reflex's markers | `apps/larp/hooks.cpp` (`ingame_ticking`), `apps/larp/layer.h` |
| A mip branch that is not transcribed | stops at once | waits 5 s first, so a lost device is logged by the thread that saw it | `apps/larp/mips.cpp` (`unreached`) |
| The C++ shader translator (not on the title's path yet; `refdiff_translate`) | the release's | `LARP_JOIN_EDGES`: empty edge blocks left out (larp ca64b8f7), on under Windows, off under Wine; `LARP_HEAP_FIRST_LANE`: a pixel shader's uniform heap index read from the first lane, on an AMD host under Windows (e63f5f13); the optimiser keeps the indices of uniform and non-uniform heap handles apart (17593790, c17045ac) | `emit::join_edges`, `bitcode::Module::skip_empty_edges`, `emit::heap_first_lane`, `shader::Shader::heap_handle_with_first_lane`, `opt.cpp` `heap_index_kinds` |
| Start options of the settings file | | `heap_first_lane`, `coherent_views`, `no_live_quads`, `cores`, `fsr_fg_version`: each sets the variable the layer reads unless the environment has it; `default` sets nothing. Not written into a new file; the settings reader passes over them | `apps/larp/flavor_amd.h` (`larp run` calls `amd::start_options`), `hle::settings::flavor_key` |

The two refdiff tests over the settings table (`refdiff_game_dump`, `refdiff_settings_file`) compare with
`tests/unit/game_dump_golden.amd.txt` and `hle_settings_golden.amd.txt` in the AMD flavor
(`cmake/RefdiffGolden.cmake`, `LARP_GOLDEN_FLAVOR`). Both files are the C++ AMD flavor's own output, not the Rust's (refdiff-rs, the Rust side of these tests, is built over the pinned table and was not rebuilt over the AMD one). `game_dump_golden.amd.txt` was compared line by line with the release's file: it differs in the `frame_rate` line (two more choices) and the two lines of `antilag2`, whose texts are those of the AMD line's `settings.rs`, and in nothing else. `hle_settings_golden.amd.txt` has one more `setting` line (`antilag2`) and the default file's text with its block; its 396 `case` lines differ too, because the corpus picks options by their number in the table, so they pin the AMD flavor's reading against later changes and prove nothing against the Rust.

Not in the AMD flavor: the settings menu's `antilag2` row and its status line (Neo has no menu), and the
C++ ports of `larp-gpu` and `larp-shader` files that the AMD line changes (`pipeline/make.rs`,
`pipeline/created.rs`, `frame.rs`, `shader_cache.rs`, `emit/*`) but the translator's row in the table
above: those ports follow the release and are not on the title's path, the AMD line's Rust is. So the C++
translation is not yet the AMD line's: its `LARP_LOOP_EXIT`, `LARP_COHERENT_VIEWS`, `LARP_BVH_FENCES`,
`LARP_DEFER_DISCARDS`, `LARP_NO_LIVE_QUADS` and the switches' part in the shader cache's key
(`kSwitches`) are still to come.

## What the release's program does that this one does not

The C++ start (`apps/larp/run.cpp`, `main.cpp`) follows run.rs and main.rs at 06c7b857 line for line; each
place where it stops short is a comment there. Together:

| The release | Here |
|---|---|
| The movie skipper (`larp-hle` `modules/bink.rs`, `LARP_SKIP_BINK`, `LARP_SKIP_INTRO`) | not ported: the title's movie imports are bound as they are |
| The driver's shader heap (`apps/larp` `nvprofile.rs`, `advisor.rs`; `larp nv-profile`) | not ported: neither read nor set; the command says so |
| `larp zip-logs`, mods and the mod alias (`mods.rs`, `host_name.rs`), the trainer's menu | not ported |
| The settings menu over the game (`settings/menu.rs`, F10) | not ported. Its file is read: `start::menu_choices` sets each start variable the environment leaves from the menu's choice (`controls` to `LARP_CONTROLS`, `prompts` to `LARP_PROMPTS`, the pad, panel and display rows) and the budgets the command line leaves, before the title starts |
| Languages (`larp_core::i18n`, `--lang`) | `--lang` is taken; the texts are English |
| The virtual HUD (`hud_virtual.rs`) and the staged legacy size of a native ultrawide output | not ported: the native output is hooked and told to the layer, the legacy UI plane stays 3840x2160 |
| The spatial audio initializer's detour (`larp-hle` `spatial_fallback.rs`) | not ported: the install says so |
| Seat and weapon reads (`larp-hle` `vehicle.rs`): keyboard driving, the vehicle camera's auto-center | `hle/vehicle.h` answers "on foot"; the `controls.ini` keys that need it are read and named as without effect |
| PlayStation pads (`modules/gameinput/playstation.rs`, `haptics.rs`), their button symbols (`prompts/playstation.rs`) | not ported: pads are XInput's and SDL's; where `LARP_PROMPTS` picks the PlayStation style the title's own pictures stay and the run says so |
| Keyboard key caps for the button prompts (`LARP_PROMPTS`, `prompts.rs`) | ported and placed by `larp run` (`apps/larp/prompts.cpp`): `auto` picks key caps when mouse and keyboard is asked for or no pad is connected |

Two things kept as the release has them, although they look like mistakes:

- **The LOD scale's hold asks for nothing.** `settings::applying` hands the hold the value of the option whose
  key is `"lod_scale"` (settings.rs, `if o.def.key == "lod_scale"`). The option was renamed
  `object_detail_distance` in the same release (the file reader still takes the old name and writes the new
  one), so no option carries that key and `lod_want` is never called: `lod_scale_once` runs every frame and
  returns at once, and the title's LOD start-up value stands. The option itself still reaches the title
  through its settings block. The C++ (`src/hle/settings_win.cpp`) compares with `"lod_scale"` too, so both
  builds behave the same; when the release corrects the key, this is one word here.
- **`DARNER_CONTROLS`** is read wherever `LARP_CONTROLS` is unset, an older name the release still takes
  (`gameinput/mouse.rs` `controls_mode`). The C++ reads the pair in the mouse engine and, through
  `mouse::controls_mode()`, in the prompt style's choice.

What ends a run lets the pads go, as the release: `run`'s return (`PadReleaseGuard`), the lifecycle's end,
`exit`, `abort`, `terminate` and `TerminateProcess` of the process (`hle/modules/kernel`), and a host GPU
failure (`d3d12x` `host_gpu_failed`, before the crash line is written).

## Moving a module from Rust to C++

1. **Port** it in `src/gpu` (or `src/shader`), following
   `design/GPU-PORT-ORDER.md`.
2. **Refdiff** it against the Rust (`tools/refdiff.cpp`, a CTest pin) or,
   for host-bound code, unit-test it against the real host API.
3. **Flip its slots.** After `ffi::rust_gpu::install()`, take the table,
   replace the entries the port answers, and set it again:

   ```cpp
   ffi::rust_gpu::install();
   auto entry = hle::d3d12x::gpu_entry();
   entry.serialize_root_signature = &cxx_serialize;   // gpu/root.h
   hle::d3d12x::set_gpu_entry(entry);
   ```

   Same for `hle::gpu_hooks()` / `hle::set_gpu_hooks`. Keep the list of
   flipped slots in `src/ffi/rust_gpu_app.cpp`, so the state of the hybrid is
   one file.
4. **Run the title** on the hybrid and compare with the run before the flip.
5. When nothing calls a `larp_rs_*` function any more, delete it from the
   crate and the header.

What can flip today without touching the Rust: the runtime-facing entries
(`GpuEntry`, `GpuHooks`) whose state the port owns whole. What cannot flip
slot by slot: **methods of objects the Rust creates.** The title calls those
through the Rust objects' own tables, and a C++ method would need the Rust
object's private state. Objects move as whole families instead:

- A family whose objects are self-contained (root signature blobs, fences
  without host waits, query heaps, command signatures) can move when the
  Rust device hands out the C++ object for that creation slot. That needs one
  new seam: a `larp_rs_device_slot_set(slot, function)` export that patches
  the Rust device's table. The table is a private `static` in `device.rs`,
  so this is the first place the "do not edit `ref/src`" rule has to give
  (a small patch kept in `ffi/`, applied to a copy), or the device itself
  moves first.
- The other direction is the cheaper one for the big families: **the C++
  device in front, Rust behind.** `gpu/device.h` already has the 160-slot
  table with ported slots filled; its unported slots can forward to the Rust
  device's slots (`larp_rs_device_create` gives the Rust device, whose table
  is readable). That only holds while both sides agree on the objects passed
  between families (a C++ fence given to a Rust queue will not work), so
  flip a family together with everything that takes its objects.
- The host device is the Rust's (`larp_rs_host_device` gives the
  `ID3D12Device`); a C++ family that needs host objects takes it from there
  until `host.rs` itself has moved, which is last.

## Not covered yet

Rust items the Rust front end calls that have no `larp_rs_*` export, because
their arguments are Rust structures that need a C layout first. All are the
app's title hooks (`apps/larp/src/hooks.rs`, `mips.rs`, `pieces.rs`,
`heap_events.rs`, `copyback.rs`), none is needed to reach the device:

- `pager::install` (`Title`), `streamed::{placed, filled, released}`
  (`Windows`, `Release`), `wcheap::{created, created_borrowed,
  buffer_releasing, locked, unlocking, watch_rings, watched_ring_locked}`
  (`Resource`, `Lock`, `RingWatch`).
- `texevents::{video_written, video_skipped}`, `texevents::mips::hooked`
  (`Globals`), `mips::{hand_out, hand_out_loaded, read_into, set_levels,
  ...}` (`Range`, `Loaded`, `Content`).
- `dlssfg::{prepare, set_camera_source}` (`Camera`), `heapfeed::{written,
  cards_own, regions}`, `copyback::buffers::*`, `copyback::check::*`,
  `cardzones::title_records`, `tableslots` (diagnostics), `regions::pool_pages`.
- `shader_replace::{apply, without_translation, untranslated, counts}` and
  the offline translator (`larp translate`): they take `larp-shader` types.
- The settings menu's new look (`larp-hle` `settings/look.rs`, painted through
  `overlay::show_painted`), its export and import (`settings/share.rs`) and
  the Controls tab's writes to `controls.ini` (`mouse.rs` `set_*`,
  `rebind_control`, `set_profile`). The classic panel is ported
  (`hle/settings_menu.h`, `src/hle/settings_menu.inc`): F10 opens it, a change
  is written to `settings.ini` and given to the layer or queued for the
  title's settings manager. It draws through `larp_rs_overlay_show` /
  `larp_rs_overlay_hide` (`ffi/larp-gpu-ffi/src/overlay.rs`: `overlay::show`
  with the rows and spans as C structures) and reads `larp_rs_status` and
  `larp_rs_dlss_live`; `apps/larp/menu_host.cpp` is the adapter. Its texts are
  English (`src/hle/settings_texts.inc`, made by `tools/menu-texts.py` from the
  release's `locales/en.json`).
- The timed wrappers `mapping_call` / `mapping_call_of` (diagnostics
  timings around xmem's map calls): the C++ xmem calls the host directly.

Add each when the C++ hook that needs it is written: a `#[repr(C)]` mirror
in the crate, the declaration in `gpu_rust.h`.

Added since for apps/larp hooks.cpp, pieces.cpp and copyback.cpp (declared in
`include/larp/ffi/gpu_rust_hooks.h`): `pager::install`, `streamed::*`, `wcheap`'s
`Resource` and `Lock` functions, `texevents::video_*`,
`dlssfg::set_camera_source`, `copyback::buffers::*`. Still open from the list
above: `wcheap::watch_rings` / `watched_ring_locked` and `copyback::check::*`
(diagnostics), `cardzones::title_records` (profiler builds).


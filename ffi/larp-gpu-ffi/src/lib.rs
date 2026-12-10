//! The Rust GPU layer (`larp-gpu`, unchanged) behind a C ABI, linked into the
//! C++ `larp.exe` as a static library (design/HYBRID.md).
//!
//! Every function here is `larp_rs_*`, declared in
//! `include/larp/ffi/gpu_rust.h`; the two files are kept in step by hand.
//! A function is a thin call into `larp-gpu` with plain C types: where the
//! Rust takes a closure, an `Option`, a `String` or a guard, the wrapper
//! takes a callback, a flag, a caller's buffer, or keeps the guard here.
//!
//! Callbacks from C++ are `extern "C"` function pointers; the layer keeps
//! Rust `fn` pointers, so each kind of callback has a slot here and one
//! Rust function that calls what the slot holds.
#![allow(clippy::missing_safety_doc)]

mod heap;
mod log;
mod overlay;
mod opus;
mod upscale;
mod heap_events;
mod title_mips;
mod mods;
#[cfg(feature = "amd-src")]
mod amd;

use std::cell::RefCell;
use std::ffi::c_void;
use std::sync::{Mutex, OnceLock};

use larp_gpu::object::{HRESULT, Iid, Object};

type Callback = extern "C" fn();

/// `text` into `buf` (`cap` bytes, no terminator): returns the text's whole
/// length, of which the first `min(len, cap)` bytes were written.
unsafe fn give_text(text: &str, buf: *mut u8, cap: usize) -> usize {
    let n = text.len().min(cap);
    if !buf.is_null() && n != 0 {
        // SAFETY: the caller gave `cap` writable bytes at `buf`.
        unsafe { std::ptr::copy_nonoverlapping(text.as_ptr(), buf, n) };
    }
    text.len()
}

unsafe fn text_of<'a>(text: *const u8, len: usize) -> std::borrow::Cow<'a, str> {
    if text.is_null() {
        return "".into();
    }
    // SAFETY: the caller gave `len` readable bytes at `text`.
    String::from_utf8_lossy(unsafe { std::slice::from_raw_parts(text, len) })
}

unsafe fn path_of(wide: *const u16, len: usize) -> std::path::PathBuf {
    use std::os::windows::ffi::OsStringExt;
    // SAFETY: the caller gave `len` UTF-16 units at `wide`.
    std::ffi::OsString::from_wide(unsafe { std::slice::from_raw_parts(wide, len) }).into()
}

// ---------------------------------------------------------------- set-up

/// Which console the title sees (`console::set`); before the title starts.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_console_set(series_s: bool) {
    use larp_gpu::console::{self, Console};
    console::set(if series_s { Console::SeriesS } else { Console::SeriesX });
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_console_series_s() -> bool {
    larp_gpu::console::current() == larp_gpu::console::Console::SeriesS
}

static ON_FAILURE: OnceLock<extern "C" fn(*const u8, usize)> = OnceLock::new();

fn failed(what: &str) -> ! {
    if let Some(f) = ON_FAILURE.get() {
        f(what.as_ptr(), what.len());
    }
    // The C++ side ends the process; if it came back, end it here.
    std::process::abort()
}

/// What a host GPU failure calls (`on_failure`); `report` must not return
/// (the process is ended here if it does). First call wins.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_on_failure(report: extern "C" fn(what: *const u8, len: usize)) {
    let _ = ON_FAILURE.set(report);
    larp_gpu::on_failure(failed);
}

/// The title's general allocator for resource memory
/// (`resource::use_allocator`: `XMemAlloc`, `XMemFree`). First call wins.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_use_allocator(
    alloc: extern "system" fn(usize, u64) -> *mut c_void,
    free: extern "system" fn(*mut c_void, u64),
) {
    larp_gpu::resource::use_allocator(alloc, free);
}

/// `shader_cache::use_shader_cache`: the host's translations of the title's
/// shaders are kept in `dir` (UTF-16, a folder of the cache) across runs.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_use_shader_cache(dir: *const u16, len: usize) {
    larp_gpu::shader_cache::use_shader_cache(unsafe { path_of(dir, len) });
}

/// `pipeline::use_pipeline_cache`: compiled pipelines are kept in `dir`
/// (`larp-hle` d3d12x names `pipelines` beside the shader cache's folder).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_use_pipeline_cache(dir: *const u16, len: usize) {
    larp_gpu::pipeline::use_pipeline_cache(unsafe { path_of(dir, len) });
}

/// `shader_replace::open`: true, or false with the error's text in `err`
/// (its whole length in `err_len`).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_shader_replace_open(err: *mut u8, cap: usize, err_len: *mut usize) -> bool {
    match larp_gpu::shader_replace::open() {
        Ok(()) => true,
        Err(e) => {
            let n = unsafe { give_text(&e, err, cap) };
            if !err_len.is_null() {
                unsafe { *err_len = n };
            }
            false
        }
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_feed_watchdog_at(at: usize) {
    larp_gpu::pipeline::feed_watchdog_at(at);
}

static STACKS: OnceLock<Callback> = OnceLock::new();
fn stacks() {
    if let Some(f) = STACKS.get() {
        f();
    }
}
/// `pipeline::stacks_at_stall`: what dumps every thread's stack at a stall.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_stacks_at_stall(dump: Callback) {
    if STACKS.set(dump).is_ok() {
        larp_gpu::pipeline::stacks_at_stall(stacks);
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_wait_until_all_made() {
    larp_gpu::pipeline::wait_until_all_made();
}

// What only the release's layer is told (nothing with the pinned source,
// whose layer has no such item).

/// `set_present_size`: the size of the picture shown, where the run names
/// one (the settings' output size); before the device is made. Without it
/// the release sizes its swap chain to the largest plane the title presents.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_set_present_size(width: u32, height: u32) {
    #[cfg(feature = "release-src")]
    larp_gpu::set_present_size(width, height);
    #[cfg(not(feature = "release-src"))]
    let _ = (width, height);
}

/// `larp_core::NATIVE_OUTPUT`: the native ultrawide output the start chose and hooked the title for
/// (run.rs, after `ultrawide_output`); set once, before the device is made. The layer's DXGI output,
/// its planes and its HUD layout read it.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_set_native_output(width: u32, height: u32) {
    #[cfg(feature = "native-output")]
    let _ = larp_core::NATIVE_OUTPUT.set((width, height));
    #[cfg(not(feature = "native-output"))]
    let _ = (width, height);
}

/// `set_default_present_cap`: the largest picture shown where the run names
/// no size (the Rust start gives 1920x1080 for the smaller console).
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_set_default_present_cap(width: u32, height: u32) {
    #[cfg(feature = "release-src")]
    larp_gpu::set_default_present_cap(width, height);
    #[cfg(not(feature = "release-src"))]
    let _ = (width, height);
}

/// `hdr::display_info`: the host display's HDR luminance (min, max, max full
/// frame, in nits) into `out` when `LARP_HDR=1` and the display is in HDR
/// mode; false otherwise, and always with the pinned source (no HDR output).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_hdr_display_info(out: *mut f32) -> bool {
    #[cfg(feature = "release-src")]
    if let Some(info) = larp_gpu::hdr::display_info() {
        if !out.is_null() {
            unsafe { out.cast::<[f32; 3]>().write(info) };
        }
        return true;
    }
    #[cfg(not(feature = "release-src"))]
    let _ = out;
    false
}

/// `pipeline::configure_graphics_pipeline_residency`: the settings'
/// `keep_graphics_pipelines` (or `LARP_KEEP_GRAPHICS_PIPELINES`), before any
/// host pipeline is made. First call wins.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_configure_graphics_pipeline_residency(keep: bool) {
    #[cfg(feature = "release-src")]
    larp_gpu::pipeline::configure_graphics_pipeline_residency(keep);
    #[cfg(not(feature = "release-src"))]
    let _ = keep;
}

/// `pipeline::render_phases_hooked`: the detour that calls
/// `larp_rs_wait_until_all_made` is placed.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_render_phases_hooked() {
    #[cfg(feature = "release-src")]
    larp_gpu::pipeline::render_phases_hooked();
}

// ------------------------------------------------- d3d12_xs.dll's exports

/// What `d3d12_xs.dll` exports, as addresses the title calls directly
/// (Win64 calling convention); `iid_device` is data the title reads.
#[repr(C)]
pub struct D3d12xExports {
    configure_virtual_memory: usize,
    create_device: usize,
    serialize_root_signature: usize,
    serialize_versioned_root_signature: usize,
    create_root_signature_deserializer: usize,
    iid_device: usize,
}

/// `create_device` here is `device::create` itself: the C++ module names
/// the allocator and the failure report first, as `larp-hle` d3d12x does.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_d3d12x_exports(out: *mut D3d12xExports) {
    use larp_gpu::{device, root};
    let exports = D3d12xExports {
        configure_virtual_memory: device::configure_virtual_memory as *const () as usize,
        create_device: device::create as *const () as usize,
        serialize_root_signature: root::serialize as *const () as usize,
        serialize_versioned_root_signature: root::serialize_versioned as *const () as usize,
        create_root_signature_deserializer: root::create_deserializer as *const () as usize,
        iid_device: (&raw const device::IID) as usize,
    };
    unsafe { out.write(exports) };
}

/// `device::create` (`D3D12XboxCreateDevice` without the set-up).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_device_create(
    adapter: *const c_void,
    parameters: *const u32,
    iid: *const c_void,
    out: *mut *const c_void,
) -> HRESULT {
    larp_gpu::device::create(adapter, parameters, iid.cast::<Iid>(), out.cast::<*const Object>())
}

/// The host's `ID3D12Device` (not add-ref'd), made now if it was not yet;
/// null without one. The layer makes it on first use otherwise.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_host_device() -> *mut c_void {
    larp_gpu::ffx::backend().map_or(std::ptr::null_mut(), |b| b.device)
}

// ------------------------------------------------- gpu_hooks.h's slots

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_kernel_write_begins(at: usize, len: usize) {
    larp_gpu::kernel_write_begins(at, len);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_kernel_wrote(at: usize, len: usize) {
    larp_gpu::kernel_wrote(at, len);
}

thread_local! {
    /// The guards of this thread's reads of title memory in place and of
    /// its changes of mapping, innermost last (the layer does not name
    /// their types).
    static READING: RefCell<Vec<Box<dyn std::any::Any>>> = const { RefCell::new(Vec::new()) };
    static REMAPPING: RefCell<Vec<Box<dyn std::any::Any>>> = const { RefCell::new(Vec::new()) };
}

/// `title_memory_reading`: held until this thread's next
/// `larp_rs_title_memory_read_done`.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_title_memory_reading(at: usize, len: usize) {
    let held = larp_gpu::title_memory_reading(at, len);
    READING.with_borrow_mut(|r| r.push(Box::new(held)));
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_title_memory_read_done() {
    let held = READING.with_borrow_mut(|r| r.pop());
    drop(held);
}

/// `framewaits::title_sleep`; `sleep(ms)` is called once.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_title_sleep(at: usize, ms: u32, sleep: extern "C" fn(u32)) {
    larp_gpu::framewaits::title_sleep(at, ms, || sleep(ms));
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_alt_enter(hwnd: *mut c_void, message: u32, wparam: usize, lparam: isize) -> bool {
    larp_gpu::alt_enter(hwnd, message, wparam, lparam)
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_save_pipeline_cache() {
    larp_gpu::pipeline::save_pipeline_cache();
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_capture_key() {
    larp_gpu::capture::key();
}

/// `passrec::key` (a diagnostics build's; nothing otherwise).
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_passrec_key() {
    #[cfg(feature = "diagnostics")]
    larp_gpu::passrec::key();
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_passrec_on() -> bool {
    #[cfg(feature = "diagnostics")]
    return larp_gpu::passrec::on();
    #[cfg(not(feature = "diagnostics"))]
    false
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_overlay_perf_toggle() {
    larp_gpu::overlay::perf::toggle();
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_holding_input() -> bool {
    larp_gpu::pipeline::holding_input()
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_frame_current() -> u64 {
    larp_gpu::frame::current()
}

/// `mips::Destination`: `kind` 0 title memory, 1 a transient buffer (the
/// token owns the layer's hold on it), 2 refused.
#[repr(C)]
pub struct MipDestination {
    kind: u8,
    token: u64,
}

/// `mips::destination`. A token goes back once, to `larp_rs_mips_landed`
/// or `larp_rs_mips_dropped`.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_mips_destination(at: usize, len: usize) -> MipDestination {
    use larp_gpu::mips::Destination;
    match larp_gpu::mips::destination(at, len) {
        Destination::Title => MipDestination { kind: 0, token: 0 },
        Destination::Refused => MipDestination { kind: 2, token: 0 },
        held @ Destination::Buffer(_) => MipDestination { kind: 1, token: Box::into_raw(Box::new(held)) as u64 },
    }
}

unsafe fn destination_of(into: MipDestination) -> larp_gpu::mips::Destination {
    use larp_gpu::mips::Destination;
    match (into.kind, into.token) {
        (0, _) => Destination::Title,
        // SAFETY: a token `larp_rs_mips_destination` made, given back once.
        (1, token) if token != 0 => *unsafe { Box::from_raw(token as *mut Destination) },
        _ => Destination::Refused,
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_mips_landed(into: MipDestination, ok: bool) {
    larp_gpu::mips::landed(unsafe { destination_of(into) }, ok);
}

/// A request dropped unrun: the hold is given up, as the Rust's drop.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_mips_dropped(into: MipDestination) {
    drop(unsafe { destination_of(into) });
}

static FRAME_THREAD: OnceLock<Callback> = OnceLock::new();
fn frame_thread() {
    if let Some(f) = FRAME_THREAD.get() {
        f();
    }
}
/// `on_frame_thread`. First call wins.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_on_frame_thread(start: Callback) {
    if FRAME_THREAD.set(start).is_ok() {
        larp_gpu::on_frame_thread(frame_thread);
    }
}

static REPORTS: Mutex<Vec<Callback>> = Mutex::new(Vec::new());
fn reports() {
    let all = REPORTS.lock().unwrap_or_else(|e| e.into_inner()).clone();
    for f in all {
        f();
    }
}
/// `on_report`: added to those called with the diagnostics report, in order.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_on_report(report: Callback) {
    let first = {
        let mut all = REPORTS.lock().unwrap_or_else(|e| e.into_inner());
        all.push(report);
        all.len() == 1
    };
    if first {
        larp_gpu::on_report(reports);
    }
}

static EVERY_REPORT: OnceLock<Callback> = OnceLock::new();
fn every_report() {
    if let Some(f) = EVERY_REPORT.get() {
        f();
    }
}
/// `on_every_report`. First call wins.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_on_every_report(report: Callback) {
    if EVERY_REPORT.set(report).is_ok() {
        larp_gpu::on_every_report(every_report);
    }
}

static PRESENT: OnceLock<Callback> = OnceLock::new();
fn present() {
    if let Some(f) = PRESENT.get() {
        f();
    }
}
/// `queue::on_present`. First call wins.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_on_present(hook: Callback) {
    if PRESENT.set(hook).is_ok() {
        larp_gpu::queue::on_present(present);
    }
}

/// A window message for the input side: returns whether it handled it, with
/// the procedure's result in `result`.
type WindowInput =
    extern "C" fn(hwnd: *mut c_void, message: u32, wparam: usize, lparam: isize, result: *mut isize) -> bool;
static WINDOW_INPUT: OnceLock<WindowInput> = OnceLock::new();
fn window_input(hwnd: *mut c_void, message: u32, wparam: usize, lparam: isize) -> Option<isize> {
    let f = WINDOW_INPUT.get()?;
    let mut result = 0isize;
    f(hwnd, message, wparam, lparam, &mut result).then_some(result)
}
/// The release's handler of the layer's window (`WindowMessageHandler`):
/// only whether the message was taken; the procedure then answers 0.
#[cfg(feature = "release-src")]
fn presenter_message(hwnd: *mut c_void, message: u32, wparam: usize, lparam: isize) -> bool {
    window_input(hwnd, message, wparam, lparam).is_some()
}
/// `on_window_input` (pinned source) / `on_presenter_message` (release):
/// the layer's own window asks `f` first. First call wins. The AMD line has
/// neither: its window is given the release's procedure (amd.rs).
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_on_window_input(f: WindowInput) {
    if WINDOW_INPUT.set(f).is_ok() {
        #[cfg(not(feature = "release-src"))]
        larp_gpu::on_window_input(window_input);
        #[cfg(all(feature = "release-src", not(feature = "amd-src")))]
        let _ = larp_gpu::on_presenter_message(Some(presenter_message));
        #[cfg(feature = "amd-src")]
        amd::window_class(presenter_message);
    }
}

// ----------------------------------------------- title memory (xmem)

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_regions_reserved(
    base: usize,
    len: usize,
    kind: u32,
    flags: u64,
    protect: u32,
    title_placed: bool,
) {
    larp_gpu::regions::reserved(base, len, kind, flags, protect, title_placed);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_wcdemand_on_demand(kind: u32, flags: u64, protect: u32) -> bool {
    larp_gpu::wcdemand::on_demand(kind, flags, protect)
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_wcdemand_reserved(base: usize, len: usize, protect: u32) {
    larp_gpu::wcdemand::reserved(base, len, protect);
}

/// `title_memory_remapping`: held until this thread's next
/// `larp_rs_title_memory_remapping_done`.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_title_memory_remapping(at: usize, len: usize) {
    let held = larp_gpu::title_memory_remapping(at, len);
    REMAPPING.with_borrow_mut(|r| r.push(Box::new(held)));
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_title_memory_remapping_done() {
    let held = REMAPPING.with_borrow_mut(|r| r.pop());
    drop(held);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_title_memory_remapped(at: usize, len: usize) {
    larp_gpu::title_memory_remapped(at, len);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_title_memory_view_again(at: usize, len: usize) {
    larp_gpu::title_memory_view_again(at, len);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_title_memory_view(at: usize, len: usize, section: usize, offset: u64) {
    larp_gpu::title_memory_view(at, len, section, offset);
}

/// Diagnostics counters of the runtime's mapping calls.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_title_memory_view_call(map: bool, pages: usize, alive: usize) {
    larp_gpu::title_memory_view_call(map, pages, alive);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_title_memory_view_cut(again: usize) {
    larp_gpu::title_memory_view_cut(again);
}

/// `why`: 0 Section, 1 Place, 2 Placeholders, 3 Joined.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_title_memory_view_short(why: u32, n: usize) {
    use larp_gpu::ViewShort;
    let why = match why {
        0 => ViewShort::Section,
        1 => ViewShort::Place,
        2 => ViewShort::Placeholders,
        _ => ViewShort::Joined,
    };
    larp_gpu::title_memory_view_short(why, n);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_mapping_note(what: usize, n: u64) {
    larp_gpu::mapping_note(what, n);
}

/// `mapping_change`: from the scatter call (`scatter`), or from the title
/// returning to `at` with its image at `image`.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_mapping_change(scatter: bool, at: usize, image: usize, map: bool, pages: u64) {
    use larp_gpu::MappingOrigin;
    let origin = if scatter { MappingOrigin::Scatter } else { MappingOrigin::Title { at, image } };
    larp_gpu::mapping_change(origin, map, pages);
}

type MappedPagesPush = extern "C" fn(ctx: *mut c_void, at: usize, section: usize, place: usize);
type MappedPages = extern "C" fn(from: usize, to: usize, ctx: *mut c_void, push: MappedPagesPush) -> bool;
static MAPPED_PAGES: OnceLock<MappedPages> = OnceLock::new();
extern "C" fn mapped_page(ctx: *mut c_void, at: usize, section: usize, place: usize) {
    // SAFETY: `ctx` is the list `mapped_pages` passed for this call.
    unsafe { (*ctx.cast::<Vec<(usize, [usize; 2])>>()).push((at, [section, place])) };
}
fn mapped_pages(from: usize, to: usize, out: &mut Vec<(usize, [usize; 2])>) -> bool {
    let Some(f) = MAPPED_PAGES.get() else { return false };
    let ok = f(from, to, std::ptr::from_mut(out).cast(), mapped_page);
    if !ok {
        out.clear();
    }
    ok
}
/// `regions::mapped_pages_from`: how the layer asks which pages `[from, to)`
/// shows now; `pages` calls `push` for each. First call wins.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_regions_mapped_pages_from(pages: MappedPages) {
    if MAPPED_PAGES.set(pages).is_ok() {
        larp_gpu::regions::mapped_pages_from(mapped_pages);
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_title_wc_heap(allocator: usize) {
    larp_gpu::title_wc_heap(allocator);
}

// ----------------------------------------------------- settings

/// `dlss::ask_upscaler(Some(which))`, or `None` without `has`.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_dlss_ask_upscaler(has: bool, which: u32) {
    larp_gpu::dlss::ask_upscaler(has.then_some(which));
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_dlss_ask_scale(scale: f64) {
    larp_gpu::dlss::ask_scale(scale);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_dlss_live() -> bool {
    larp_gpu::dlss::live()
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_dlssfg_ask(count: u32) -> u32 {
    larp_gpu::dlssfg::ask(count)
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_dlssfg_ask_generator(has: bool, which: u32) {
    larp_gpu::dlssfg::ask_generator(has.then_some(which));
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_sharpen_ask(strength: f64) {
    larp_gpu::sharpen::ask(strength);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_cardmem_ask_texture_drop(levels: u32) {
    larp_gpu::cardmem::ask_texture_drop(levels);
}

/// `planes::ask_exposure`: the finished picture's brightness offset in EV.
/// The release's layer has it; with the pinned source this does nothing (and
/// the program leaves it out of the settings' table).
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_exposure_ask(ev: f64) {
    #[cfg(feature = "release-src")]
    larp_gpu::planes::ask_exposure(ev);
    #[cfg(not(feature = "release-src"))]
    let _ = ev;
}

/// `frame::set_cap` (upstream/0137, #3556): the frame-rate cap the title's
/// settings block takes (`frame_rate`), which the frame clock paces by, as the
/// title goes on asking for the interval it had after a live change. The AMD
/// line has its own (`frame::setting_rate`, src/amd.rs); with the pinned source
/// this does nothing.
#[cfg(not(feature = "amd-src"))]
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_frame_setting_rate(rate: u32) {
    #[cfg(feature = "release-src")]
    larp_gpu::frame::set_cap(rate);
    #[cfg(not(feature = "release-src"))]
    let _ = rate;
}

/// `reflex::set`: 0 off, 1 on, 2 boost.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_reflex_set(mode: u8) {
    use larp_gpu::reflex::Mode;
    larp_gpu::reflex::set(match mode {
        0 => Mode::Off,
        1 => Mode::On,
        _ => Mode::Boost,
    });
}

/// A setting's status line for the menu, as `give_text`: `which` 0 Reflex,
/// 1 the upscaler, 2 frame generation, 3 sharpening, 4 texture detail.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_status(which: u32, buf: *mut u8, cap: usize) -> usize {
    let text = match which {
        0 => larp_gpu::reflex::status(),
        1 => larp_gpu::dlss::status(),
        2 => larp_gpu::dlssfg::status(),
        3 => larp_gpu::sharpen::status(),
        4 => larp_gpu::cardmem::texture_drop_status(),
        _ => String::new(),
    };
    unsafe { give_text(&text, buf, cap) }
}

// ------------------------------------- the app's title hooks (scalar ones)

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_translate_as_host(null_slot: u32) {
    larp_gpu::descriptor::translate_as_host(null_slot);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_view_slot_freeing(handle: u64) {
    larp_gpu::descriptor::view_slot_freeing(handle);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_view_slot_freed(handle: u64) {
    larp_gpu::descriptor::view_slot_freed(handle);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_wcdemand_arm(allocator: usize) {
    larp_gpu::wcdemand::arm(allocator);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_wcdemand_allocated(allocator: usize, at: usize, len: usize) {
    larp_gpu::wcdemand::allocated(allocator, at, len);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_wcdemand_freeing(allocator: usize, at: usize) {
    larp_gpu::wcdemand::freeing(allocator, at);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_pager_open(base: usize, len: usize) {
    larp_gpu::pager::open(base, len);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_pager_not_reserved(len: usize) {
    larp_gpu::pager::not_reserved(len);
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_pager_alloc_map(map: *mut u8) -> bool {
    unsafe { larp_gpu::pager::alloc_map(map) }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_pager_free_map(map: *mut u8) {
    unsafe { larp_gpu::pager::free_map(map) }
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_pieces_open(base: usize, len: usize) {
    larp_gpu::pieces::open(base, len);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_pieces_not_reserved(len: usize) {
    larp_gpu::pieces::not_reserved(len);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_pieces_holds(at: u64, len: u64) -> bool {
    larp_gpu::pieces::holds(at, len)
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_pieces_classes(placed: usize, vertex: usize) {
    larp_gpu::pieces::classes(placed, vertex);
}

unsafe fn give_u64(value: Option<u64>, out: *mut u64) -> bool {
    match value {
        Some(v) => {
            if !out.is_null() {
                unsafe { *out = v };
            }
            true
        }
        None => false,
    }
}

/// `pieces::make`: false for `None`, else the address in `out`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_pieces_make(
    object: usize,
    vtable: usize,
    system: usize,
    len: usize,
    bind: u16,
    out: *mut u64,
) -> bool {
    unsafe { give_u64(larp_gpu::pieces::make(object, vtable, system, len, bind), out) }
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_pieces_unmade(address: u64) {
    larp_gpu::pieces::unmade(address);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_pieces_ended(object: usize, system: usize) {
    larp_gpu::pieces::ended(object, system);
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_pieces_system(address: u64, out: *mut u64) -> bool {
    unsafe { give_u64(larp_gpu::pieces::system(address), out) }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_pieces_alias_source(object: usize, size: u64, out: *mut u64) -> bool {
    unsafe { give_u64(larp_gpu::pieces::alias_source(object, size), out) }
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_rootsize_hooked() {
    larp_gpu::rootsize::hooked();
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_rootsize_learned(compute: bool, address: u64, size: u64) {
    larp_gpu::rootsize::learned(compute, address, size);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_slotfree_placed(push: usize) {
    larp_gpu::slotfree::placed(push);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_slotfree_defer(slot: u64) {
    larp_gpu::slotfree::defer(slot);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_tablefill_filled(table: u64, layout: u64) {
    larp_gpu::tablefill::filled(table, layout);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_tablefill_persistent_tables(
    array: usize,
    count: usize,
    made: usize,
    layout_at: usize,
    table_at: usize,
) {
    larp_gpu::tablefill::persistent_tables(array, count, made, layout_at, table_at);
}

/// The BVH builder's four functions (Win64 calling convention), in the
/// order prebuild, build, rehydrate, copy.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_bvh_functions(out: *mut [usize; 4]) {
    use larp_gpu::bvh;
    let f = [
        bvh::prebuild as *const () as usize,
        bvh::build as *const () as usize,
        bvh::rehydrate as *const () as usize,
        bvh::copy as *const () as usize,
    ];
    unsafe { out.write(f) };
}

/// `bvh::structure_block`: `title(ctx, size)` is the function as it was.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_bvh_structure_block(
    size: u64,
    ctx: *mut c_void,
    title: extern "C" fn(ctx: *mut c_void, size: u64) -> u64,
) -> u64 {
    larp_gpu::bvh::structure_block(size, |size| title(ctx, size))
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_bvh_structure_freed(at: u64) -> bool {
    larp_gpu::bvh::structure_freed(at)
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_bvh_now_hooked(console_prebuild: usize) {
    larp_gpu::bvh::now_hooked(console_prebuild);
}

/// `bvh::arena_at(global, Some(failures))`, or `None` without `has_failures`.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_bvh_arena_at(global: usize, has_failures: bool, failures: usize) {
    larp_gpu::bvh::arena_at(global, has_failures.then_some(failures));
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_reflex_tick_begin() {
    larp_gpu::reflex::tick_begin();
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_reflex_tick_end() {
    larp_gpu::reflex::tick_end();
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_reflex_frame_built() {
    larp_gpu::reflex::frame_built();
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_reflex_frame_posted(token: u64) {
    larp_gpu::reflex::frame_posted(token);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_dlss_wanted() -> bool {
    larp_gpu::dlss::wanted()
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_dlss_reset_hooked(request: usize) {
    larp_gpu::dlss::reset_hooked(request);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_dlss_render_thread_hooked() {
    larp_gpu::dlss::render_thread_hooked();
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_dlss_not_used(why: *const u8, len: usize) {
    larp_gpu::dlss::not_used(&unsafe { text_of(why, len) });
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_dlss_missing(upscaler: u32, why: *const u8, len: usize) {
    larp_gpu::dlss::missing(upscaler, &unsafe { text_of(why, len) });
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_dlss_render_frame_begins() {
    larp_gpu::dlss::render_frame_begins();
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_dlss_resetting() {
    larp_gpu::dlss::resetting();
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_dlss_answers() -> bool {
    larp_gpu::dlss::answers()
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_dlss_render_size(width: i32, height: i32, out: *mut [i32; 2]) {
    let (w, h) = larp_gpu::dlss::render_size(width, height);
    unsafe { out.write([w, h]) };
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_dlss_mode_picked(picked: u32, answered: u32) {
    larp_gpu::dlss::mode_picked(picked, answered);
}

/// The FidelityFX entry points the layer answers in the title's place
/// (Win64 calling convention): create_context, destroy_context, query,
/// dispatch.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_dlss_ffx_functions(out: *mut [usize; 4]) {
    use larp_gpu::dlss;
    let f = [
        dlss::create_context as *const () as usize,
        dlss::destroy_context as *const () as usize,
        dlss::query as *const () as usize,
        dlss::dispatch as *const () as usize,
    ];
    unsafe { out.write(f) };
}

/// `dlss::prepare` (`which` 0), `fsr::prepare` (1) or `ffx::prepare` (2):
/// the result's text as `give_text`, with `ok` saying which side it is.
/// The release takes the FidelityFX runtime to load: 1 and 2 are AMD's
/// (`ffx::Library::Amd`), 3 is `fsr::prepare` of the second one
/// (`ffx::Library::Ditto`), which the pinned source does not have.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_upscaler_prepare(which: u32, ok: *mut bool, buf: *mut u8, cap: usize) -> usize {
    #[cfg(not(feature = "release-src"))]
    let result = match which {
        0 => larp_gpu::dlss::prepare(),
        1 => larp_gpu::fsr::prepare(),
        2 => larp_gpu::ffx::prepare(),
        _ => Err("no such upscaler".to_owned()),
    };
    #[cfg(feature = "release-src")]
    let result = match which {
        0 => larp_gpu::dlss::prepare(),
        1 => larp_gpu::fsr::prepare(larp_gpu::ffx::Library::Amd),
        2 => larp_gpu::ffx::prepare(larp_gpu::ffx::Library::Amd),
        3 => larp_gpu::fsr::prepare(larp_gpu::ffx::Library::Ditto),
        _ => Err("no such upscaler".to_owned()),
    };
    if !ok.is_null() {
        unsafe { *ok = result.is_ok() };
    }
    let text = result.unwrap_or_else(|e| e);
    unsafe { give_text(&text, buf, cap) }
}

/// `cardmem::ask(Some(budget))`, or `None` without `has`.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_cardmem_ask(has: bool, budget: u64) {
    larp_gpu::cardmem::ask(has.then_some(budget));
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_cardmem_texture_drop() -> u32 {
    larp_gpu::cardmem::texture_drop()
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_cardmem_texture_drop_placed() {
    larp_gpu::cardmem::texture_drop_placed();
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_wcheap_ring_filling(entering: bool) {
    larp_gpu::wcheap::ring_filling(entering);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_wcheap_taken_rings_making(entering: bool) {
    larp_gpu::wcheap::taken_rings_making(entering);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_wcheap_object_rings_making(entering: bool) {
    larp_gpu::wcheap::object_rings_making(entering);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_wcheap_creating(bind: u16, mem_flags: u16, allocates: bool, initial_data: bool) {
    larp_gpu::wcheap::creating(bind, mem_flags, allocates, initial_data);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_wcheap_create_ended(ok: bool) {
    larp_gpu::wcheap::create_ended(ok);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_wcheap_borrowed_releases_seen() {
    larp_gpu::wcheap::borrowed_releases_seen();
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_wcheap_released(memory: usize, cpu_kind: u8) {
    larp_gpu::wcheap::released(memory, cpu_kind);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_texevents_unmapped(at: usize, len: usize) {
    larp_gpu::texevents::unmapped(at, len);
}

/// `texevents::unlocking(Some(mode))`, or `None` without `has`.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_texevents_unlocking(has: bool, mode: u8) {
    larp_gpu::texevents::unlocking(has.then_some(mode));
}

/// Diagnostics builds only (`texevents::mips`).
#[cfg(feature = "diagnostics")]
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_texmips_asked(texinfo: usize, target: u8, queued: u8, outcome: u32) {
    larp_gpu::texevents::mips::asked(texinfo, target, queued, outcome);
}

/// Diagnostics builds only (`texevents::mips`).
#[cfg(feature = "diagnostics")]
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_texmips_queued(texinfo: usize) -> u8 {
    larp_gpu::texevents::mips::queued(texinfo)
}

/// Diagnostics builds only (`texevents::mips`).
#[cfg(feature = "diagnostics")]
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_texmips_eligible(class: u32, index: u16, job: usize, target: u8, force: bool, passed: bool) {
    larp_gpu::texevents::mips::eligible(class, index, job, target, force, passed);
}

/// Diagnostics builds only (`texevents::mips`).
#[cfg(feature = "diagnostics")]
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_texmips_swapped(texinfo: usize, wanted: u8) {
    larp_gpu::texevents::mips::swapped(texinfo, wanted);
}

/// Diagnostics builds only (`texevents::mips`).
#[cfg(feature = "diagnostics")]
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_texmips_lowered(shortfall: i64, delta: i64) {
    larp_gpu::texevents::mips::lowered(shortfall, delta);
}

/// Diagnostics builds only (`texevents::mips`).
#[cfg(feature = "diagnostics")]
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_texmips_expiring(entering: bool) {
    larp_gpu::texevents::mips::expiring(entering);
}

/// Diagnostics builds only (`texevents::mips`).
#[cfg(feature = "diagnostics")]
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_texmips_released() {
    larp_gpu::texevents::mips::released();
}

/// Diagnostics builds only (`texevents::mips`).
#[cfg(feature = "diagnostics")]
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_texmips_record_made() {
    larp_gpu::texevents::mips::record_made();
}

/// Diagnostics builds only (`texevents::mips`).
#[cfg(feature = "diagnostics")]
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_texmips_band_set(old: u8, new: u8) {
    larp_gpu::texevents::mips::band_set(old, new);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_heapfeed_hooked() {
    larp_gpu::heapfeed::hooked();
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_heapfeed_on() -> bool {
    larp_gpu::heapfeed::on()
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_heapfeed_transient_pool(from: usize, to: usize) {
    larp_gpu::heapfeed::transient_pool((from, to));
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_heapfeed_flipped() {
    larp_gpu::heapfeed::flipped();
}

/// `nvprofile::command` (the `larp nvprofile` command's exit code). In the
/// release the driver profile is the program's own module
/// (`apps/larp/src/nvprofile.rs`), not the layer's: 3, nothing to do here.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_nvprofile_command() -> i32 {
    #[cfg(not(feature = "release-src"))]
    return larp_gpu::nvprofile::command();
    #[cfg(feature = "release-src")]
    3
}

// ------------- the app's title hooks with structures (apps/larp hooks.cpp,
// pieces.cpp, copyback.cpp): C layouts of the layer's argument types

/// `pager::Title`: addresses in the title's image.
#[repr(C)]
pub struct PagerTitle {
    pub lock: usize,
    pub lock_fn: usize,
    pub unlock_fn: usize,
    pub used: usize,
    pub budget: usize,
    pub starved: usize,
    pub peak: usize,
    pub categories: usize,
}

static PAGER_IN_FLIGHT: OnceLock<extern "C" fn(usize, usize) -> bool> = OnceLock::new();
fn pager_in_flight(at: usize, len: usize) -> bool {
    PAGER_IN_FLIGHT.get().is_some_and(|f| f(at, len))
}

/// `pager::install`: `has_budget` + `budget` stand for the `Option`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_pager_install(
    title: *const PagerTitle,
    in_flight: extern "C" fn(at: usize, len: usize) -> bool,
    has_budget: bool,
    budget: u64,
) {
    // SAFETY: the caller's structure, read once.
    let t = unsafe { &*title };
    let _ = PAGER_IN_FLIGHT.set(in_flight);
    larp_gpu::pager::install(
        larp_gpu::pager::Title {
            lock: t.lock,
            lock_fn: t.lock_fn,
            unlock_fn: t.unlock_fn,
            used: t.used,
            budget: t.budget,
            starved: t.starved,
            peak: t.peak,
            categories: t.categories,
        },
        pager_in_flight,
        has_budget.then_some(budget),
    );
}

/// `streamed::Windows`.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct StreamedWindows {
    pub cpu: usize,
    pub size: usize,
    pub gpu: usize,
}

impl StreamedWindows {
    fn rust(self) -> larp_gpu::streamed::Windows {
        larp_gpu::streamed::Windows { cpu: self.cpu, size: self.size, gpu: self.gpu }
    }
}

/// `streamed::placed`: `chunks` is `count` pairs {destination, size}.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_streamed_placed(windows: StreamedWindows, chunks: *const [usize; 2], count: usize) {
    let chunks: Vec<(usize, usize)> = if chunks.is_null() {
        Vec::new()
    } else {
        // SAFETY: the caller gave `count` pairs at `chunks`.
        unsafe { std::slice::from_raw_parts(chunks, count) }.iter().map(|c| (c[0], c[1])).collect()
    };
    larp_gpu::streamed::placed(windows.rust(), &chunks);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_streamed_filled(windows: StreamedWindows, memory: usize, len: usize) {
    larp_gpu::streamed::filled(windows.rust(), memory, len);
}

/// `streamed::released`: `in_map` false for `Release::Chunk`, true for `InMap`.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_streamed_released(windows: StreamedWindows, title: usize, size: usize, in_map: bool) {
    use larp_gpu::streamed::Release;
    larp_gpu::streamed::released(windows.rust(), title, size, if in_map { Release::InMap } else { Release::Chunk });
}

/// `wcheap::Resource`.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct WcheapResource {
    pub memory: usize,
    pub len: usize,
    pub mem_flags: u16,
    pub bind: u16,
}

impl WcheapResource {
    fn rust(self) -> larp_gpu::wcheap::Resource {
        larp_gpu::wcheap::Resource { mem_flags: self.mem_flags, bind: self.bind, memory: self.memory, len: self.len }
    }
}

/// `wcheap::Lock`: `has_resource` + `resource` stand for the `Option`.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct WcheapLock {
    pub ptr: usize,
    pub size: usize,
    pub resource: WcheapResource,
    pub mode: u8,
    pub has_resource: bool,
}

impl WcheapLock {
    fn rust(self) -> larp_gpu::wcheap::Lock {
        larp_gpu::wcheap::Lock {
            ptr: self.ptr,
            size: self.size,
            mode: self.mode,
            resource: self.has_resource.then(|| self.resource.rust()),
        }
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_wcheap_created(resource: WcheapResource, initial_data: bool) {
    larp_gpu::wcheap::created(resource.rust(), initial_data);
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_wcheap_created_borrowed(resource: WcheapResource) {
    larp_gpu::wcheap::created_borrowed(resource.rust());
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_wcheap_buffer_releasing(resource: WcheapResource) {
    larp_gpu::wcheap::buffer_releasing(resource.rust());
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_wcheap_locked(lock: *const WcheapLock) {
    // SAFETY: the caller's structure, read once.
    larp_gpu::wcheap::locked(unsafe { *lock }.rust());
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_wcheap_unlocking(lock: *const WcheapLock) {
    // SAFETY: the caller's structure, read once.
    larp_gpu::wcheap::unlocking(unsafe { *lock }.rust());
}

/// `texevents::video_skipped`: 0 NoTextures, 1 NotPlaying, 2 SetIndex.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_texevents_video_skipped(why: u8) {
    use larp_gpu::texevents::VideoSkip;
    larp_gpu::texevents::video_skipped(match why {
        0 => VideoSkip::NoTextures,
        1 => VideoSkip::NotPlaying,
        _ => VideoSkip::SetIndex,
    });
}

/// A present plane of a decoded video frame: its number and its address.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct VideoPlane {
    pub at: usize,
    pub plane: u32,
}

/// `texevents::video_written`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_texevents_video_written(
    windows: StreamedWindows,
    player: usize,
    set: u32,
    planes: *const VideoPlane,
    count: usize,
) {
    let planes: Vec<(u32, usize)> = if planes.is_null() {
        Vec::new()
    } else {
        // SAFETY: the caller gave `count` planes at `planes`.
        unsafe { std::slice::from_raw_parts(planes, count) }.iter().map(|p| (p.plane, p.at)).collect()
    };
    larp_gpu::texevents::video_written(windows.rust(), player, set, &planes);
}

/// `dlssfg::Camera`.
#[repr(C)]
pub struct DlssfgCamera {
    pub matrix: [[f32; 4]; 4],
    pub near: f32,
    pub far: f32,
    pub fov_degrees: f32,
    pub aspect: f32,
}

static CAMERA_SOURCE: OnceLock<extern "C" fn(*mut DlssfgCamera) -> bool> = OnceLock::new();
fn camera_source() -> Option<larp_gpu::dlssfg::Camera> {
    let source = CAMERA_SOURCE.get()?;
    let mut c = DlssfgCamera { matrix: [[0.0; 4]; 4], near: 0.0, far: 0.0, fov_degrees: 0.0, aspect: 0.0 };
    source(&mut c).then_some(larp_gpu::dlssfg::Camera {
        matrix: c.matrix,
        near: c.near,
        far: c.far,
        fov_degrees: c.fov_degrees,
        aspect: c.aspect,
    })
}

/// `dlssfg::set_camera_source`: `source` fills the camera and returns true,
/// or returns false for `None`. First call wins.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_dlssfg_set_camera_source(source: extern "C" fn(out: *mut DlssfgCamera) -> bool) {
    if CAMERA_SOURCE.set(source).is_ok() {
        larp_gpu::dlssfg::set_camera_source(camera_source);
    }
}

fn copyback_case(case: u8) -> larp_gpu::copyback::buffers::Case {
    use larp_gpu::copyback::buffers::Case;
    match case {
        0 => Case::RegionMap,
        1 => Case::QueryTarget,
        2 => Case::WaterTarget,
        3 => Case::Item,
        _ => Case::ReadMap,
    }
}

/// A `Result<usize, &str>`: true with the value in `out`, or false with the
/// error's text in `err` (its whole length in `err_len`).
unsafe fn give_result(
    result: Result<usize, &'static str>,
    out: *mut usize,
    err: *mut u8,
    cap: usize,
    err_len: *mut usize,
) -> bool {
    match result {
        Ok(v) => {
            if !out.is_null() {
                unsafe { *out = v };
            }
            true
        }
        Err(e) => {
            let n = unsafe { give_text(e, err, cap) };
            if !err_len.is_null() {
                unsafe { *err_len = n };
            }
            false
        }
    }
}

/// `copyback::buffers::texture_buffer`: `case` 0 RegionMap, 1 QueryTarget,
/// 2 WaterTarget, 3 Item, 4 ReadMap.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_copyback_texture_buffer(
    resource: usize,
    case: u8,
    out: *mut usize,
    err: *mut u8,
    cap: usize,
    err_len: *mut usize,
) -> bool {
    unsafe {
        give_result(larp_gpu::copyback::buffers::texture_buffer(resource, copyback_case(case)), out, err, cap, err_len)
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_copyback_card_written(resource: usize) -> bool {
    larp_gpu::copyback::buffers::card_written(resource)
}

/// `copyback::buffers::item_block`, as `larp_rs_copyback_texture_buffer`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_copyback_item_block(
    resource: usize,
    level: u32,
    slice: u32,
    pitch: u32,
    size: u32,
    out: *mut usize,
    err: *mut u8,
    cap: usize,
    err_len: *mut usize,
) -> bool {
    unsafe {
        give_result(larp_gpu::copyback::buffers::item_block(resource, level, slice, pitch, size), out, err, cap, err_len)
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_copyback_item_copy(list: usize, block: usize) -> bool {
    larp_gpu::copyback::buffers::item_copy(list, block)
}

#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_copyback_item_free(block: usize) -> bool {
    larp_gpu::copyback::buffers::item_free(block)
}

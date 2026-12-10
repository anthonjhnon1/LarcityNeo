//! The AMD flavor (crate feature `amd-src`, cmake `-DLARP_RUST_SRC=amd`): what
//! the AMD line's layer has that the release's has not, and what it lacks
//! that the C++ runtime (written against the release) relies on. The AMD line
//! is the commit of `v1.2.4-amd` (15c6efcd): `v1.2.4` plus the AMD changes,
//! so older than the release the other wrappers follow.
//!
//! - Exports of its own, declared in `include/larp/ffi/gpu_rust_amd.h`:
//!   Anti-Lag 2 (`antilag`), and its own form of the frame clock's cap
//!   (`frame::setting_rate`; the other sources' is in lib.rs).
//! - The layer's own window. The release's window procedure asks a handler
//!   first (`on_presenter_message`); the AMD line's has no such handler: it
//!   knows Alt+Enter and nothing else. [`window_class`] gives the window the
//!   release's procedure instead, without touching the layer.
//!
//! The functions of the release that the AMD line lacks altogether are in
//! lib.rs and title_mips.rs, each under `#[cfg(feature = "amd-src")]` beside
//! the wrapper it replaces.

use std::ffi::c_void;
use std::sync::OnceLock;

/// `antilag::set`: AMD Radeon Anti-Lag 2 on or off (the settings' `antilag2`,
/// `LARP_ANTILAG2`). The layer turns it off by itself while frame generation
/// runs and where the driver is not AMD's.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_antilag_set(on: bool) {
    larp_gpu::antilag::set(on);
}

/// `antilag::tick_start`: the driver's update, immediately before the
/// title's tick reads the pad (the hook of `frame_game_state_ingame_tick_q`).
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_antilag_tick_start() {
    larp_gpu::antilag::tick_start();
}

/// `antilag::status`: the option's status line, as `larp_rs_status` gives one.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn larp_rs_antilag_status(buf: *mut u8, cap: usize) -> usize {
    unsafe { crate::give_text(&larp_gpu::antilag::status(), buf, cap) }
}

/// `frame::setting_rate`: the frame-rate cap the title's settings block takes
/// (`frame_rate`), which the frame clock follows: the title asks for a 60 Hz
/// clock whatever its cap, so 120 and 240 take effect here.
#[unsafe(no_mangle)]
pub extern "C" fn larp_rs_frame_setting_rate(rate: u32) {
    larp_gpu::frame::setting_rate(rate);
}

// ------------------------------------------------- the layer's own window

/// The release's `WindowMessageHandler`: whether the message was taken.
pub(crate) type Handler = fn(*mut c_void, u32, usize, isize) -> bool;

static HANDLER: OnceLock<Handler> = OnceLock::new();

/// `WNDCLASSEXW`.
#[repr(C)]
struct WndClassExW {
    size: u32,
    style: u32,
    procedure: Option<unsafe extern "system" fn(*mut c_void, u32, usize, isize) -> isize>,
    class_extra: i32,
    window_extra: i32,
    instance: *mut c_void,
    icon: *mut c_void,
    cursor: *mut c_void,
    background: *mut c_void,
    menu_name: *const u16,
    class_name: *const u16,
    small_icon: *mut c_void,
}

#[link(name = "user32")]
unsafe extern "system" {
    fn RegisterClassExW(class: *const WndClassExW) -> u16;
    fn DefWindowProcW(hwnd: *mut c_void, message: u32, wparam: usize, lparam: isize) -> isize;
    fn LoadCursorW(instance: *mut c_void, name: *const u16) -> *mut c_void;
}
#[link(name = "kernel32")]
unsafe extern "system" {
    fn GetModuleHandleW(name: *const u16) -> *mut c_void;
}

const WM_SYSCOMMAND: u32 = 0x0112;
const SC_KEYMENU: usize = 0xF060;
/// `IDC_ARROW`.
const ARROW: *const u16 = 32512 as *const u16;
/// The layer's class name (host.rs `make_window`).
const CLASS: [u16; 5] = [b'l' as u16, b'a' as u16, b'r' as u16, b'p' as u16, 0];

/// The procedure of the layer's window as the release has it (host.rs
/// `window_proc` and `handle_presenter_window_proc` at 06c7b857): the
/// keyboard's menu mode never starts, Alt+Enter is the layer's, then the
/// handler, then the default handling. The AMD line's own does the second
/// and the last.
unsafe extern "system" fn window_proc(hwnd: *mut c_void, message: u32, wparam: usize, lparam: isize) -> isize {
    if message == WM_SYSCOMMAND && (wparam & 0xFFF0) == SC_KEYMENU {
        return 0;
    }
    if larp_gpu::alt_enter(hwnd, message, wparam, lparam) {
        return 0;
    }
    if HANDLER.get().is_some_and(|handler| handler(hwnd, message, wparam, lparam)) {
        return 0;
    }
    // SAFETY: the default handling of the window this procedure is called for.
    unsafe { DefWindowProcW(hwnd, message, wparam, lparam) }
}

/// Has the layer's window ask `handler` first, as the release's
/// `on_presenter_message` does. The layer registers its window class (`larp`,
/// of the program's module, with the arrow cursor) just before it creates
/// the window, and goes on when the class is there already; so the class is
/// registered here first, the same but for its procedure, and the layer's
/// window is created with [`window_proc`]. Must be called before the layer
/// shows a picture (the C++ start calls it when the layer is installed).
/// First call wins.
pub(crate) fn window_class(handler: Handler) {
    if HANDLER.set(handler).is_err() {
        return;
    }
    // SAFETY: plain calls; the class's strings are static.
    let atom = unsafe {
        let class = WndClassExW {
            size: size_of::<WndClassExW>() as u32,
            style: 0,
            procedure: Some(window_proc),
            class_extra: 0,
            window_extra: 0,
            instance: GetModuleHandleW(std::ptr::null()),
            icon: std::ptr::null_mut(),
            cursor: LoadCursorW(std::ptr::null_mut(), ARROW),
            background: std::ptr::null_mut(),
            menu_name: std::ptr::null(),
            class_name: CLASS.as_ptr(),
            small_icon: std::ptr::null_mut(),
        };
        RegisterClassExW(&class)
    };
    if atom == 0 {
        tracing::warn!(
            error = %std::io::Error::last_os_error(),
            "the layer's window class could not be registered ahead of the layer: its window takes no input handler and keeps the layer's own title"
        );
    }
}

// The adapter between the runtime's tables and the Rust GPU layer's C
// interface (larp/ffi/rust_gpu.h).
#include "larp/ffi/rust_gpu.h"

#include <atomic>
#include <cwchar>
#include <format>
#include <mutex>
#include <string>
#include <string_view>

#include <windows.h>

#include "larp/core/perf_log.h"
#include "larp/core/log.h"
#include "larp/ffi/gpu_rust.h"
#include "larp/gpu/console.h"
#include "larp/gpu/wcdemand.h"
#include "larp/hle/gpu_hooks.h"
#include "larp/hle/modules/d3d12x.h"
#include "larp/hle/modules/xmem.h"
#include "larp/hle/settings.h"
#include "larp/loader/crash.h"

namespace larp::ffi::rust_gpu {

namespace {

constexpr char kName[] = "Rust larp-gpu (ffi/larp-gpu-ffi)";

// The layer's `tracing` lines, into the C++ log under their Rust target.
void log_sink(uint8_t level, const uint8_t* target, size_t target_len, const uint8_t* text, size_t text_len) {
  const Level l = level <= static_cast<uint8_t>(Level::Trace) ? static_cast<Level>(level) : Level::Trace;
  const std::string_view from(reinterpret_cast<const char*>(target), target_len);
  const std::string_view said(reinterpret_cast<const char*>(text), text_len);
  log_text(l, from, said);
  // A panic of the layer (log.rs's hook sends its message before the layer
  // prints it): into the crash log and a crash file, as the release's panic
  // hook appends it to the crash log. Where the panic reaches the C boundary
  // the process ends by a fail-fast, which no handler of ours sees.
  if (is_panic_line(level, from, said)) crash::log_crash(std::format("larp: {}", said));
}

// ---- hle::d3d12x::GpuEntry ----

larp_rs_d3d12x_exports_t g_exports{};

i32 create_device(const void* adapter, const u32* parameters, const void* iid, void** out) {
  sync_console();
  // The released layer shows the picture at the size the run names (the Rust
  // settings' `set_present_size`); without it, at the largest plane's, the 4K
  // UI plane's. The settings are read before the title makes its device.
  if (const auto size = hle::settings::output_size()) larp_rs_set_present_size(size->first, size->second);
  return larp_rs_device_create(adapter, parameters, iid, const_cast<const void**>(out));
}
void on_failure(void (*report)(const char* what, usize len)) {
  larp_rs_on_failure(reinterpret_cast<void (*)(const uint8_t*, size_t)>(report));
}
void use_shader_cache(const wchar_t* dir) {
  larp_rs_use_shader_cache(reinterpret_cast<const uint16_t*>(dir), std::wcslen(dir));
}
void use_pipeline_cache(const wchar_t* dir) {
  larp_rs_use_pipeline_cache(reinterpret_cast<const uint16_t*>(dir), std::wcslen(dir));
}
// False with `error` filled (NUL-terminated, cut to the buffer) when refused.
bool shader_replace_open(char* error, usize error_len) {
  usize len = 0;
  const usize cap = error_len ? error_len - 1 : 0;
  if (larp_rs_shader_replace_open(reinterpret_cast<uint8_t*>(error), cap, &len)) return true;
  if (error_len) error[len < cap ? len : cap] = '\0';
  return false;
}

hle::d3d12x::GpuEntry entry() {
  using hle::d3d12x::GpuEntry;
  larp_rs_d3d12x_exports(&g_exports);
  GpuEntry e;
  e.name = kName;
  e.create_device = &create_device;
  // The title's calls go straight to the Rust functions (Win64 convention).
  e.configure_virtual_memory = reinterpret_cast<decltype(e.configure_virtual_memory)>(g_exports.configure_virtual_memory);
  e.serialize_root_signature = reinterpret_cast<decltype(e.serialize_root_signature)>(g_exports.serialize_root_signature);
  e.serialize_versioned_root_signature =
      reinterpret_cast<decltype(e.serialize_versioned_root_signature)>(g_exports.serialize_versioned_root_signature);
  e.create_root_signature_deserializer =
      reinterpret_cast<decltype(e.create_root_signature_deserializer)>(g_exports.create_root_signature_deserializer);
  e.use_allocator = &larp_rs_use_allocator;
  e.on_failure = &on_failure;
  e.use_shader_cache = &use_shader_cache;
  e.use_pipeline_cache = &use_pipeline_cache;
  e.shader_replace_open = &shader_replace_open;
  e.feed_watchdog_at = &larp_rs_feed_watchdog_at;
  e.stacks_at_stall = &larp_rs_stacks_at_stall;
  e.cardmem_ask = &larp_rs_cardmem_ask;
  e.configure_graphics_pipeline_residency = &larp_rs_configure_graphics_pipeline_residency;
  e.set_default_present_cap = &larp_rs_set_default_present_cap;
  e.set_native_output = &larp_rs_set_native_output;
  return e;
}

// ---- hle::GpuHooks ----

hle::MipDestination mips_destination(uptr at, usize len) {
  const larp_rs_mip_destination_t d = larp_rs_mips_destination(at, len);
  return hle::MipDestination{static_cast<hle::MipDestination::Kind>(d.kind), d.token};
}
larp_rs_mip_destination_t rust_destination(hle::MipDestination into) {
  return larp_rs_mip_destination_t{static_cast<uint8_t>(into.kind), into.token};
}
void mips_landed(hle::MipDestination into, bool ok) { larp_rs_mips_landed(rust_destination(into), ok); }
void mips_dropped(hle::MipDestination into) { larp_rs_mips_dropped(rust_destination(into)); }

// The Rust keeps its guards per thread; the ranges are not needed again.
void title_memory_read_done(uptr, usize) { larp_rs_title_memory_read_done(); }
void title_memory_remapping_done(uptr, usize) { larp_rs_title_memory_remapping_done(); }

hle::GpuHooks hooks() {
  hle::GpuHooks h;
  h.kernel_write_begins = &larp_rs_kernel_write_begins;
  h.kernel_wrote = &larp_rs_kernel_wrote;
  h.title_memory_reading = &larp_rs_title_memory_reading;
  h.title_memory_read_done = &title_memory_read_done;
  h.title_sleep = &larp_rs_title_sleep;
  h.alt_enter = &larp_rs_alt_enter;
  h.save_pipeline_cache = &larp_rs_save_pipeline_cache;
  h.capture_key = &larp_rs_capture_key;
  h.passrec_key = &larp_rs_passrec_key;
  h.passrec_on = &larp_rs_passrec_on;
  h.overlay_perf_toggle = &larp_rs_overlay_perf_toggle;
  h.holding_input = &larp_rs_holding_input;
  h.frame_current = &larp_rs_frame_current;
  h.mips_destination = &mips_destination;
  h.mips_landed = &mips_landed;
  h.mips_dropped = &mips_dropped;
  h.on_frame_thread = &larp_rs_on_frame_thread;
  h.on_report = &larp_rs_on_report;
  h.regions_reserved = &larp_rs_regions_reserved;
  // The write-combined heap: the C++ port unless LARP_WCDEMAND=rust (gpu/wcdemand.h).
  if (gpu::wcdemand::in_use()) {
    h.wcdemand_on_demand = [](u32 kind, u64 flags, u32 protect) {
      return gpu::wcdemand::on_demand(kind, flags, protect);
    };
    h.wcdemand_reserved = [](uptr base, usize len, u32 protect) { gpu::wcdemand::reserved(base, len, protect); };
  } else {
    h.wcdemand_on_demand = &larp_rs_wcdemand_on_demand;
    h.wcdemand_reserved = &larp_rs_wcdemand_reserved;
  }
  h.title_memory_remapping = &larp_rs_title_memory_remapping;
  h.title_memory_remapping_done = &title_memory_remapping_done;
  h.title_memory_remapped = &larp_rs_title_memory_remapped;
  h.title_memory_view_again = &larp_rs_title_memory_view_again;
  h.title_memory_view = &larp_rs_title_memory_view;
  h.hdr_display_info = &larp_rs_hdr_display_info;
  return h;
}

// What the runtime keeps on its own side (gpu_hooks.h: registered there
// whether or not a layer is installed); the Rust layer calls these, which
// ask the runtime at each call, so the order of registration does not matter.
// `set_window_title`'s text, and whether the layer's window has it yet.
std::wstring g_window_title;
std::atomic<bool> g_window_titled{false};

bool window_input(void* hwnd, uint32_t message, uintptr_t wparam, intptr_t lparam, intptr_t* result) {
  // The layer's window procedure asks here first for every message, so the
  // first one after the window's creation names it: on the window's own
  // thread, and before the layer reads the text for its caption (at its
  // first frame report). WM_NCCREATE's default handling sets the text the
  // window was created with, so nothing is set at or before it.
  if (message != WM_GETMINMAXINFO && message != WM_NCCREATE && !g_window_title.empty() &&
      !g_window_titled.exchange(true, std::memory_order_relaxed))
    SetWindowTextW(static_cast<HWND>(hwnd), g_window_title.c_str());
  const std::optional<iptr> handled = hle::window_input(hwnd, message, wparam, lparam);
  if (!handled) return false;
  *result = *handled;
  return true;
}
void every_report() {
  perf::report();
  gpu::wcdemand::report();
  if (auto f = hle::registered_every_report()) f();
}
void present() {
  perf::frame();
  if (auto f = hle::registered_present()) f();
}

}  // namespace

void set_window_title(std::wstring_view title) {
  if (!g_window_titled.load(std::memory_order_relaxed)) g_window_title = title;
}

void sync_console() noexcept {
  larp_rs_console_set(gpu::console::current() == gpu::console::Console::SeriesS);
}

const char* install() {
  static std::once_flag once;
  std::call_once(once, [] {
    larp_rs_log_init(&log_sink, static_cast<uint8_t>(log_cap()));
    perf::start();
    sync_console();
    hle::d3d12x::set_gpu_entry(entry());
    // Hands over what the runtime registered before now (frame thread, reports).
    hle::set_gpu_hooks(hooks());
    larp_rs_on_window_input(&window_input);
    larp_rs_on_every_report(&every_report);
    larp_rs_on_present(&present);
    larp_rs_regions_mapped_pages_from(&hle::xmem::mapped_pages_c);
    larp_rs_log_hello();
  });
  return kName;
}

}  // namespace larp::ffi::rust_gpu

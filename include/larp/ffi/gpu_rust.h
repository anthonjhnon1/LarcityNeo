/* The Rust GPU layer (ref/src/crates/larp-gpu, unchanged) behind a C ABI:
 * what the static library ffi/larp-gpu-ffi exports (design/HYBRID.md).
 *
 * Kept in step by hand with ffi/larp-gpu-ffi/src/{lib,log}.rs; each function
 * is a thin call of the Rust item its comment names. Plain C, so it reads
 * the same from C and C++. The C++ side does not call these directly: the
 * adapter (larp/ffi/rust_gpu.h) fills the runtime's two tables with them.
 *
 * Conventions:
 * - Text out: (buf, cap) is the caller's buffer, no terminator is written;
 *   the function returns the text's whole length, of which the first
 *   min(length, cap) bytes are in buf.
 * - Text in: (ptr, len), UTF-8, no terminator needed. Paths are UTF-16.
 * - `has` + value stands for the Rust's Option.
 * - Callbacks registered here are called from the layer's threads and the
 *   title's; "first call wins" means later calls change nothing.
 * - Functions that hand out addresses for the title to call (d3d12x, bvh,
 *   the FidelityFX entry points) give Win64-convention functions.
 */
#ifndef LARP_FFI_GPU_RUST_H
#define LARP_FFI_GPU_RUST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*larp_rs_callback)(void);

/* ---- log (log.rs) ---- */

/* level: 0 error, 1 warn, 2 info, 3 debug, 4 trace (larp::Level). */
typedef void (*larp_rs_log_sink)(uint8_t level, const uint8_t* target, size_t target_len, const uint8_t* text,
                                 size_t text_len);
/* Sends the layer's tracing lines of `most` and above to `sink`, and a
 * panic's message as an error. Once, before anything else here. */
bool larp_rs_log_init(larp_rs_log_sink sink, uint8_t most);
/* One info line through the sink, as the layer's own (checks the path). */
void larp_rs_log_hello(void);

/* ---- set-up ---- */

/* console::set / current. */
void larp_rs_console_set(bool series_s);
bool larp_rs_console_series_s(void);
/* on_failure: `report` must not return. First call wins. */
void larp_rs_on_failure(void (*report)(const uint8_t* what, size_t len));
/* resource::use_allocator (XMemAlloc, XMemFree). First call wins. */
void larp_rs_use_allocator(void* (*alloc)(size_t size, uint64_t attributes),
                           void (*free)(void* address, uint64_t attributes));
/* shader_cache::use_shader_cache, pipeline::use_pipeline_cache. */
void larp_rs_use_shader_cache(const uint16_t* dir, size_t len);
void larp_rs_use_pipeline_cache(const uint16_t* dir, size_t len);
/* shader_replace::open: true, or false with the error's text in err. */
bool larp_rs_shader_replace_open(uint8_t* err, size_t cap, size_t* err_len);
/* pipeline::feed_watchdog_at / stacks_at_stall / wait_until_all_made. */
void larp_rs_feed_watchdog_at(uintptr_t at);
void larp_rs_stacks_at_stall(larp_rs_callback dump);
void larp_rs_wait_until_all_made(void);
/* What only the released source's layer is told (LARP_RUST_SRC=release);
   nothing with the pinned one. set_present_size (the run's output size,
   before the device is made), set_default_present_cap,
   larp_core::NATIVE_OUTPUT (the native ultrawide output the start chose; set once),
   pipeline::configure_graphics_pipeline_residency (first call wins),
   pipeline::render_phases_hooked. */
void larp_rs_set_present_size(uint32_t width, uint32_t height);
void larp_rs_set_default_present_cap(uint32_t width, uint32_t height);
void larp_rs_set_native_output(uint32_t width, uint32_t height);
void larp_rs_configure_graphics_pipeline_residency(bool keep);
/* hdr::display_info: {min, max, max full frame} nits into out[3] when the
   layer presents HDR10 (LARP_HDR=1, the display in HDR mode); else false. */
bool larp_rs_hdr_display_info(float* out);
void larp_rs_render_phases_hooked(void);

/* ---- d3d12_xs.dll ---- */

typedef struct larp_rs_d3d12x_exports_t {
  uintptr_t configure_virtual_memory;           /* device::configure_virtual_memory */
  uintptr_t create_device;                      /* device::create */
  uintptr_t serialize_root_signature;           /* root::serialize */
  uintptr_t serialize_versioned_root_signature; /* root::serialize_versioned */
  uintptr_t create_root_signature_deserializer; /* root::create_deserializer */
  uintptr_t iid_device;                         /* &device::IID (data) */
} larp_rs_d3d12x_exports_t;
void larp_rs_d3d12x_exports(larp_rs_d3d12x_exports_t* out);
/* device::create. */
int32_t larp_rs_device_create(const void* adapter, const uint32_t* parameters, const void* iid, const void** out);
/* The host's ID3D12Device (not add-ref'd), made now if it was not yet (with
 * all the layer does before making it); null without one. */
void* larp_rs_host_device(void);

/* ---- hle/gpu_hooks.h's slots ---- */

void larp_rs_kernel_write_begins(uintptr_t at, size_t len);
void larp_rs_kernel_wrote(uintptr_t at, size_t len);
/* title_memory_reading's guard: held until this thread's next read_done. */
void larp_rs_title_memory_reading(uintptr_t at, size_t len);
void larp_rs_title_memory_read_done(void);
/* framewaits::title_sleep: sleep(ms) is called once. */
void larp_rs_title_sleep(uintptr_t at, uint32_t ms, void (*sleep)(uint32_t ms));
bool larp_rs_alt_enter(void* hwnd, uint32_t message, uintptr_t wparam, intptr_t lparam);
void larp_rs_save_pipeline_cache(void);
void larp_rs_capture_key(void);
/* passrec: a diagnostics build of the library; nothing / false otherwise. */
void larp_rs_passrec_key(void);
bool larp_rs_passrec_on(void);
void larp_rs_overlay_perf_toggle(void);
bool larp_rs_holding_input(void);
uint64_t larp_rs_frame_current(void);
/* mips::Destination: kind 0 title memory, 1 a transient buffer (the token
 * owns the layer's hold), 2 refused. A token goes back exactly once, to
 * landed or dropped. */
typedef struct larp_rs_mip_destination_t {
  uint8_t kind;
  uint64_t token;
} larp_rs_mip_destination_t;
larp_rs_mip_destination_t larp_rs_mips_destination(uintptr_t at, size_t len);
void larp_rs_mips_landed(larp_rs_mip_destination_t into, bool ok);
void larp_rs_mips_dropped(larp_rs_mip_destination_t into);
/* on_frame_thread, on_every_report, queue::on_present: first call wins.
 * on_report: added, called in order. */
void larp_rs_on_frame_thread(larp_rs_callback start);
void larp_rs_on_report(larp_rs_callback report);
void larp_rs_on_every_report(larp_rs_callback report);
void larp_rs_on_present(larp_rs_callback hook);
/* on_window_input: returns whether the message was handled, with the
 * window procedure's result in *result. First call wins. */
typedef bool (*larp_rs_window_input)(void* hwnd, uint32_t message, uintptr_t wparam, intptr_t lparam,
                                     intptr_t* result);
void larp_rs_on_window_input(larp_rs_window_input f);

/* ---- title memory (hle xmem) ---- */

void larp_rs_regions_reserved(uintptr_t base, size_t len, uint32_t kind, uint64_t flags, uint32_t protect,
                              bool title_placed);
bool larp_rs_wcdemand_on_demand(uint32_t kind, uint64_t flags, uint32_t protect);
void larp_rs_wcdemand_reserved(uintptr_t base, size_t len, uint32_t protect);
/* title_memory_remapping's guard: held until this thread's next _done. */
void larp_rs_title_memory_remapping(uintptr_t at, size_t len);
void larp_rs_title_memory_remapping_done(void);
void larp_rs_title_memory_remapped(uintptr_t at, size_t len);
void larp_rs_title_memory_view_again(uintptr_t at, size_t len);
void larp_rs_title_memory_view(uintptr_t at, size_t len, uintptr_t section, uint64_t offset);
/* Counters of the runtime's mapping calls (diagnostics reports). */
void larp_rs_title_memory_view_call(bool map, size_t pages, size_t alive);
void larp_rs_title_memory_view_cut(size_t again);
/* why: 0 Section, 1 Place, 2 Placeholders, 3 Joined. */
void larp_rs_title_memory_view_short(uint32_t why, size_t n);
void larp_rs_mapping_note(size_t what, uint64_t n);
/* mapping_change: MappingOrigin::Scatter, or Title { at, image }. */
void larp_rs_mapping_change(bool scatter, uintptr_t at, uintptr_t image, bool map, uint64_t pages);
/* regions::mapped_pages_from: `pages` calls push(ctx, address, section,
 * place) for each 64 KiB page [from, to) shows now; false (nothing kept)
 * where it cannot say without waiting. First call wins. */
typedef void (*larp_rs_mapped_pages_push)(void* ctx, uintptr_t at, uintptr_t section, uintptr_t place);
typedef bool (*larp_rs_mapped_pages)(uintptr_t from, uintptr_t to, void* ctx, larp_rs_mapped_pages_push push);
void larp_rs_regions_mapped_pages_from(larp_rs_mapped_pages pages);
void larp_rs_title_wc_heap(uintptr_t allocator);

/* ---- settings (hle settings) ---- */

void larp_rs_dlss_ask_upscaler(bool has, uint32_t which);
void larp_rs_dlss_ask_scale(double scale);
bool larp_rs_dlss_live(void);
uint32_t larp_rs_dlssfg_ask(uint32_t count);
void larp_rs_dlssfg_ask_generator(bool has, uint32_t which);
void larp_rs_sharpen_ask(double strength);
void larp_rs_cardmem_ask_texture_drop(uint32_t levels);
/* planes::ask_exposure: the finished picture's brightness offset in EV (-2 to
 * +2). The released layer's: with the pinned source it does nothing, and the
 * program does not put it into the settings' table (apps/larp/imports.cpp). */
void larp_rs_exposure_ask(double ev);
/* The frame-rate cap the title's settings block takes (frame_rate), which the frame clock paces by:
 * frame::setting_rate on the AMD line, frame::set_cap on the release's (upstream/0137); nothing with
 * the pinned source. */
void larp_rs_frame_setting_rate(uint32_t rate);
/* reflex::set: 0 off, 1 on, 2 boost. */
void larp_rs_reflex_set(uint8_t mode);
/* A setting's status line: which 0 Reflex, 1 the upscaler, 2 frame
 * generation, 3 sharpening, 4 texture detail. */
size_t larp_rs_status(uint32_t which, uint8_t* buf, size_t cap);

/* ---- the app's title hooks (those with scalar arguments) ---- */

void larp_rs_translate_as_host(uint32_t null_slot);       /* descriptor::translate_as_host */
void larp_rs_view_slot_freeing(uint64_t handle);          /* descriptor::view_slot_freeing */
void larp_rs_view_slot_freed(uint64_t handle);            /* descriptor::view_slot_freed */
void larp_rs_wcdemand_arm(uintptr_t allocator);
void larp_rs_wcdemand_allocated(uintptr_t allocator, uintptr_t at, size_t len);
void larp_rs_wcdemand_freeing(uintptr_t allocator, uintptr_t at);
void larp_rs_pager_open(uintptr_t base, size_t len);
void larp_rs_pager_not_reserved(size_t len);
bool larp_rs_pager_alloc_map(uint8_t* map);
void larp_rs_pager_free_map(uint8_t* map);
void larp_rs_pieces_open(uintptr_t base, size_t len);
void larp_rs_pieces_not_reserved(size_t len);
bool larp_rs_pieces_holds(uint64_t at, uint64_t len);
void larp_rs_pieces_classes(uintptr_t placed, uintptr_t vertex);
/* Option<u64> results: false for None, else the value in *out. */
bool larp_rs_pieces_make(uintptr_t object, uintptr_t vtable, uintptr_t system, size_t len, uint16_t bind,
                         uint64_t* out);
void larp_rs_pieces_unmade(uint64_t address);
void larp_rs_pieces_ended(uintptr_t object, uintptr_t system);
bool larp_rs_pieces_system(uint64_t address, uint64_t* out);
bool larp_rs_pieces_alias_source(uintptr_t object, uint64_t size, uint64_t* out);
void larp_rs_rootsize_hooked(void);
void larp_rs_rootsize_learned(bool compute, uint64_t address, uint64_t size);
void larp_rs_slotfree_placed(uintptr_t push);
void larp_rs_slotfree_defer(uint64_t slot);
void larp_rs_tablefill_filled(uint64_t table, uint64_t layout);
void larp_rs_tablefill_persistent_tables(uintptr_t array, size_t count, uintptr_t made, uintptr_t layout_at,
                                         uintptr_t table_at);
/* bvh::prebuild, build, rehydrate, copy, in that order. */
void larp_rs_bvh_functions(uintptr_t out[4]);
/* bvh::structure_block: title(ctx, size) is the function as it was. */
uint64_t larp_rs_bvh_structure_block(uint64_t size, void* ctx, uint64_t (*title)(void* ctx, uint64_t size));
bool larp_rs_bvh_structure_freed(uint64_t at);
void larp_rs_bvh_now_hooked(uintptr_t console_prebuild);
void larp_rs_bvh_arena_at(uintptr_t global, bool has_failures, uintptr_t failures);
void larp_rs_reflex_tick_begin(void);
void larp_rs_reflex_tick_end(void);
void larp_rs_reflex_frame_built(void);
void larp_rs_reflex_frame_posted(uint64_t token);
bool larp_rs_dlss_wanted(void);
void larp_rs_dlss_reset_hooked(uintptr_t request);
void larp_rs_dlss_render_thread_hooked(void);
void larp_rs_dlss_not_used(const uint8_t* why, size_t len);
void larp_rs_dlss_missing(uint32_t upscaler, const uint8_t* why, size_t len);
void larp_rs_dlss_render_frame_begins(void);
void larp_rs_dlss_resetting(void);
bool larp_rs_dlss_answers(void);
void larp_rs_dlss_render_size(int32_t width, int32_t height, int32_t out[2]);
void larp_rs_dlss_mode_picked(uint32_t picked, uint32_t answered);
/* dlss::create_context, destroy_context, query, dispatch, in that order. */
void larp_rs_dlss_ffx_functions(uintptr_t out[4]);
/* dlss::prepare (which 0), fsr::prepare (1), ffx::prepare (2): the Ok or
 * Err text, *ok saying which. */
size_t larp_rs_upscaler_prepare(uint32_t which, bool* ok, uint8_t* buf, size_t cap);
void larp_rs_cardmem_ask(bool has, uint64_t budget);
uint32_t larp_rs_cardmem_texture_drop(void);
void larp_rs_cardmem_texture_drop_placed(void);
void larp_rs_wcheap_ring_filling(bool entering);
void larp_rs_wcheap_taken_rings_making(bool entering);
void larp_rs_wcheap_object_rings_making(bool entering);
void larp_rs_wcheap_creating(uint16_t bind, uint16_t mem_flags, bool allocates, bool initial_data);
void larp_rs_wcheap_create_ended(bool ok);
void larp_rs_wcheap_borrowed_releases_seen(void);
void larp_rs_wcheap_released(uintptr_t memory, uint8_t cpu_kind);
void larp_rs_texevents_unmapped(uintptr_t at, size_t len);
void larp_rs_texevents_unlocking(bool has, uint8_t mode);
void larp_rs_heapfeed_hooked(void);
bool larp_rs_heapfeed_on(void);
void larp_rs_heapfeed_transient_pool(uintptr_t from, uintptr_t to);
void larp_rs_heapfeed_flipped(void);
int32_t larp_rs_nvprofile_command(void);

/* texevents::mips: only in a diagnostics build of the library (cargo
 * feature `diagnostics`); not linked otherwise. */
#ifdef LARP_RUST_GPU_DIAGNOSTICS
void larp_rs_texmips_asked(uintptr_t texinfo, uint8_t target, uint8_t queued, uint32_t outcome);
uint8_t larp_rs_texmips_queued(uintptr_t texinfo);
void larp_rs_texmips_eligible(uint32_t klass, uint16_t index, uintptr_t job, uint8_t target, bool force, bool passed);
void larp_rs_texmips_swapped(uintptr_t texinfo, uint8_t wanted);
void larp_rs_texmips_lowered(int64_t shortfall, int64_t delta);
void larp_rs_texmips_expiring(bool entering);
void larp_rs_texmips_released(void);
void larp_rs_texmips_record_made(void);
void larp_rs_texmips_band_set(uint8_t old, uint8_t now);
#endif

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* LARP_FFI_GPU_RUST_H */

/* What the C++ runtime takes from the Rust static library beside the GPU
 * layer's own interface (larp/ffi/gpu_rust.h; conventions as there):
 * - The frame generators' lines for the upscaler import hook
 *   (ffi/larp-gpu-ffi/src/upscale.rs).
 * - The panel in the middle of the output for the settings menu
 *   (ffi/larp-gpu-ffi/src/overlay.rs; hle/settings_menu.h).
 * Kept in step by hand.
 */
#ifndef LARP_FFI_GPU_RUST_RUNTIME_H
#define LARP_FFI_GPU_RUST_RUNTIME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- the heap (heap.rs) ---- */
/* The library's heap (ffi/larp-gpu-ffi/src/heap.rs): mimalloc, as the released program's, unless
   LARP_SYSTEM_HEAP=1 or a build without it. larp_rs_heap: 1 mimalloc, 2 the system's.
   larp_rs_alloc / larp_rs_free: std::alloc::alloc / dealloc of that heap, as the released program's
   XMemAllocDefault. `size` > 0, `align` a power of two, not zeroed; null on failure. A block is freed with
   the size and alignment it was asked with (null allowed). Any thread; usable before larp_rs_log_init. */
uint8_t larp_rs_heap(void);
void* larp_rs_alloc(size_t size, size_t align);
void larp_rs_free(void* block, size_t size, size_t align);

/* ---- upscalers (upscale.rs) ---- */

/* dlssfg::prepare: each frame generator's line, joined by '\n'. */
size_t larp_rs_dlssfg_prepare(uint8_t* buf, size_t cap);

/* ---- the settings menu's panel (overlay.rs) ---- */

/* A span of a row: len bytes of UTF-8 at text, at a column of the panel's
 * grid. tone: 0 heading, 1 text, 2 dim, 3 value, 4 fixed, 5 now, 6 later. */
typedef struct larp_rs_overlay_span_t {
  const uint8_t* text;
  size_t len;
  uint16_t column;
  uint8_t tone;
} larp_rs_overlay_span_t;
/* A row: count spans. band: 0 plain, 1 the title row, 2 the selected row,
 * 3 a rule. */
typedef struct larp_rs_overlay_row_t {
  const larp_rs_overlay_span_t* spans;
  size_t count;
  uint8_t band;
} larp_rs_overlay_row_t;
/* overlay::show: the panel in the middle of the output from the next present
 * on, in place of the one shown there. The texts are copied. */
void larp_rs_overlay_show(uint16_t columns, const larp_rs_overlay_row_t* rows, size_t count);
/* overlay::hide: no panel in the middle. */
void larp_rs_overlay_hide(void);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* LARP_FFI_GPU_RUST_RUNTIME_H */

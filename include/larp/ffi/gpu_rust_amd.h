/* What only the AMD flavor's Rust layer exports (ffi/larp-gpu-ffi/src/amd.rs, crate feature `amd-src`;
 * cmake -DLARP_RUST_SRC=amd, which also defines LARP_FLAVOR_AMD). Nothing here exists in the library of
 * another source, so every caller is under `#if defined(LARP_FLAVOR_AMD)`. */
#ifndef LARP_FFI_GPU_RUST_AMD_H
#define LARP_FFI_GPU_RUST_AMD_H

#if !defined(LARP_FLAVOR_AMD)
#error "larp/ffi/gpu_rust_amd.h: the AMD flavor only (cmake -DLARP_RUST_SRC=amd)"
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* antilag::set: AMD Radeon Anti-Lag 2 on or off (the settings' antilag2, LARP_ANTILAG2). */
void larp_rs_antilag_set(bool on);
/* antilag::tick_start: the driver's update, immediately before the title's tick reads the pad. */
void larp_rs_antilag_tick_start(void);
/* antilag::status: the option's status line, written as larp_rs_status writes one. */
size_t larp_rs_antilag_status(uint8_t* buf, size_t cap);

#ifdef __cplusplus
}
#endif

#endif

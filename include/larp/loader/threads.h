// Thread notices for title images (port of larp-loader threads.rs). The
// prepared copies have no entry point and no TLS callbacks, so the Windows
// loader tells them nothing when a thread starts or ends. Our own TLS
// callback, which Windows calls on every thread of the process whoever
// created it (title, host CRT or our runtime), passes each notice on to
// every attached image: its TLS callbacks, then a DLL's `DllMain`.
#pragma once

#include <optional>
#include <span>
#include <vector>

#include "larp/core/base.h"

namespace larp::loader {
class LoadedImage;
}

namespace larp::threads {

// `DisableThreadLibraryCalls` for a title image; nullopt if `base` is not
// one. Fails (false), as on Windows, for an image with static TLS.
[[nodiscard]] std::optional<bool> disable_thread_calls(uptr base) noexcept;

// --- for the loader (image_win.cpp) ---

// A title image was mapped (replaces an earlier one at the same base).
void mapped(const loader::LoadedImage& image) noexcept;
// Its `DLL_PROCESS_ATTACH` is done. The list keeps attach order, which is
// the Windows loader's initialisation order. The first call also registers
// the process-exit detach (after the title's own exit functions).
void attached(uptr base) noexcept;
void detached(uptr base) noexcept;
void unmapped(uptr base) noexcept;

namespace detail {

// One image of the list, for tests.
struct Row {
  uptr base;
  bool attached;  // gets thread notices
  bool quiet;     // no more `DllMain` thread notices
};
[[nodiscard]] std::vector<Row> rows();
// attached() without registering the process-exit detach.
void mark_attached(uptr base) noexcept;

// Process exit's thread walk (upstream #5543) keeps at most this many
// thread ids, and ends this many threads a round, all on the stack.
inline constexpr usize kMaxTrackedThreads = 2048;
inline constexpr usize kMaxThreadBatch = 256;

// [base, end) of an image.
struct Span {
  uptr base;
  uptr end;
  friend bool operator==(const Span&, const Span&) = default;
};
[[nodiscard]] constexpr bool in_span(uptr at, std::optional<Span> span) noexcept {
  return span && at >= span->base && at < span->end;
}
// An image's range from its headers (`SizeOfImage`); none for headers that
// are not a PE32 or PE32+ one.
[[nodiscard]] std::optional<Span> pe_image_span(uptr base, std::span<const u8> headers) noexcept;
// ntdll.dll's range in this process.
[[nodiscard]] std::optional<Span> ntdll_span() noexcept;

}  // namespace detail

}  // namespace larp::threads

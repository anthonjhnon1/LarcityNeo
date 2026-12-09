// Fills of table constant views done at the list's close, on the thread that
// records it, instead of by the submitting thread at submission. A fill the
// close does not take stays a step of the submission (port of larp-gpu
// fillclose.rs at 06c7b857).
//
// A table's constant view reads its bytes from the list's scratch memory,
// filled from title memory (draw's table_constants). A fill whose source lies
// in the transient pool, the one reservation labelled GPU execute-read
// (regions::in_execute_read), is done when the title closes the list
// (HostList::close, at the title's Close or at a cut): the GPU never writes
// that memory, so no title copy, shader or flight changes it and no step of a
// submission orders against it; its pages are reused only once the GPU passed
// the submission that released them; the title's upload functions write a
// range before they bind it; and what the title hands its callers to write is
// written by the recording context before it closes the list.
//
// host.rs (whose lists hold one) is the Rust's: its copy_mapped goes through
// FillcloseHooks. Not ported: the diagnostics-only counts, their line and the
// check of the fills at submission, and the safecopy step each fill is (it is
// read only by the diagnostics' counts).
#pragma once

#include <tuple>
#include <vector>

#include "larp/core/base.h"
#include "larp/gpu/list.h"

namespace larp::gpu::fillclose {

// host.rs's KEEP_BYTES: a list's container keeps its memory at its reset
// up to this many bytes.
inline constexpr usize kKeepBytes = usize{256} << 10;

// What fillclose takes from host.rs.
struct FillcloseHooks {
  // host::copy_mapped(dst, src, len, false): the pages of the source that are
  // there (null: nothing copied).
  void (*host_copy_mapped)(u8* dst, const u8* src, usize len) = nullptr;
};
void set_fillclose_hooks(const FillcloseHooks& hooks) noexcept;

// A list's fills held for its close.
class AtClose {
 public:
  // Whether a fill of `len` bytes from `src` (made by `from`) into `dst` (the
  // list's scratch memory) is held for the close, then held; else it stays a
  // step of the submission.
  bool hold(usize dst, usize src, usize len, list::StepFrom from);
  // The held fills, done now on this thread: at the list's close, or
  // (`closed` false) by the submission for a list that came to it without
  // one.
  void run(bool closed);
  // Whether no fill is held.
  [[nodiscard]] bool is_empty() const noexcept { return fills_.empty(); }
  // At the list's reset: emptied, its memory kept up to kKeepBytes (host.rs's
  // Reuse).
  void reuse() noexcept;
  // The held fills: (destination, source, bytes).
  [[nodiscard]] const std::vector<std::tuple<usize, usize, usize>>& fills() const noexcept { return fills_; }

 private:
  std::vector<std::tuple<usize, usize, usize>> fills_;
};

}  // namespace larp::gpu::fillclose

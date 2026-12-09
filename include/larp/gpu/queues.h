// The host's two queues (port of larp-gpu queues.rs at 06c7b857).
//
// The title has one graphics queue and four compute queues, ordered against
// each other only by its own fences. Its graphics queue's submissions run on
// host queue kGraphics, those of its compute queues on kCompute, one host
// queue for the four, in the order they are submitted. The layer's own sends
// ahead of a submission's lists go to kGraphics, whichever queue the lists
// run on; the final copies into card buffers go to the copy queue.
//
// The two queues are ordered against each other by host fence waits, each
// placed by host.rs's Host::order, only where something asks (kWhyTitle to
// kWhyFetch). Settles and the title's fence waits order the queues on the
// CPU: what they wait for has run.
//
// host.rs (every caller) is still the Rust's. Not ported: the counts by
// queue, why, send and write and their lines, which do nothing without the
// `diagnostics` feature.
#pragma once

#include <optional>
#include <string_view>

#include "larp/core/base.h"

namespace larp::gpu::queues {

// The host queue of the title's graphics queue, of the layer's own sends,
// presents and synchronous submissions.
inline constexpr usize kGraphics = 0;
// The host queue of the title's compute queues.
inline constexpr usize kCompute = 1;

// The type of host queue kCompute (D3D12_COMMAND_LIST_TYPE_DIRECT). A second
// direct queue takes the host lists as they are made (all direct) and every
// resource state the layer moves textures to; the waits between the queues
// are fence waits.
inline constexpr u32 kComputeType = 0;

// The title's queue kind (D3D12_COMMAND_LIST_TYPE: 2 compute) as the host
// queue its submissions run on.
[[nodiscard]] usize for_kind(u32 kind);
// The other host queue.
[[nodiscard]] constexpr usize other(usize queue) noexcept { return 1 - queue; }
// A host queue's name for the log.
[[nodiscard]] constexpr std::string_view name(usize queue) noexcept {
  return queue == kCompute ? "compute" : "graphics";
}

// Why a host queue was told to wait for the other: a value wait of the
// title's met by a flight's bottom-of-pipe write; a title list with a wait
// for earlier work or a texture or range both touch; the layer's sends; a
// texture read back the submission does not name; the setup; the relay's
// fetch of card copies' pieces.
inline constexpr usize kWhyTitle = 0;
inline constexpr usize kWhyShared = 1;
inline constexpr usize kWhySend = 2;
inline constexpr usize kWhyUntold = 3;
inline constexpr usize kWhySetup = 4;
inline constexpr usize kWhyFetch = 5;

// The layer's sends to the graphics queue, by kind.
inline constexpr usize kSendReadback = 0;
inline constexpr usize kSendEventTextures = 1;
inline constexpr usize kSendMipHandles = 2;
inline constexpr usize kSendObjectTextures = 3;
inline constexpr usize kSendCopies = 4;
inline constexpr usize kSendTiles = 5;

// The title's bottom-of-pipe writes, by kind, and how they were met.
inline constexpr usize kWriteValue32 = 0;
inline constexpr usize kWriteValue64 = 1;
inline constexpr usize kWriteGpuClock = 2;
inline constexpr usize kWriteSystemClock = 3;
inline constexpr usize kWriteWaited = 4;
inline constexpr usize kWriteEnded = 5;
inline constexpr usize kWriteJoined = 6;
inline constexpr usize kWriteNoList = 7;

namespace detail {
// LARP_ONE_QUEUE's value: "1" (blanks around it ignored) runs the title's
// compute queues' submissions on the graphics host queue too, to tell
// whether a fault needs the two queues.
[[nodiscard]] bool parse_one_queue(std::optional<std::string_view> value) noexcept;
}  // namespace detail

}  // namespace larp::gpu::queues

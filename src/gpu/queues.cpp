#include "larp/gpu/queues.h"

#include <cstdlib>
#include <string>

#include "larp/core/log.h"

namespace larp::gpu::queues {

namespace detail {

bool parse_one_queue(std::optional<std::string_view> value) noexcept {
  if (!value) return false;
  std::string_view v = *value;
  constexpr std::string_view space = " \t\n\r\f\v";
  const usize from = v.find_first_not_of(space);
  if (from == std::string_view::npos) return false;
  v = v.substr(from, v.find_last_not_of(space) - from + 1);
  return v == "1";
}

}  // namespace detail

namespace {

// LARP_ONE_QUEUE, read once.
bool one() {
  static const bool on = [] {
    // Read as the Rust's std::env::var: a value that is not Unicode counts as
    // not set; ASCII "1" is all that turns it on.
    const char* const raw = std::getenv("LARP_ONE_QUEUE");
    const bool set = detail::parse_one_queue(raw != nullptr ? std::optional<std::string_view>(raw) : std::nullopt);
    if (set) {
      LARP_LOG(Info, "gpu",
               "host queues: one (LARP_ONE_QUEUE=1); the title's compute queues' submissions run on the graphics host "
               "queue");
    }
    return set;
  }();
  return on;
}

}  // namespace

usize for_kind(u32 kind) { return kind == 2 && !one() ? kCompute : kGraphics; }

}  // namespace larp::gpu::queues

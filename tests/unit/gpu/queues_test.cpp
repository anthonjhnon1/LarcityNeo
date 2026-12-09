// queues.rs: its own test of LARP_ONE_QUEUE's value, and the host queue of
// each of the title's queue kinds.
#include <optional>
#include <string_view>

#include "check.h"
#include "larp/gpu/queues.h"

using namespace larp;
namespace qs = larp::gpu::queues;

#define CK(...) CHECK((__VA_ARGS__))

TEST(gpu_queues_one_queue_flag_trims_environment_whitespace) {
  CK(qs::detail::parse_one_queue(std::string_view("1")));
  CK(qs::detail::parse_one_queue(std::string_view(" 1 \r\n")));
  CK(!qs::detail::parse_one_queue(std::nullopt));
  CK(!qs::detail::parse_one_queue(std::string_view("0 ")));
  CK(!qs::detail::parse_one_queue(std::string_view("true")));
  CK(!qs::detail::parse_one_queue(std::string_view("")) && !qs::detail::parse_one_queue(std::string_view("11")));
}

TEST(gpu_queues_the_host_queue_of_each_kind) {
  // The unit tests run without LARP_ONE_QUEUE: compute on its own queue.
  CK(qs::for_kind(2) == qs::kCompute);
  CK(qs::for_kind(0) == qs::kGraphics && qs::for_kind(1) == qs::kGraphics && qs::for_kind(3) == qs::kGraphics);
  CK(qs::other(qs::kGraphics) == qs::kCompute && qs::other(qs::kCompute) == qs::kGraphics);
  CK(qs::name(qs::kCompute) == "compute" && qs::name(qs::kGraphics) == "graphics");
  static_assert(qs::kWhyFetch == 5 && qs::kSendTiles == 5 && qs::kWriteNoList == 7);
}

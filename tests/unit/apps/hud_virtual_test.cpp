#include "../../../apps/larp/hud_virtual.h"

#include <atomic>
#include <cstring>
#include <set>

#include "check.h"

using namespace larp;
using namespace larp::app::hud_virtual;

TEST(app_hud_virtual_compare_stub_encoding) {
  constexpr uptr req = 0x1122334455667788ULL;
  constexpr uptr flag = 0xAABBCCDDEEFF0011ULL;
  const auto code = detail::recreate_ui_compare_stub(req, flag);
  CHECK(code.size() == 37);
  // push rdx; push rax; mov rdx, req
  CHECK(code[0] == 0x52 && code[1] == 0x50 && code[2] == 0x48 && code[3] == 0xba);
  u64 encoded_req = 0;
  std::memcpy(&encoded_req, code.data() + 4, 8);
  CHECK(encoded_req == req);
  // mov rdx, flag
  CHECK(code[21] == 0x48 && code[22] == 0xba);
  u64 encoded_flag = 0;
  std::memcpy(&encoded_flag, code.data() + 23, 8);
  CHECK(encoded_flag == flag);
  // cmp [rdx], al; pop rdx; ret; force: pop rdx; ret
  CHECK(code[31] == 0x38 && code[32] == 0x02 && code[33] == 0x5a && code[34] == 0xc3);
  CHECK(code[35] == 0x5a && code[36] == 0xc3);
}

TEST(app_hud_virtual_references_and_live_reset_request) {
  const auto refs = detail::references();
  CHECK(refs.size() == 66);
  std::set<u32> unique(refs.begin(), refs.end());
  CHECK(unique.size() == 66);

  detail::reset_for_test();
  CHECK(!stage_address().has_value());
  CHECK(!pool_address().has_value());

  static std::pair<u32, u32> s_live_stage{0, 0};
  s_live_stage = {0, 0};
  set_callbacks(LayerCallbacks{
      .selected_virtual_size = [](std::pair<u32, u32>) -> std::optional<std::pair<u32, u32>> {
        return std::pair<u32, u32>{2560, 1440};
      },
      .enable_live = [](std::pair<u32, u32> st) { s_live_stage = st; },
      .set_active_virtual_size = nullptr,
      .ui_pool_bytes_for_layout = nullptr,
  });

  alignas(8) std::atomic<u64> stage_word{static_cast<u64>(1920) | (static_cast<u64>(1080) << 32)};
  u8 reset_byte = 0;
  detail::set_stage_address_for_test(reinterpret_cast<uptr>(&stage_word));
  CHECK(stage_address() == std::optional<uptr>{reinterpret_cast<uptr>(&stage_word)});
  CHECK(pool_address() == std::optional<uptr>{reinterpret_cast<uptr>(&stage_word) + 8});

  configure_live(0x140000000ULL, reinterpret_cast<uptr>(&reset_byte), {3440, 1440});
  CHECK(s_live_stage == (std::pair<u32, u32>{2560, 1440}));

  // Stage differs from desired (1920x1080 vs 2560x1440) -> sets reset_byte.
  frame_begins();
  CHECK(reset_byte == 1);

  // Once stage matches desired -> leaves reset_byte untouched.
  reset_byte = 0;
  stage_word.store(static_cast<u64>(2560) | (static_cast<u64>(1440) << 32),
                   std::memory_order_release);
  frame_begins();
  CHECK(reset_byte == 0);

  // Rejects non-retail hash cleanly.
  const auto bad = install(0x140000000ULL, "0000", {}, {3440, 1440});
  CHECK(!bad.has_value());

  detail::reset_for_test();
}

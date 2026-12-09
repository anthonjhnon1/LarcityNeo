// Experimental redirection of the title's shared interface dimensions
// (port of apps/larp/src/hud_virtual.rs at 06c7b857).
#include "hud_virtual.h"

#include <Zydis/Zydis.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <format>
#include <limits>
#include <string>
#include <vector>

#include "larp/core/arena.h"
#include "larp/core/log.h"
#include "larp/core/platform.h"
#include "larp/loader/callhook.h"
#include "larp/pe/image.h"

namespace larp::app::hud_virtual {
namespace {

constexpr std::array<u32, 66> kReferences = {
    0x0323910e, 0x0323911c, 0x05b6d756, 0x05b6d7bf, 0x001204ca, 0x001204e1,
    0x0020b464, 0x0020b46c, 0x0073c7c0, 0x0073c7c8, 0x00961776, 0x0096177c,
    0x00cab820, 0x00cab828, 0x0156b7a7, 0x0156b7d7, 0x017c0bfa, 0x017c0c08,
    0x01833fe3, 0x01833fed, 0x01a4b883, 0x01a4b88f, 0x01edb02d, 0x01edb046,
    0x01edc2b4, 0x01edc2bb, 0x01fb4e38, 0x01fb4e3e, 0x023402dd, 0x023402f3,
    0x025d3945, 0x025d394b, 0x025efad0, 0x025efae0, 0x02627eef, 0x02627ef5,
    0x027f6bc7, 0x027f6bcd, 0x028c0794, 0x028c07b1, 0x028edcbb, 0x028edd00,
    0x028fde4a, 0x028fde50, 0x032bcf46, 0x032bcf56, 0x032be26d, 0x032be275,
    0x03a00051, 0x03a00086, 0x03c2dd60, 0x03c2dd68, 0x04f21f00, 0x04f21f10,
    0x05b67adc, 0x05b67ae3, 0x05b67bba, 0x05b67bc1, 0x05b6d9ca, 0x05b6d9d2,
    0x05bc2a2c, 0x05bc2a32, 0x05bfa640, 0x05bfa648, 0x05efbd20, 0x05efbd28,
};

std::atomic<uptr> g_stage_address{0};
std::atomic<u8> g_recreate_ui{0};
std::atomic<uptr> g_title_base{0};
std::atomic<uptr> g_reset_request{0};
std::atomic<u64> g_output{0};
LayerCallbacks g_callbacks{};

[[nodiscard]] std::optional<std::pair<std::pair<u32, u32>, std::pair<u32, u32>>>
requested_stage() noexcept {
  if (g_callbacks.selected_virtual_size == nullptr) return std::nullopt;
  const u64 packed = g_output.load(std::memory_order_acquire);
  const std::pair<u32, u32> output{static_cast<u32>(packed), static_cast<u32>(packed >> 32)};
  const auto stage = g_callbacks.selected_virtual_size(output);
  if (!stage.has_value()) return std::nullopt;
  return std::pair<std::pair<u32, u32>, std::pair<u32, u32>>{*stage, output};
}

struct Change {
  uptr address = 0;
  std::vector<u8> before;
  std::vector<u8> after;
};

[[nodiscard]] std::expected<void, std::string> install_call_stub(uptr at,
                                                                 std::span<const u8> expected,
                                                                 std::span<const u8> stub) {
  if (expected.size() < 5) {
    return std::unexpected("call_stub expected sequence shorter than 5 bytes");
  }
  auto mem = vm::reserve_near(at, 4096);
  if (!mem) return std::unexpected("reserve_near failed for HUD compare stub");
  if (auto c = vm::commit(*mem, 4096, vm::Prot::RWX); !c) {
    vm::release(*mem);
    return std::unexpected("commit failed for HUD compare stub");
  }
  std::memcpy(*mem, stub.data(), stub.size());
  const i64 rel =
      static_cast<i64>(reinterpret_cast<uptr>(*mem)) - static_cast<i64>(at + 5);
  if (rel < std::numeric_limits<i32>::min() || rel > std::numeric_limits<i32>::max()) {
    vm::release(*mem);
    return std::unexpected("HUD compare stub out of rel32 reach");
  }
  std::vector<u8> patch(expected.size(), 0x90u);
  patch[0] = 0xE8u;  // call rel32
  const i32 rel32 = static_cast<i32>(rel);
  std::memcpy(patch.data() + 1, &rel32, sizeof(rel32));
  if (auto r = callhook::patch_bytes(at, expected, patch); !r) {
    vm::release(*mem);
    return std::unexpected("failed to patch HUD compare call site");
  }
  return {};
}

}  // namespace

namespace detail {

std::span<const u32> references() noexcept { return kReferences; }

std::vector<u8> recreate_ui_compare_stub(uptr request, uptr title_flag) {
  std::vector<u8> code;
  code.reserve(35);
  auto push_bytes = [&](std::initializer_list<u8> bs) { code.insert(code.end(), bs); };
  auto push_u64 = [&](u64 v) {
    const auto* p = reinterpret_cast<const u8*>(&v);
    code.insert(code.end(), p, p + 8);
  };
  // push rdx; push rax; mov rdx, request
  push_bytes({0x52, 0x50, 0x48, 0xba});
  push_u64(static_cast<u64>(request));
  // xor eax,eax; xchg [rdx],al; test al,al; pop rax; jnz force (+14)
  push_bytes({0x31, 0xc0, 0x86, 0x02, 0x84, 0xc0, 0x58, 0x75, 0x0e});
  // mov rdx, title_flag
  push_bytes({0x48, 0xba});
  push_u64(static_cast<u64>(title_flag));
  // cmp [rdx],al; pop rdx; ret
  push_bytes({0x38, 0x02, 0x5a, 0xc3});
  // force: pop rdx; ret (ZF = 0)
  push_bytes({0x5a, 0xc3});
  return code;
}

void reset_for_test() noexcept {
  g_stage_address.store(0, std::memory_order_release);
  g_recreate_ui.store(0, std::memory_order_release);
  g_title_base.store(0, std::memory_order_release);
  g_reset_request.store(0, std::memory_order_release);
  g_output.store(0, std::memory_order_release);
  g_callbacks = {};
}

void set_stage_address_for_test(uptr addr) noexcept {
  g_stage_address.store(addr, std::memory_order_release);
}

}  // namespace detail

void set_callbacks(const LayerCallbacks& cb) noexcept { g_callbacks = cb; }

std::optional<uptr> stage_address() noexcept {
  const uptr addr = g_stage_address.load(std::memory_order_acquire);
  return addr == 0 ? std::nullopt : std::optional<uptr>(addr);
}

std::optional<uptr> pool_address() noexcept {
  const auto addr = stage_address();
  return addr.has_value() ? std::optional<uptr>(*addr + 8) : std::nullopt;
}

void configure_live(uptr base, uptr request, std::pair<u32, u32> output) noexcept {
  const u64 packed = static_cast<u64>(output.first) | (static_cast<u64>(output.second) << 32);
  g_output.store(packed, std::memory_order_relaxed);
  g_title_base.store(base, std::memory_order_relaxed);
  g_reset_request.store(request, std::memory_order_release);
  if (const auto req = requested_stage(); req.has_value() && g_callbacks.enable_live != nullptr) {
    g_callbacks.enable_live(req->first);
  }
}

void frame_begins() noexcept {
  const uptr request = g_reset_request.load(std::memory_order_acquire);
  const auto address = stage_address();
  const auto req = requested_stage();
  if (request == 0 || !address.has_value() || !req.has_value()) return;
  const u64 desired =
      static_cast<u64>(req->first.first) | (static_cast<u64>(req->first.second) << 32);
  const auto* current = reinterpret_cast<const std::atomic<u64>*>(*address);
  if (current->load(std::memory_order_acquire) != desired) {
    *reinterpret_cast<volatile u8*>(request) = 1;
  }
}

void resetting() noexcept {
  const uptr base = g_title_base.load(std::memory_order_acquire);
  const auto address = stage_address();
  const auto req = requested_stage();
  if (base == 0 || !address.has_value() || !req.has_value()) return;
  const auto [stage, output] = *req;
  const u64 desired = static_cast<u64>(stage.first) | (static_cast<u64>(stage.second) << 32);
  auto* current = reinterpret_cast<std::atomic<u64>*>(*address);
  if (current->load(std::memory_order_acquire) == desired) return;

#ifdef _WIN32
  using SettingsFn = u8*(__stdcall*)();
  const auto get_settings = reinterpret_cast<SettingsFn>(base + 0x0504'c1b0);
  u8* settings = get_settings();
  if (settings == nullptr) return;
  std::memcpy(settings + 0x1ec, &stage.first, sizeof(u32));
  std::memcpy(settings + 0x1f0, &stage.second, sizeof(u32));
#endif

  if (g_callbacks.ui_pool_bytes_for_layout != nullptr) {
    const u32 pool_bytes = g_callbacks.ui_pool_bytes_for_layout(stage, output);
    auto* pool_word = reinterpret_cast<std::atomic<u32>*>(*pool_address());
    u32 prev = pool_word->load(std::memory_order_relaxed);
    while (prev < pool_bytes &&
           !pool_word->compare_exchange_weak(prev, pool_bytes, std::memory_order_acq_rel,
                                             std::memory_order_relaxed)) {
    }
  }
  current->store(desired, std::memory_order_release);
  if (g_callbacks.set_active_virtual_size != nullptr) {
    g_callbacks.set_active_virtual_size(stage);
  }
  g_recreate_ui.store(1, std::memory_order_release);
  LARP_LOG(Info, "app.hud_virtual", "applying stage at frame reset",
           ::larp::log_arg("width", stage.first), ::larp::log_arg("height", stage.second));
}

std::expected<void, std::string> install(uptr base, std::string_view hash,
                                         std::span<const u8> original,
                                         std::pair<u32, u32> output) {
  if (hash != detail::RETAIL_HASH) {
    return std::unexpected("virtual HUD supports the retail executable only");
  }
  if (g_callbacks.selected_virtual_size == nullptr) {
    return std::unexpected("virtual HUD callbacks not configured");
  }
  const auto stage = g_callbacks.selected_virtual_size(output);
  if (!stage.has_value()) {
    return std::unexpected("HUD dimensions exceed supported texture limits");
  }

  Arena arena(1 << 20);
  auto info = pe::ImageInfo::parse(original, arena);
  if (!info) return std::unexpected("failed to parse PE image for virtual HUD");

  auto near_mem = vm::reserve_near(base, 4096);
  if (!near_mem) return std::unexpected("reserve_near failed for virtual HUD storage");
  if (auto c = vm::commit(*near_mem, 4096, vm::Prot::RW); !c) {
    vm::release(*near_mem);
    return std::unexpected("commit failed for virtual HUD storage");
  }
  const uptr memory = reinterpret_cast<uptr>(*near_mem);
  if ((memory % alignof(std::atomic<u64>)) != 0) {
    vm::release(*near_mem);
    return std::unexpected("unaligned HUD size storage");
  }
  const u64 initial_packed =
      static_cast<u64>(stage->first) | (static_cast<u64>(stage->second) << 32);
  new (reinterpret_cast<void*>(memory)) std::atomic<u64>(initial_packed);
  new (reinterpret_cast<void*>(memory + 8)) std::atomic<u32>(0);

  ZydisDecoder decoder;
  if (!ZYAN_SUCCESS(
          ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64))) {
    return std::unexpected("failed to initialize Zydis decoder");
  }

  std::vector<Change> changes;
  changes.reserve(kReferences.size() + 1);
  for (u32 rva : kReferences) {
    const auto file_off = info->rva_to_file_offset(rva);
    if (!file_off.has_value() || static_cast<usize>(*file_off) + 15 > original.size()) {
      return std::unexpected(std::format("HUD reference {:#x} missing in executable", rva));
    }
    const u8* bytes = original.data() + *file_off;
    const uptr address = base + rva;

    ZydisDecodedInstruction insn{};
    ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT]{};
    if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, bytes, 15, &insn, ops))) {
      return std::unexpected(std::format("HUD reference {:#x} failed to decode", rva));
    }
    bool has_rip_mem = false;
    for (u8 i = 0; i < insn.operand_count; ++i) {
      if (ops[i].type == ZYDIS_OPERAND_TYPE_MEMORY && ops[i].mem.base == ZYDIS_REGISTER_RIP) {
        has_rip_mem = true;
        break;
      }
    }
    if (!has_rip_mem || insn.raw.disp.size != 32) {
      return std::unexpected(
          std::format("HUD reference {:#x} is not the expected RIP-relative instruction", rva));
    }
    const i64 target_i64 =
        static_cast<i64>(address + insn.length) + insn.raw.disp.value;
    const uptr target = static_cast<uptr>(target_i64);
    if (target != base + detail::TITLE_SIZE_RVA && target != base + detail::TITLE_SIZE_RVA + 4) {
      return std::unexpected(std::format("HUD reference {:#x} targets another field", rva));
    }
    const usize length = insn.length;
    std::vector<u8> before(bytes, bytes + length);
    if (std::memcmp(reinterpret_cast<const void*>(address), before.data(), length) != 0) {
      return std::unexpected(
          std::format("HUD reference {:#x} differs from the original", rva));
    }
    std::vector<u8> after = before;
    const uptr destination = memory + (target - (base + detail::TITLE_SIZE_RVA));
    const i64 disp =
        static_cast<i64>(destination) - static_cast<i64>(address + length);
    if (disp < std::numeric_limits<i32>::min() || disp > std::numeric_limits<i32>::max()) {
      return std::unexpected("HUD storage is outside RIP-relative reach");
    }
    const i32 disp32 = static_cast<i32>(disp);
    std::memcpy(after.data() + insn.raw.disp.offset, &disp32, sizeof(disp32));
    changes.push_back(Change{address, std::move(before), std::move(after)});
  }

  // Widen HUD rectangle comparison branch (`0x76 0x2c` -> `0xeb 0x2c`).
  {
    constexpr u32 rva = 0x032b'e289u;
    const auto file_off = info->rva_to_file_offset(rva);
    if (!file_off.has_value() || static_cast<usize>(*file_off) + 2 > original.size()) {
      return std::unexpected("HUD rectangle branch missing");
    }
    const u8* bytes = original.data() + *file_off;
    if (bytes[0] != 0x76u || bytes[1] != 0x2cu) {
      return std::unexpected("unexpected HUD rectangle branch");
    }
    const uptr address = base + rva;
    std::vector<u8> before = {0x76u, 0x2cu};
    if (std::memcmp(reinterpret_cast<const void*>(address), before.data(), 2) != 0) {
      return std::unexpected("HUD rectangle branch differs from the original");
    }
    changes.push_back(Change{address, std::move(before), {0xebu, 0x2cu}});
  }

  usize applied = 0;
  for (const Change& ch : changes) {
    if (auto r = callhook::patch_bytes(ch.address, ch.before, ch.after); !r) {
      for (usize i = applied; i > 0; --i) {
        const Change& prev = changes[i - 1];
        if (auto rb = callhook::patch_bytes(prev.address, prev.after, prev.before); !rb) {
          return std::unexpected("could not roll back an incomplete HUD patch");
        }
      }
      return std::unexpected("failed to apply HUD reference patch");
    }
    ++applied;
  }

  constexpr std::array<u8, 6> kExpectedCompare = {0x38, 0x05, 0xc5, 0x60, 0x4b, 0x08};
  const auto stub = detail::recreate_ui_compare_stub(
      reinterpret_cast<uptr>(&g_recreate_ui), base + 0x0a94'38f4);
  if (auto r = install_call_stub(base + 0x0248'd829, kExpectedCompare, stub); !r) {
    return std::unexpected(r.error());
  }

  g_stage_address.store(memory, std::memory_order_release);
  LARP_LOG(Info, "app.hud_virtual", "experimental virtual stage installed",
           ::larp::log_arg("width", stage->first), ::larp::log_arg("height", stage->second),
           ::larp::log_arg("patches", applied));
  return {};
}

}  // namespace larp::app::hud_virtual

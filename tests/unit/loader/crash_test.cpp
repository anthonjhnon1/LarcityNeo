#include <windows.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "check.h"
#include "larp/loader/crash.h"
#include "larp/loader/hooks.h"
#include "larp/loader/stacks.h"
#include "larp/loader/thunks.h"

using namespace larp;
namespace cd = larp::crash::detail;

namespace {

std::array<u8, 15> insn(std::initializer_list<u8> bytes) {
  std::array<u8, 15> out{};
  usize i = 0;
  for (const u8 b : bytes) {
    if (i < out.size()) out[i++] = b;
  }
  return out;
}

std::optional<usize> len_of(std::initializer_list<u8> bytes) {
  const std::array<u8, 15> code = insn(bytes);
  return cd::clwb_len(std::span<const u8, 15>(code));
}

std::string lower(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

}  // namespace

TEST(crash_clwb_len_forms) {
  CHECK(len_of({0x66, 0x0f, 0xae, 0x30}) == std::optional<usize>(4));        // clwb [rax]
  CHECK(len_of({0x66, 0x41, 0x0f, 0xae, 0x30}) == std::optional<usize>(5));  // clwb [r8]
  CHECK(len_of({0x66, 0x0f, 0xae, 0x70, 0x10}) == std::optional<usize>(5));  // disp8
  CHECK(len_of({0x66, 0x0f, 0xae, 0xb0, 1, 2, 3, 4}) == std::optional<usize>(8));  // disp32
  CHECK(len_of({0x66, 0x0f, 0xae, 0x34, 0x24}) == std::optional<usize>(5));  // SIB, [rsp]
  CHECK(len_of({0x66, 0x0f, 0xae, 0x34, 0x25, 1, 2, 3, 4}) == std::optional<usize>(9));  // SIB, disp32 base
  CHECK(len_of({0x66, 0x0f, 0xae, 0x35, 1, 2, 3, 4}) == std::optional<usize>(8));  // rip-relative
  CHECK(len_of({0x66, 0x0f, 0xae, 0x74, 0x24, 0x08}) == std::optional<usize>(6));  // SIB + disp8
}

TEST(crash_clwb_len_rejects_others) {
  CHECK(!len_of({0x0f, 0xae, 0x30}));              // no 66 prefix
  CHECK(!len_of({0x66, 0x0f, 0xae, 0xf0}));        // register form
  CHECK(!len_of({0x66, 0x0f, 0xae, 0x38}));        // /7: clflushopt
  CHECK(!len_of({0x66, 0x0f, 0xaf, 0x30}));        // another opcode
  CHECK(!len_of({0x0f, 0x01, 0xfc}));              // clzero
}

TEST(crash_clwb_loop_low_registers) {
  // clwb [rcx]; add rcx, 40h; cmp rcx, rdx; jbe top
  const u8 code[] = {0x66, 0x0f, 0xae, 0x31, 0x48, 0x83, 0xc1, 0x40, 0x48, 0x39, 0xd1, 0x76, 0xf3, 0x90, 0x90};
  const auto found = cd::clwb_loop(code);
  REQUIRE(found.has_value());
  CHECK(found->base == 1);
  CHECK(found->limit == 2);
  CHECK(found->len == 13);
  // Exactly the loop's bytes are enough; one fewer is not.
  CHECK(cd::clwb_loop(std::span<const u8>(code, 13)).has_value());
  CHECK(!cd::clwb_loop(std::span<const u8>(code, 12)).has_value());
  CHECK(!cd::clwb_loop(std::span<const u8>(code, 1)).has_value());
  CHECK(!cd::clwb_loop(std::span<const u8>()).has_value());
}

TEST(crash_clwb_loop_high_registers) {
  // clwb [r8]; add r8, 40h; cmp r8, r9; jbe top
  const u8 code[] = {0x66, 0x41, 0x0f, 0xae, 0x30, 0x49, 0x83, 0xc0, 0x40, 0x4d, 0x39, 0xc8, 0x76, 0xf2};
  const auto found = cd::clwb_loop(code);
  REQUIRE(found.has_value());
  CHECK(found->base == 8);
  CHECK(found->limit == 9);
  CHECK(found->len == 14);
}

TEST(crash_clwb_loop_rejects_others) {
  const u8 good[] = {0x66, 0x0f, 0xae, 0x31, 0x48, 0x83, 0xc1, 0x40, 0x48, 0x39, 0xd1, 0x76, 0xf3};
  REQUIRE(cd::clwb_loop(good).has_value());
  const auto with = [&good](usize at, u8 value) {
    std::array<u8, sizeof good> copy{};
    std::memcpy(copy.data(), good, sizeof good);
    copy[at] = value;
    return cd::clwb_loop(copy);
  };
  CHECK(!with(0, 0x67));    // not the 66 prefix
  CHECK(!with(3, 0x34));    // SIB
  CHECK(!with(3, 0x35));    // rip-relative
  CHECK(!with(3, 0x71));    // displacement
  CHECK(!with(6, 0xc2));    // add to another register
  CHECK(!with(7, 0x80));    // another step
  CHECK(!with(10, 0xc9));   // cmp rcx, rcx: limit is base
  CHECK(!with(10, 0x11));   // cmp with memory
  CHECK(!with(11, 0x72));   // jb, not jbe
  CHECK(!with(12, 0xf4));   // jumps elsewhere
}

TEST(crash_cmp_flags_values) {
  CHECK(cd::cmp_flags(1, 1) == 0x44u);                          // ZF PF
  CHECK(cd::cmp_flags(2, 1) == 0u);                             // 1: odd parity, nothing set
  CHECK(cd::cmp_flags(0, 1) == 0x95u);                          // CF PF AF SF
  CHECK(cd::cmp_flags(0x8000000000000000ull, 1) == 0x814u);     // PF AF OF
  CHECK(cd::cmp_flags(0x40, 0x80) == (0x1u | 0x4u | 0x80u));    // borrow: CF PF SF
  const u64 samples[] = {0, 1, 2, 0x3f, 0x40, 0x7fffffffffffffffull, 0x8000000000000000ull, ~0ull};
  for (const u64 a : samples) {
    for (const u64 b : samples) {
      const u32 f = cd::cmp_flags(a, b);
      CHECK((f & ~cd::kCmpFlags) == 0);
      CHECK(((f & 1) != 0) == (a < b));
      CHECK(((f & 0x40) != 0) == (a == b));
    }
  }
}

TEST(hooks_watchdog_heartbeat) {
  std::array<u8, 32> hash{};
  const u8 prefix[8] = {0xb9, 0x9f, 0x87, 0x6b, 0x74, 0xd4, 0xa7, 0x7f};
  std::memcpy(hash.data(), prefix, sizeof prefix);
  hash[8] = 0x55;  // beyond the prefix: does not matter
  const auto at = hooks::watchdog_heartbeat(0x140000000ull, hash);
  REQUIRE(at.has_value());
  CHECK(*at == 0x140000000ull + 0x71b6338);
  hash[7] = 0x7e;
  CHECK(!hooks::watchdog_heartbeat(0x140000000ull, hash).has_value());
  const std::array<u8, 32> zero{};
  CHECK(!hooks::watchdog_heartbeat(0, zero).has_value());
}

TEST(thunks_emit_bytes) {
  static thunks::ImportSite site{"xgameruntime.dll", "Nope", thunks::UnimplementedPolicy::ReturnZero};
  static thunks::ImportSite other{"kernelx.dll", "#7", thunks::UnimplementedPolicy::Trap};
  auto block = thunks::ThunkBlock::create(2);
  REQUIRE(block.has_value());
  const auto first = block->emit(site);
  REQUIRE(first.has_value());
  const auto second = block->emit(other);
  REQUIRE(second.has_value());
  CHECK(*second == *first + thunks::kThunkSize);

  std::array<u8, thunks::kThunkSize> expected;
  expected.fill(0xCC);
  expected[0] = 0x48;
  expected[1] = 0xB9;
  const u64 site_address = reinterpret_cast<uptr>(&site);
  std::memcpy(&expected[2], &site_address, 8);
  expected[10] = 0x48;
  expected[11] = 0xB8;
  const u64 handler = reinterpret_cast<uptr>(&unimplemented_import);
  std::memcpy(&expected[12], &handler, 8);
  expected[20] = 0xFF;
  expected[21] = 0xE0;
  CHECK(std::memcmp(reinterpret_cast<const void*>(*first), expected.data(), expected.size()) == 0);

  const u64 other_address = reinterpret_cast<uptr>(&other);
  std::memcpy(&expected[2], &other_address, 8);
  CHECK(std::memcmp(reinterpret_cast<const void*>(*second), expected.data(), expected.size()) == 0);

  // One page holds 128 stubs: the block fills, then refuses.
  bool filled = true;
  for (usize i = 2; i < 4096 / thunks::kThunkSize; ++i) filled = filled && block->emit(site).has_value();
  CHECK(filled);
  const auto over = block->emit(site);
  REQUIRE(!over.has_value());
  CHECK(over.error().code == thunks::Errc::Full);

  CHECK(std::move(*block).seal().has_value());
  MEMORY_BASIC_INFORMATION info{};
  REQUIRE(VirtualQuery(reinterpret_cast<LPCVOID>(*first), &info, sizeof info) != 0);
  CHECK(info.Protect == PAGE_EXECUTE_READ);
  CHECK(site.calls.load() == 0);
}

TEST(crash_locate_kernel32) {
  const HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
  REQUIRE(kernel32 != nullptr);
  const std::string where = lower(crash::locate(reinterpret_cast<uptr>(kernel32) + 0x1000));
  CHECK(where == "kernel32.dll+0x1000");
  // No module there: the bare address.
  CHECK(crash::locate(1) == "0x1");
}

TEST(crash_unwind_current_context) {
  CONTEXT context{};
  RtlCaptureContext(&context);
  const std::vector<u64> frames = crash::unwind(context);
  REQUIRE(frames.size() >= 2);
  CHECK(frames.size() <= crash::kMaxFrames);
  CHECK(frames[0] == context.Rip);
  CHECK(frames[1] != 0);
}

TEST(crash_unwind_into_respects_stack_bounds) {
  CONTEXT context{};
  RtlCaptureContext(&context);
  std::vector<u64> frames;
  frames.reserve(crash::kMaxFrames);
  // A stack range that does not hold rsp: only the instruction itself.
  crash::unwind_into(context, 0, 8, frames);
  REQUIRE(frames.size() == 1);
  CHECK(frames[0] == context.Rip);
}

// larp-loader crash.rs tests at 06c7b857.
TEST(crash_access_violation_without_two_parameters_has_no_memory_detail) {
  EXCEPTION_RECORD record{};
  record.NumberParameters = 0;
  CHECK(cd::access_violation_detail(record) == " (access violation details unavailable: 0 exception parameter(s))");
  record.NumberParameters = 1;
  CHECK(cd::access_violation_detail(record) == " (access violation details unavailable: 1 exception parameter(s))");
  record.NumberParameters = 2;
  record.ExceptionInformation[0] = 1;
  record.ExceptionInformation[1] = 0;
  CHECK(cd::access_violation_detail(record).starts_with(" (write 0x0: "));
}

TEST(crash_thrown_checks_the_throw_metadata) {
  constexpr uptr kMagic = 0x19930520;
  const uptr none[4] = {kMagic, 0, 0, 0};
  CHECK(!cd::thrown(none).has_value());

  alignas(8) u8 storage[128] = {};
  const auto put = [&](usize at, u32 v) { std::memcpy(storage + at, &v, 4); };
  const uptr base = reinterpret_cast<uptr>(storage);
  const uptr parameters[4] = {kMagic, 0, base, base};
  put(12, 32);  // ThrowInfo: the catchable type array's RVA
  put(32, 0);   // an empty array
  CHECK(!cd::thrown(parameters).has_value());
  put(32, 65);  // more types than are believable
  CHECK(!cd::thrown(parameters).has_value());

  put(32, 1);   // one catchable type
  put(36, 48);  // its RVA
  put(52, 64);  // its type descriptor's RVA
  std::memcpy(storage + 80, ".?AVexception@std@@", 20);
  // A std::exception whose object is null: the name alone.
  CHECK(cd::thrown(parameters) == std::optional<std::string>(".?AVexception@std@@"));
  // With an object: the message after the table pointer.
  const char* object[2] = {nullptr, "broken"};
  const uptr with_object[4] = {kMagic, reinterpret_cast<uptr>(object), base, base};
  CHECK(cd::thrown(with_object) == std::optional<std::string>(".?AVexception@std@@: broken"));
  // An integer.
  std::memcpy(storage + 80, ".J", 3);
  const u32 hr = 0x887a0005;
  const uptr with_int[4] = {kMagic, reinterpret_cast<uptr>(&hr), base, base};
  CHECK(cd::thrown(with_int) == std::optional<std::string>(".J = 0x887a0005"));
  // Fewer than four parameters, or another magic.
  CHECK(!cd::thrown(std::span<const uptr>(with_int, 3)).has_value());
  const uptr other[4] = {kMagic + 1, 0, base, base};
  CHECK(!cd::thrown(other).has_value());
}

TEST(crash_handler_ignores_missing_pointers) {
  CHECK(cd::handler(nullptr) == EXCEPTION_CONTINUE_SEARCH);
  EXCEPTION_RECORD record{};
  CONTEXT context{};
  EXCEPTION_POINTERS pointers{&record, nullptr};
  CHECK(cd::handler(&pointers) == EXCEPTION_CONTINUE_SEARCH);
  pointers = {nullptr, &context};
  CHECK(cd::handler(&pointers) == EXCEPTION_CONTINUE_SEARCH);
}

// The write-back loop's base wraps near the top of the address space instead
// of overflowing: clwb [rax]; add rax, 0x40; cmp rax, rdx; jbe -13.
TEST(crash_clwb_loop_does_not_overflow_near_u64_max) {
  alignas(32) u8 code[32] = {0x66, 0x0f, 0xae, 0x30, 0x48, 0x83, 0xc0, 0x40, 0x48, 0x39, 0xd0, 0x76, 0xf3};
  EXCEPTION_RECORD record{};
  record.ExceptionCode = EXCEPTION_ILLEGAL_INSTRUCTION;
  alignas(16) CONTEXT context{};
  context.Rip = reinterpret_cast<u64>(code);
  context.Rax = 0;
  context.Rdx = ~u64{0} - 63;
  EXCEPTION_POINTERS pointers{&record, &context};
  CHECK(cd::emulate_amd_only(&pointers));
  CHECK(context.Rip == reinterpret_cast<u64>(code) + 13);
  CHECK(context.Rax == 0);
}

// The walk of a copied stack gives the frames of the live walk: the copy is
// taken from rsp to the stack's base, the registers moved into it.
TEST(crash_unwind_copy_matches_the_live_walk) {
  CONTEXT context{};
  RtlCaptureContext(&context);
  ULONG_PTR low = 0, high = 0;
  GetCurrentThreadStackLimits(&low, &high);
  const usize len = std::min<usize>(high - static_cast<uptr>(context.Rsp), usize{512} << 10);
  std::vector<u8> copy(len + (usize{64} << 10), 0);
  std::memcpy(copy.data(), reinterpret_cast<const void*>(context.Rsp), len);
  std::vector<u64> live, copied;
  crash::unwind_into(context, low, high, live);
  crash::unwind_copy(context, copy, len, copied);
  REQUIRE(copied.size() >= 2);
  CHECK(copied[0] == context.Rip);
  CHECK(copied == live);
  // Nothing copied: the instruction alone.
  std::vector<u64> none;
  crash::unwind_copy(context, copy, 0, none);
  CHECK(none.size() == 1);
}

// larp-loader stacks.rs tests at 06c7b857.
TEST(stacks_parse_times) {
  using stacks::detail::kNever;
  CHECK(stacks::detail::parse_times("5,2.5") == (std::vector<u64>{2'500'000'000, 5'000'000'000}));
  CHECK(stacks::detail::parse_times("inf,1e30") == (std::vector<u64>{kNever, kNever}));
  CHECK(stacks::detail::parse_times(" 1 ,x,-3,-inf,nan") == (std::vector<u64>{0, 1'000'000'000, kNever, kNever}));
  CHECK(stacks::detail::parse_times("").empty());
}

// Upstream #5548: the crash handler reads the title's memory only where it
// is readable. A region of two pages, the first committed and the second
// only reserved, puts pointers on or across an unreadable page.
namespace {
struct TwoPages {
  u8* base = static_cast<u8*>(VirtualAlloc(nullptr, 0x2000, MEM_RESERVE, PAGE_NOACCESS));
  TwoPages() {
    if (base != nullptr) VirtualAlloc(base, 0x1000, MEM_COMMIT, PAGE_READWRITE);
  }
  ~TwoPages() {
    if (base != nullptr) VirtualFree(base, 0, MEM_RELEASE);
  }
  TwoPages(const TwoPages&) = delete;
  TwoPages& operator=(const TwoPages&) = delete;
  [[nodiscard]] uptr at(usize offset) const { return reinterpret_cast<uptr>(base) + offset; }
};
}  // namespace

TEST(crash_reads_of_title_memory_are_checked) {
  TwoPages pages;
  REQUIRE(pages.base != nullptr);
  const u64 word = 0;
  CHECK(cd::readable(reinterpret_cast<uptr>(&word), 8));
  CHECK(cd::readable(pages.at(0), 0x1000));
  CHECK(!cd::readable(pages.at(0xffc), 8));
  CHECK(!cd::readable(pages.at(0x1000), 1));
  CHECK(!cd::readable(0, 1));
  CHECK(!cd::readable(~uptr{0} - 3, 8));
  CHECK(!cd::read_u32_if_readable(pages.at(0xffe)));
  CHECK(!cd::read_uptr_if_readable(pages.at(0x1000)));

  // Strings: one at a page's very tail is read; one running into the
  // reserved page, or past max_len, is none.
  std::memcpy(pages.base + 0xffc, "abc", 4);
  CHECK(cd::read_cstr_if_readable(pages.at(0xffc), 16) == std::optional<std::string>("abc"));
  std::memset(pages.base + 0xff0, 'x', 0x10);
  CHECK(!cd::read_cstr_if_readable(pages.at(0xff0), 64));
  CHECK(!cd::read_cstr_if_readable(pages.at(0xff0), 8));

  constexpr uptr kMagic = 0x19930520;
  // An unreadable ThrowInfo: none, no fault.
  const uptr unreadable[4] = {kMagic, 0, pages.at(0x1000), pages.at(0)};
  CHECK(!cd::thrown(unreadable).has_value());

  // A valid ThrowInfo at the region's start, as in crash_thrown_checks_the_throw_metadata.
  u8* const b = pages.base;
  std::memset(b, 0, 0x200);
  const auto put = [&](usize at, u32 v) { std::memcpy(b + at, &v, 4); };
  put(12, 32);
  put(32, 1);
  put(36, 48);
  put(52, 64);
  std::memcpy(b + 80, ".?AVexception@std@@", 20);
  const uptr base = pages.at(0);
  // The object on the reserved page: the type alone.
  const uptr dangling[4] = {kMagic, pages.at(0x1000), base, base};
  CHECK(cd::thrown(dangling) == std::optional<std::string>(".?AVexception@std@@"));
  // An object whose message points at the reserved page: the type alone.
  const uptr past = pages.at(0x1000);
  std::memcpy(b + 0x108, &past, sizeof past);
  const uptr bad_message[4] = {kMagic, pages.at(0x100), base, base};
  CHECK(cd::thrown(bad_message) == std::optional<std::string>(".?AVexception@std@@"));
  // An integer throw whose value is unreadable: the type name alone.
  std::memcpy(b + 80, ".J", 3);
  CHECK(cd::thrown(dangling) == std::optional<std::string>(".J"));

  // The breakpoint report's TLS block: 0 unless the slot and the block's
  // words are readable.
  std::array<uptr, 4> tls_array{};
  CHECK(cd::title_tls_block(0, 0) == 0);
  CHECK(cd::title_tls_block(reinterpret_cast<uptr>(tls_array.data()), 1) == 0);
  tls_array[1] = pages.at(0xf00);  // +0x1d0 runs into the reserved page
  CHECK(cd::title_tls_block(reinterpret_cast<uptr>(tls_array.data()), 1) == 0);
  tls_array[1] = pages.at(0x200);
  CHECK(cd::title_tls_block(reinterpret_cast<uptr>(tls_array.data()), 1) == pages.at(0x200));
}

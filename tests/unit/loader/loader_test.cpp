// Unit tests for the loader modules that need no title: call_after,
// callhook, replay's displaced-instruction scan, the thread-notice
// bookkeeping, and load refusing a file that is no PE image.
#include "check.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <string>
#include <system_error>
#include <vector>

#include <windows.h>

#include "larp/core/base.h"
#include "larp/core/platform.h"
#include "larp/loader/after.h"
#include "larp/loader/callhook.h"
#include "larp/loader/hooks.h"
#include "larp/loader/image.h"
#include "larp/loader/replay.h"
#include "larp/loader/threads.h"
#include "larp/loader/tls_watch.h"

using namespace larp;

namespace {

u8* exec_page() {
  return static_cast<u8*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
}

void put(u8* at, std::initializer_list<u8> bytes) { std::memcpy(at, bytes.begin(), bytes.size()); }

void put64(u8* at, u64 v) { std::memcpy(at, &v, 8); }

// `sub rsp, 28h; call <page + callee_at>; add rsp, 28h; ret` at `at`.
void put_caller(u8* page, usize at, usize callee_at) {
  put(page + at, {0x48, 0x83, 0xEC, 0x28, 0xE8, 0, 0, 0, 0, 0x48, 0x83, 0xC4, 0x28, 0xC3});
  const i32 rel = static_cast<i32>(static_cast<i64>(callee_at) - static_cast<i64>(at + 9));
  std::memcpy(page + at + 5, &rel, 4);
}

using Fn1 = u64 (*)(u64);
using Fn2 = u64 (*)(u64, u64);

// ---- call_after ----

int g_step = 0;
int g_callee_step = 0;
int g_after_step = 0;
uptr g_after_first = 0;
uptr g_after_cookie = 0;

u64 after_callee(u64 x, u64 y) {
  g_callee_step = ++g_step;
  return x * 2 + y;
}

void after_hook(uptr first, uptr cookie) {
  g_after_step = ++g_step;
  g_after_first = first;
  g_after_cookie = cookie;
}

// ---- callhook ----

int g_before_calls = 0;
u64 g_before_rcx = 0;

void before_routine(callhook::Regs* regs) {
  ++g_before_calls;
  g_before_rcx = regs->rcx;
}

// Distinct effects keep these targets distinct under Release /OPT:ICF.
// Identical empty bodies may share an address, which makes the stub-cache
// test ask for the same target twice instead of testing two target keys.
void after_routine_a(u64 value, u64* result) { *result = value; }
void after_routine_b(u64 value, u64* result) { *result = value + 1; }

usize count_rows(const std::vector<threads::detail::Row>& rows, uptr base) {
  return static_cast<usize>(
      std::count_if(rows.begin(), rows.end(), [base](const threads::detail::Row& r) { return r.base == base; }));
}

const threads::detail::Row* find_row(const std::vector<threads::detail::Row>& rows, uptr base) {
  for (const threads::detail::Row& r : rows) {
    if (r.base == base) return &r;
  }
  return nullptr;
}

}  // namespace

TEST(call_after_runs_after_the_callee_returns) {
  u8* const page = exec_page();
  REQUIRE(page != nullptr);
  put_caller(page, 0, 0x20);
  // The callee: `mov rax, after_callee; jmp rax`.
  put(page + 0x20, {0x48, 0xB8});
  put64(page + 0x22, reinterpret_cast<u64>(&after_callee));
  put(page + 0x2A, {0xFF, 0xE0});
  const Fn2 caller = reinterpret_cast<Fn2>(page);

  g_step = 0;
  CHECK(caller(20, 2) == 42);
  CHECK(g_callee_step == 1);
  CHECK(g_after_step == 0);

  u8 old[5];
  std::memcpy(old, page + 4, 5);
  const auto hooked =
      after::call_after(reinterpret_cast<uptr>(page + 4), std::span<const u8, 5>(old), &after_hook, 0x1234);
  REQUIRE(hooked.has_value());

  g_step = 0;
  g_callee_step = g_after_step = 0;
  g_after_first = g_after_cookie = 0;
  // The callee gets its arguments, runs first; then ours, with the call's
  // rcx and the cookie; the caller gets the callee's rax.
  CHECK(caller(20, 2) == 42);
  CHECK(g_callee_step == 1);
  CHECK(g_after_step == 2);
  CHECK(g_after_first == 20);
  CHECK(g_after_cookie == 0x1234);

  // And again: the site stays good.
  g_step = 0;
  CHECK(caller(7, 1) == 15);
  CHECK(g_callee_step == 1);
  CHECK(g_after_step == 2);
  CHECK(g_after_first == 7);
}

TEST(callhook_is_call_to) {
  const u8 call[5] = {0xE8, 0x10, 0x00, 0x00, 0x00};
  CHECK(callhook::is_call_to(call, 0x1000, 0x1015));
  CHECK(!callhook::is_call_to(call, 0x1000, 0x1016));
  const u8 back[5] = {0xE8, 0xFB, 0xFF, 0xFF, 0xFF};  // call to itself
  CHECK(callhook::is_call_to(back, 0x2000, 0x2000));
  const u8 jump[5] = {0xE9, 0x10, 0x00, 0x00, 0x00};
  CHECK(!callhook::is_call_to(jump, 0x1000, 0x1015));
  CHECK(!callhook::is_call_to(std::span<const u8>(call, 4), 0x1000, 0x1015));
}

TEST(callhook_thunk_bytes) {
  const u8 replaced[3] = {0x90, 0x90, 0x90};
  const std::vector<u8> thunk = callhook::detail::before_thunk(0x1122334455667788ull, replaced, 0x0102030405060708ull);
  // 12 pushes, sub, 6 saves, lea, mov rax, call, 6 loads, add, 12 pops,
  // the replaced bytes, jmp [rip], the address.
  REQUIRE(thunk.size() == 12 + 7 + 36 + 8 + 10 + 2 + 36 + 7 + 12 + 3 + 6 + 8);
  CHECK(thunk[0] == 0x9C);
  CHECK(thunk[12] == 0x48 && thunk[13] == 0x81 && thunk[14] == 0xEC && thunk[15] == 0x88);
  // movdqu [rsp+0x20], xmm0 ... movdqu [rsp+0x70], xmm5
  const u8 save0[6] = {0xF3, 0x0F, 0x7F, 0x44, 0x24, 0x20};
  const u8 save5[6] = {0xF3, 0x0F, 0x7F, 0x6C, 0x24, 0x70};
  CHECK(std::memcmp(thunk.data() + 19, save0, 6) == 0);
  CHECK(std::memcmp(thunk.data() + 19 + 30, save5, 6) == 0);
  u64 before = 0;
  std::memcpy(&before, thunk.data() + 19 + 36 + 8 + 2, 8);
  CHECK(before == 0x1122334455667788ull);
  const usize tail = thunk.size() - (3 + 6 + 8);
  CHECK(thunk[tail - 1] == 0x9D);
  CHECK(std::memcmp(thunk.data() + tail, replaced, 3) == 0);
  CHECK(thunk[tail + 3] == 0xFF && thunk[tail + 4] == 0x25);
  u64 resume = 0;
  std::memcpy(&resume, thunk.data() + tail + 9, 8);
  CHECK(resume == 0x0102030405060708ull);

  const std::vector<u8> stub = callhook::detail::after_code(0xAABBCCDDEEFF0011ull);
  REQUIRE(stub.size() == 9 + 6 + 8 + 10 + 2 + 6 + 6);
  CHECK(stub[0] == 0x48 && stub[4] == 0x50);
  u64 after = 0;
  std::memcpy(&after, stub.data() + 9 + 6 + 8 + 2, 8);
  CHECK(after == 0xAABBCCDDEEFF0011ull);
  CHECK(stub.back() == 0xC3);
}

TEST(callhook_redirects_a_call_and_hooks_an_entry) {
  u8* const page = exec_page();
  REQUIRE(page != nullptr);
  put_caller(page, 0, 0x20);
  put(page + 0x20, {0x48, 0x8D, 0x41, 0x01, 0xC3});        // lea rax, [rcx+1]; ret
  put(page + 0x40, {0x48, 0x8D, 0x41, 0x02, 0x90, 0xC3});  // lea rax, [rcx+2]; nop; ret
  const uptr site = reinterpret_cast<uptr>(page + 4);
  const uptr callee = reinterpret_cast<uptr>(page + 0x20);
  const Fn1 caller = reinterpret_cast<Fn1>(page);
  CHECK(caller(41) == 42);

  // Not a call to that target: refused, nothing changed.
  u8 was[5];
  std::memcpy(was, page + 4, 5);
  CHECK(!callhook::redirect_call(site, callee + 1, &before_routine));
  CHECK(std::memcmp(was, page + 4, 5) == 0);

  g_before_calls = 0;
  g_before_rcx = 0;
  REQUIRE(callhook::redirect_call(site, callee, &before_routine).has_value());
  CHECK(page[4] == 0xE8);
  CHECK(caller(41) == 42);
  CHECK(g_before_calls == 1);
  CHECK(g_before_rcx == 41);
  // The site no longer calls the callee itself.
  CHECK(!callhook::redirect_call(site, callee, &before_routine));

  // Entry hook.
  const uptr entry = reinterpret_cast<uptr>(page + 0x40);
  const Fn1 hooked = reinterpret_cast<Fn1>(page + 0x40);
  const u8 prologue[5] = {0x48, 0x8D, 0x41, 0x02, 0x90};
  const u8 other[5] = {0x48, 0x8D, 0x41, 0x03, 0x90};
  CHECK(!callhook::hook_entry(entry, std::span<const u8>(prologue, 4), &before_routine));
  CHECK(!callhook::hook_entry(entry, other, &before_routine));
  CHECK(page[0x40] == 0x48);
  REQUIRE(callhook::hook_entry(entry, prologue, &before_routine).has_value());
  CHECK(page[0x40] == 0xE9);
  g_before_calls = 0;
  CHECK(hooked(10) == 12);
  CHECK(g_before_calls == 1);
  CHECK(g_before_rcx == 10);
}

TEST(callhook_patch_bytes_checks_first) {
  u8* const page = exec_page();
  REQUIRE(page != nullptr);
  put(page, {0x31, 0xC0, 0xC3});  // xor eax, eax; ret
  const u8 expected[2] = {0x31, 0xC0};
  const u8 wrong[2] = {0x33, 0xC0};
  const u8 fresh[2] = {0x90, 0x90};
  CHECK(!callhook::patch_bytes(reinterpret_cast<uptr>(page), wrong, fresh));
  CHECK(page[0] == 0x31 && page[1] == 0xC0);
  CHECK(callhook::patch_bytes(reinterpret_cast<uptr>(page), expected, fresh).has_value());
  CHECK(page[0] == 0x90 && page[1] == 0x90 && page[2] == 0xC3);
}

TEST(callhook_after_stub_is_made_once) {
  const auto a = callhook::after_stub(&after_routine_a);
  const auto again = callhook::after_stub(&after_routine_a);
  const auto b = callhook::after_stub(&after_routine_b);
  REQUIRE(a.has_value() && again.has_value() && b.has_value());
  CHECK(*a == *again);
  CHECK(*a != *b);
  const std::vector<u8> code = callhook::detail::after_code(reinterpret_cast<uptr>(&after_routine_a));
  CHECK(std::memcmp(reinterpret_cast<const void*>(*a), code.data(), code.size()) == 0);
}

TEST(replay_displaced_whole_instructions) {
  // mov [rsp+8], rbx; push rdi; sub rsp, 20h; ret
  const u8 code[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0xC3};
  const auto found = replay::detail::displaced(code, 0x140001000);
  REQUIRE(found.has_value());
  CHECK(found->bytes.size() == 5);
  CHECK(std::memcmp(found->bytes.data(), code, 5) == 0);
  CHECK(found->relative.empty());

  // push rbx; sub rsp, 20h; ret: the first two make six bytes.
  const u8 six[] = {0x53, 0x48, 0x83, 0xEC, 0x20, 0x90, 0xC3};
  const auto two = replay::detail::displaced(six, 0x140001000);
  REQUIRE(two.has_value());
  CHECK(two->bytes.size() == 5);
}

TEST(replay_displaced_relative_fields) {
  // mov rax, [rip+10h]; ret
  const u8 load[] = {0x48, 0x8B, 0x05, 0x10, 0x00, 0x00, 0x00, 0xC3};
  const auto a = replay::detail::displaced(load, 0x140001000);
  REQUIRE(a.has_value());
  CHECK(a->bytes.size() == 7);
  REQUIRE(a->relative.size() == 1);
  CHECK(a->relative[0] == 3);

  // call +100h; ret
  const u8 call[] = {0xE8, 0x00, 0x01, 0x00, 0x00, 0xC3};
  const auto b = replay::detail::displaced(call, 0x140001000);
  REQUIRE(b.has_value());
  CHECK(b->bytes.size() == 5);
  REQUIRE(b->relative.size() == 1);
  CHECK(b->relative[0] == 1);

  // push rbx; cmp dword ptr [rip+20h], 0; ret: the field is not last.
  const u8 cmp[] = {0x53, 0x83, 0x3D, 0x20, 0x00, 0x00, 0x00, 0x00, 0xC3};
  const auto c = replay::detail::displaced(cmp, 0x140001000);
  REQUIRE(c.has_value());
  CHECK(c->bytes.size() == 8);
  REQUIRE(c->relative.size() == 1);
  CHECK(c->relative[0] == 3);
}

TEST(replay_displaced_refuses_branches) {
  // jmp +5 among the first five bytes.
  const u8 jump[] = {0xEB, 0x05, 0x90, 0x90, 0x90, 0x90, 0x90, 0xC3};
  CHECK(!replay::detail::displaced(jump, 0x140001000).has_value());
  // ret among them.
  const u8 ret[] = {0x90, 0xC3, 0x90, 0x90, 0x90, 0x90};
  CHECK(!replay::detail::displaced(ret, 0x140001000).has_value());
  // An indirect call among them.
  const u8 indirect[] = {0xFF, 0x15, 0x00, 0x00, 0x00, 0x00, 0xC3};
  CHECK(!replay::detail::displaced(indirect, 0x140001000).has_value());
  // Too short to hold five bytes of instructions.
  const u8 tiny[] = {0x90, 0x90, 0x90};
  CHECK(!replay::detail::displaced(tiny, 0x140001000).has_value());

  // sub rsp, 28h; nop; jmp <back to offset 4>; ret: branched into.
  const u8 into[] = {0x48, 0x83, 0xEC, 0x28, 0x90, 0xEB, 0xFD, 0xC3};
  CHECK(!replay::detail::displaced(into, 0x140001000).has_value());
  // The same with a conditional branch.
  const u8 cond[] = {0x48, 0x83, 0xEC, 0x28, 0x90, 0x74, 0xFD, 0xC3};
  CHECK(!replay::detail::displaced(cond, 0x140001000).has_value());
  // A jump to the function's start is to no displaced instruction's middle.
  const u8 start[] = {0x48, 0x83, 0xEC, 0x28, 0x90, 0xEB, 0xF9, 0xC3};
  CHECK(replay::detail::displaced(start, 0x140001000).has_value());
  // And one to just behind the displaced bytes is fine too.
  const u8 behind[] = {0x48, 0x83, 0xEC, 0x28, 0x90, 0x90, 0xEB, 0xFD, 0xC3};
  CHECK(replay::detail::displaced(behind, 0x140001000).has_value());
}

TEST(replay_settings_and_empty_install) {
  static_assert(replay::kMaxAdded == 16);
  CHECK(replay::replayed() == 0);
  u8 many[40];
  std::memset(many, 3, sizeof many);
  replay::replay_for(many);  // no more than kMaxAdded are taken
  replay::replay_for({});
  replay::replay_dirty({0, 0, 0});
  CHECK(replay::replay_install({}).empty());
  CHECK(replay::replayed() == 0);
}

TEST(threads_registration_bookkeeping) {
  const uptr a = 0x7A0000;
  const uptr b = 0x7B0000;
  const uptr c = 0x7C0000;
  pe::ImageInfo plain{};
  pe::ImageInfo with_tls{};
  with_tls.tls = pe::Tls{};
  const auto image_a = loader::LoadedImage::adopt(reinterpret_cast<void*>(a), Path(), plain);
  const auto image_b = loader::LoadedImage::adopt(reinterpret_cast<void*>(b), Path(), with_tls);
  CHECK(image_a.base() == a);

  CHECK(!threads::disable_thread_calls(a).has_value());
  threads::mapped(image_a);
  threads::mapped(image_b);
  {
    const auto rows = threads::detail::rows();
    const auto* ra = find_row(rows, a);
    const auto* rb = find_row(rows, b);
    REQUIRE(ra != nullptr && rb != nullptr);
    CHECK(ra < rb);  // load order
    CHECK(!ra->attached && !ra->quiet);
    CHECK(!rb->attached && !rb->quiet);
  }

  // Attaching moves an image behind the others: the list keeps attach order.
  threads::detail::mark_attached(a);
  {
    const auto rows = threads::detail::rows();
    const auto* ra = find_row(rows, a);
    const auto* rb = find_row(rows, b);
    REQUIRE(ra != nullptr && rb != nullptr);
    CHECK(rb < ra);
    CHECK(ra->attached);
    CHECK(!rb->attached);
  }
  threads::detail::mark_attached(c);  // not mapped: nothing happens
  CHECK(count_rows(threads::detail::rows(), c) == 0);

  // DisableThreadLibraryCalls: fine without static TLS, refused with it,
  // unknown for an image that is not ours.
  const auto quiet_a = threads::disable_thread_calls(a);
  const auto quiet_b = threads::disable_thread_calls(b);
  REQUIRE(quiet_a.has_value() && quiet_b.has_value());
  CHECK(*quiet_a);
  CHECK(!*quiet_b);
  CHECK(!threads::disable_thread_calls(c).has_value());
  {
    const auto rows = threads::detail::rows();
    const auto* ra = find_row(rows, a);
    const auto* rb = find_row(rows, b);
    REQUIRE(ra != nullptr && rb != nullptr);
    CHECK(ra->quiet);
    CHECK(!rb->quiet);
  }

  threads::detached(a);
  {
    const auto rows = threads::detail::rows();
    const auto* ra = find_row(rows, a);
    REQUIRE(ra != nullptr);
    CHECK(!ra->attached);
  }

  // Mapping again at the same base replaces the old entry.
  threads::detail::mark_attached(a);
  threads::mapped(image_a);
  {
    const auto rows = threads::detail::rows();
    CHECK(count_rows(rows, a) == 1);
    const auto* ra = find_row(rows, a);
    REQUIRE(ra != nullptr);
    CHECK(!ra->attached && !ra->quiet);
  }

  threads::unmapped(a);
  threads::unmapped(b);
  CHECK(count_rows(threads::detail::rows(), a) == 0);
  CHECK(count_rows(threads::detail::rows(), b) == 0);
}

TEST(load_refuses_a_file_that_is_no_pe) {
  SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
  std::error_code ec;
  const Path root = std::filesystem::current_path(ec) /
                    Path(L"larp-loader-test-" + std::to_wstring(GetCurrentProcessId()));
  REQUIRE(!ec);
  const Path title_dir = root / L"title";
  const Path cache_dir = root / L"cache";
  std::filesystem::create_directories(title_dir, ec);
  REQUIRE(!ec);

  const std::vector<u8> junk(96, u8{0x21});

  // The prepared copy is no image: the Windows loader refuses it.
  loader::PreparedImage prepared{};
  prepared.bytes = junk;
  const auto loaded = loader::load(prepared, cache_dir);
  CHECK(!loaded.has_value());

  // A title DLL that is no image is refused when it is prepared.
  REQUIRE(write_file_atomic(title_dir / L"notpe.dll", junk).has_value());
  const loader::Wanted all = [](std::string_view) { return true; };
  const loader::Wanted none = [](std::string_view) { return false; };
  const auto bad = loader::load_title_dll("NotPE.dll", title_dir, cache_dir, all);
  CHECK(!bad.has_value());
  // Not wanted, or not there: nothing is mapped, and that is no error.
  const auto refused = loader::load_title_dll("NotPE.dll", title_dir, cache_dir, none);
  CHECK(refused.has_value() && refused->empty());
  const auto absent = loader::load_title_dll("absent.dll", title_dir, cache_dir, all);
  CHECK(absent.has_value() && absent->empty());

  std::filesystem::remove_all(root, ec);
}

TEST(tls_watch_counts_without_a_watch) {
  // Nothing was installed in this process; without LARP_DIAGNOSTICS nothing
  // ever is.
  tls_watch::arm_this_thread();
  const tls_watch::TlsWatchCounts c = tls_watch::tls_watch_counts();
  CHECK(c.threads_armed == 0);
  CHECK(c.threads_not_set == 0);
  CHECK(c.threads_not_firing == 0);
  CHECK(c.hits == 0);
  CHECK(c.small_hits == 0);
  CHECK(tls_watch::at_assertion(0) == "  TLS write watch: not installed");
}

// larp-loader windows.rs at 06c7b857: pointer slots and code addresses of an
// image, checked against its sections before a hook uses them.
TEST(loader_slots_are_checked_against_the_sections) {
  u8* const mem = static_cast<u8*>(VirtualAlloc(nullptr, 0x3000, MEM_COMMIT | MEM_RESERVE, PAGE_READONLY));
  REQUIRE(mem != nullptr);
  const pe::Section sections[] = {
      {".text", 0x1000, 0x1000, 0, 0, 0x6000'0020},  // code, execute, read
      {".data", 0x2000, 0x0ff0, 0, 0, 0xC000'0040},  // data, read, write
  };
  pe::ImageInfo info{};
  info.size_of_image = 0x3000;
  info.sections = sections;
  const auto image = loader::LoadedImage::adopt(mem, Path(), info);
  using Kind = loader::SlotError::Kind;

  const auto code = image.code_address(0x1234);
  REQUIRE(code.has_value());
  CHECK(*code == image.base() + 0x1234);
  CHECK(image.code_address(0x2000).error() == (loader::SlotError{Kind::NotCode, 0x2000}));
  CHECK(image.code_address(0x800).error() == (loader::SlotError{Kind::NotCode, 0x800}));  // the headers
  CHECK(image.code_address(0x3000).error() == (loader::SlotError{Kind::OutsideImage, 0x3000}));

  // The page is read-only: write_pointer makes it writable and restores it.
  REQUIRE(image.write_pointer(0x2008, 0x1122'3344'5566'7788).has_value());
  const auto read = image.read_pointer(0x2008);
  REQUIRE(read.has_value());
  CHECK(*read == 0x1122'3344'5566'7788);
  MEMORY_BASIC_INFORMATION mbi{};
  VirtualQuery(mem + 0x2008, &mbi, sizeof mbi);
  CHECK(mbi.Protect == PAGE_READONLY);

  CHECK(image.read_pointer(0x2004).error() == (loader::SlotError{Kind::Misaligned, 0x2004}));
  CHECK(image.read_pointer(0x1008).error() == (loader::SlotError{Kind::NotData, 0x1008}));
  CHECK(image.read_pointer(0x2ff0).error() == (loader::SlotError{Kind::NotData, 0x2ff0}));  // past the section
  CHECK(image.read_pointer(0x2ff8).error() == (loader::SlotError{Kind::NotData, 0x2ff8}));
  CHECK(image.write_pointer(0x3000, 1).error() == (loader::SlotError{Kind::OutsideImage, 0x3000}));
  CHECK(image.read_pointer(0xFFFF'FFF8).error() == (loader::SlotError{Kind::OutsideImage, 0xFFFF'FFF8}));
  CHECK((loader::SlotError{Kind::Misaligned, 0x2004}).text() == "the pointer slot at 0x2004 is not 8-byte aligned");
  CHECK((loader::SlotError{Kind::OutsideImage, 0x3000}).text() == "0x3000 is outside the image");
  VirtualFree(mem, 0, MEM_RELEASE);
}

// larp-loader hooks.rs at 06c7b857: the watchdog's quit flag is given only
// for the known build and only when the watchdog's trap is where it was found.
TEST(loader_watchdog_quit_flag_needs_the_build_and_the_trap) {
  constexpr usize kTrap = 0x23cf683, kQuit = 0x71b6340, kHeartbeat = 0x71b6338;
  u8* const mem = static_cast<u8*>(VirtualAlloc(nullptr, kTrap + 0x2000, MEM_RESERVE, PAGE_NOACCESS));
  REQUIRE(mem != nullptr);
  u8* const page = mem + (kTrap & ~usize{0xfff});
  REQUIRE(VirtualAlloc(page, 0x2000, MEM_COMMIT, PAGE_READWRITE) != nullptr);
  const uptr base = reinterpret_cast<uptr>(mem);
  std::array<u8, 32> hash{0xb9, 0x9f, 0x87, 0x6b, 0x74, 0xd4, 0xa7, 0x7f, 1, 2, 3};
  CHECK(hooks::watchdog_heartbeat(base, hash) == std::optional<uptr>(base + kHeartbeat));
  CHECK(!hooks::watchdog_quit_flag(base, hash).has_value());  // no trap there
  const u8 trap[11] = {0xc7, 0x04, 0x25, 0x00, 0x00, 0x00, 0x00, 0x21, 0xd4, 0x8b, 0x4d};
  std::memcpy(mem + kTrap, trap, sizeof trap);
  CHECK(hooks::watchdog_quit_flag(base, hash) == std::optional<uptr>(base + kQuit));
  hash[7] ^= 1;
  CHECK(!hooks::watchdog_quit_flag(base, hash).has_value());
  CHECK(!hooks::watchdog_heartbeat(base, hash).has_value());
  VirtualFree(mem, 0, MEM_RELEASE);
}

// larp-loader replay.rs test at 06c7b857: the passes of a call count from the
// number of added slots its begin took, whatever is added meanwhile.
TEST(replay_passes_use_the_count_captured_by_begin) {
  const u8 two[2] = {1, 2};
  const u8 four[4] = {1, 2, 3, 4};
  replay::replay_for(two);
  const usize captured = replay::detail::snapshot_added_count();
  replay::replay_for(four);
  CHECK(captured == 2);
  CHECK(replay::detail::replay_slot(2) == std::optional<usize>(0));
  CHECK(replay::detail::replay_slot(1) == std::optional<usize>(1));
  CHECK(replay::detail::replay_slot(0) == std::optional<usize>(2));
  CHECK(!replay::detail::replay_slot(3).has_value());
  replay::replay_for({});
  CHECK(replay::detail::snapshot_added_count() == 0);
}

// Upstream #5543 (threads.rs `pe_image_span_parses_pe32_and_pe32_plus_and_rejects_malformed`,
// `ntdll_span_covers_ntdll_exports_and_excludes_exe_code`): process exit's
// thread walk finds ntdll's range from its headers, before any thread ends.
namespace {
std::array<u8, 256> synthetic_pe(u16 magic, u32 size_of_image) {
  std::array<u8, 256> b{};
  const auto put = [&](usize at, u32 v, usize n) {
    for (usize i = 0; i < n; ++i) b[at + i] = static_cast<u8>((v >> (8 * i)) & 0xff);
  };
  put(0, 0x5A4D, 2);
  put(0x3C, 0x40, 4);
  put(0x40, 0x4550, 4);
  put(0x40 + 24, magic, 2);
  put(0x40 + 24 + 56, size_of_image, 4);
  return b;
}
}  // namespace

TEST(threads_exit_walk_finds_image_ranges_from_headers) {
  using threads::detail::pe_image_span;
  using threads::detail::Span;
  const auto pe64 = synthetic_pe(0x20B, 0x20'0000);
  CHECK(pe_image_span(0x7ff8'0000'0000, pe64) == std::optional<Span>(Span{0x7ff8'0000'0000, 0x7ff8'0020'0000}));
  const auto pe32 = synthetic_pe(0x10B, 0x10'0000);
  CHECK(pe_image_span(0x1000'0000, pe32) == std::optional<Span>(Span{0x1000'0000, 0x1010'0000}));
  auto bad_mz = pe64;
  bad_mz[0] = 0;
  CHECK(!pe_image_span(0x1000, bad_mz));
  auto bad_pe = pe64;
  bad_pe[0x40] = 0;
  CHECK(!pe_image_span(0x1000, bad_pe));
  CHECK(!pe_image_span(0x1000, synthetic_pe(0x9999, 0x1000)));
  CHECK(!pe_image_span(0x1000, synthetic_pe(0x20B, 0)));
  CHECK(!pe_image_span(~uptr{0} - 0x100, pe64));
  CHECK(!pe_image_span(0x1000, std::span<const u8>(pe64).first(32)));

  const auto ntdll = threads::detail::ntdll_span();
  REQUIRE(ntdll.has_value());
  const HMODULE module = GetModuleHandleA("ntdll.dll");
  CHECK(ntdll->base == reinterpret_cast<uptr>(module));
  CHECK(ntdll->end > ntdll->base);
  const auto proc = reinterpret_cast<uptr>(GetProcAddress(module, "NtQueryInformationThread"));
  CHECK(threads::detail::in_span(proc, ntdll));
  CHECK(!threads::detail::in_span(reinterpret_cast<uptr>(&synthetic_pe), ntdll));
  CHECK(!threads::detail::in_span(ntdll->end, ntdll));
}

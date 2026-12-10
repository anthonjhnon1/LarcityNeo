// console_insn's Windows half: emulate() on the faulting thread's CONTEXT.
// Port of larp-loader/src/console_insn.rs (emulate, apply, zero, gpr,
// writable_end, next_page_readable, jump_over).
#include <windows.h>

#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <tuple>
#include <cstring>

#include "larp/core/log.h"
#include "larp/loader/console_insn.h"
#include "larp/loader/crash_report.h"

namespace larp::console_insn {
namespace {

constexpr u32 kRegionUses = 4096;  // answers a remembered region gives
constexpr u64 kCallerReads = 15;   // the caller tells a clwb from this much page
constexpr u64 kReportFrom = u64{1} << 16;

// Writable regions Windows named, remembered by a thread.
struct Regions {
  struct Slot {
    u64 start = 0, end = 0;
    u32 uses = 0;  // 0: empty
  };
  Slot slots[4];
  usize next = 0;

  bool find(u64 at, u64& end) noexcept {
    for (auto& s : slots) {
      if (s.uses > 0 && s.start <= at && at < s.end) {
        --s.uses;
        end = s.end;
        return true;
      }
    }
    return false;
  }
  void remember(u64 start, u64 end) noexcept {
    usize i = next % 4;
    for (usize k = 0; k < 4; ++k) {
      if (slots[k].uses == 0) {
        i = k;
        break;
      }
    }
    slots[i] = Slot{start, end, kRegionUses};
    next = (i + 1) % 4;
  }
};

// Answers about the page after an instruction's: its address and readability.
struct Answers {
  struct Slot {
    bool used = false;
    u64 at = 0;
    bool readable = false;
  };
  Slot slots[4];
  usize next = 0;

  bool get(u64 at, bool& readable) const noexcept {
    for (const auto& s : slots) {
      if (s.used && s.at == at) {
        readable = s.readable;
        return true;
      }
    }
    return false;
  }
  void put(u64 at, bool readable) noexcept {
    const usize i = next % 4;
    slots[i] = Slot{true, at, readable};
    next = (i + 1) % 4;
  }
};

thread_local Regions t_regions;
thread_local Answers t_answers;

std::atomic<u64> g_emulated{0}, g_queries{0}, g_zeroed{0};
std::atomic<u32> g_logged{0};
std::atomic<bool> g_replacing{false};

bool query(u64 at, MEMORY_BASIC_INFORMATION& info) noexcept {
  g_queries.fetch_add(1, std::memory_order_relaxed);
  std::memset(&info, 0, sizeof info);
  return VirtualQuery(reinterpret_cast<const void*>(at), &info, sizeof info) != 0;
}

// The end of the writable region holding `at`, or false if it may not be
// written: committed, read-write or execute-read-write (caching modifiers
// aside; a guard page is not).
bool writable_end(u64 at, u64& end) noexcept {
  if (t_regions.find(at, end)) return true;
  MEMORY_BASIC_INFORMATION info;
  if (!query(at, info)) return false;
  const DWORD protect = info.Protect & ~static_cast<DWORD>(PAGE_NOCACHE | PAGE_WRITECOMBINE);
  if (info.State != MEM_COMMIT || (protect != PAGE_READWRITE && protect != PAGE_EXECUTE_READWRITE)) return false;
  const u64 start = reinterpret_cast<u64>(info.BaseAddress);
  const u64 size = info.RegionSize;
  end = start > ~u64{0} - size ? ~u64{0} : start + size;
  t_regions.remember(start, end);
  return true;
}

bool next_page_readable(u64 rip) noexcept {
  bool readable = false;
  if (t_answers.get(rip, readable)) return readable;
  const u64 page = (rip & ~(kPage - 1)) + kPage;
  MEMORY_BASIC_INFORMATION info;
  if (query(page, info)) {
    const DWORD p = info.Protect & 0xff;
    readable = info.State == MEM_COMMIT && (info.Protect & PAGE_GUARD) == 0 &&
               (p == PAGE_READONLY || p == PAGE_READWRITE || p == PAGE_WRITECOPY || p == PAGE_EXECUTE_READ ||
                p == PAGE_EXECUTE_READWRITE || p == PAGE_EXECUTE_WRITECOPY);
  }
  t_answers.put(rip, readable);
  return readable;
}

u64* gpr(CONTEXT& c, usize n) noexcept {
  switch (n) {
    case 0: return &c.Rax;
    case 1: return &c.Rcx;
    case 2: return &c.Rdx;
    case 3: return &c.Rbx;
    case 4: return &c.Rsp;
    case 5: return &c.Rbp;
    case 6: return &c.Rsi;
    case 7: return &c.Rdi;
    case 8: return &c.R8;
    case 9: return &c.R9;
    case 10: return &c.R10;
    case 11: return &c.R11;
    case 12: return &c.R12;
    case 13: return &c.R13;
    case 14: return &c.R14;
    case 15: return &c.R15;
    default: return nullptr;
  }
}

// A short jump to the next instruction over the first two bytes of the
// `len`-byte instruction at `at`, stored atomically inside one aligned
// 8-byte word, one thread at a time. False where that cannot be had.
bool jump_over(u64 at, usize len) noexcept {
  const u64 word = at & ~u64{7};
  const u64 shift = 8 * (at - word);
  if (len < 2 || len - 2 > 127) return false;
  const u8 displacement = static_cast<u8>(len - 2);
  if (shift > 48) return false;
  if (g_replacing.exchange(true, std::memory_order_acquire)) return false;
  const u64 jump = (u64{0xEB} | (u64{displacement} << 8)) << shift;
  const u64 mask = u64{0xFFFF} << shift;
  DWORD old = 0;
  void* const p = reinterpret_cast<void*>(word);
  const bool writable = VirtualProtect(p, 8, PAGE_EXECUTE_READWRITE, &old) != 0;
  if (writable) {
    std::atomic_ref<u64> cell(*static_cast<u64*>(p));
    u64 v = cell.load(std::memory_order_relaxed);
    while (!cell.compare_exchange_weak(v, (v & ~mask) | jump, std::memory_order_relaxed)) {
    }
    VirtualProtect(p, 8, old, &old);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(at), 2);
  }
  g_replacing.store(false, std::memory_order_release);
  return writable;
}

// LarpCity Neo: monitorx/mwaitx rewritten in place where they fault (upstream larp #4581,
// 11b82f72 + 3d84911a + a02c3003). On a processor without them (Intel) every turn of the title's
// spin-wait loops raised an exception that was emulated, about 30,000 a second in upstream's run.
// The first fault at a plain 3-byte site in the title's code rewrites it: monitorx becomes
// `nop dword [rax]`, mwaitx `pause; nop` (mwaitx may return at any time, so its callers loop on
// their condition; a pause spins where the emulation yielded). One compare-exchange of the
// aligned 8 bytes that hold it, under jump_over's one-at-a-time guard; a site across 8 bytes
// (upstream takes 16 with cmpxchg16b) or outside the title's code stays emulated. Each site is
// tried once. Opt-in, `LARP_NEO_PATCH_WAITS=1`, until its in-game gate; upstream's own switch is
// `LARP_PATCH_WAITS`, on by default.
constexpr u8 kMonitorx[3] = {0x0F, 0x01, 0xFA};
constexpr u8 kMwaitx[3] = {0x0F, 0x01, 0xFB};
constexpr u8 kMonitorxPatched[3] = {0x0F, 0x1F, 0x00};
constexpr u8 kMwaitxPatched[3] = {0xF3, 0x90, 0x90};
constexpr usize kWaitSites = 64;

// Sites tried: the address shifted left one, its low bit whether it was rewritten; 0 is empty.
std::atomic<u64> g_wait_sites[kWaitSites];
std::atomic<u64> g_waits_patched{0}, g_waits_refused{0}, g_waits_full{0};

bool patching_waits() noexcept {
  static const bool on = [] {
    int regs[4] = {};
    __cpuid(regs, static_cast<int>(0x80000000u));
    bool has = false;
    if (static_cast<u32>(regs[0]) >= 0x80000001u) {
      __cpuid(regs, static_cast<int>(0x80000001u));
      has = (static_cast<u32>(regs[2]) & (1u << 29)) != 0;  // ECX bit 29: MONITORX
    }
    if (has) return false;
    // `1` or `on`, trimmed (cmd's `set NAME=1 ` keeps the space), as the other Neo switches.
    const char* v = std::getenv("LARP_NEO_PATCH_WAITS");
    char word[8] = {};
    usize n = 0;
    for (; v != nullptr && *v != '\0' && n < sizeof word - 1; ++v)
      if (*v != ' ' && *v != '\t' && *v != '\r' && *v != '\n') word[n++] = *v;
    const bool asked = std::strcmp(word, "1") == 0 || _stricmp(word, "on") == 0;
    LARP_LOG(Info, "loader",
             asked ? "console instructions: monitorx/mwaitx rewritten in place where they fault (LARP_NEO_PATCH_WAITS)"
                   : "console instructions: monitorx/mwaitx emulated at every execution (LARP_NEO_PATCH_WAITS=1 "
                     "rewrites them in place)");
    return asked;
  }();
  return on;
}

// Whether the site was tried, and if so whether it was rewritten.
bool wait_site(u64 at, bool& patched) noexcept {
  for (const auto& s : g_wait_sites) {
    const u64 v = s.load(std::memory_order_acquire);
    if (v == 0) return false;
    if ((v >> 1) == at) {
      patched = (v & 1) != 0;
      return true;
    }
  }
  return false;
}

bool wait_sites_full() noexcept { return g_wait_sites[kWaitSites - 1].load(std::memory_order_acquire) != 0; }

void remember_wait_site(u64 at, bool patched) noexcept {
  const u64 value = (at << 1) | (patched ? 1u : 0u);
  for (auto& s : g_wait_sites) {
    u64 empty = 0;
    if (s.compare_exchange_strong(empty, value, std::memory_order_acq_rel)) return;
  }
}

// Whether `at`..`at + len` lies in the title's executable image, in pages that execute.
bool in_title_code(u64 at, usize len) noexcept {
  const uptr base = crash::title_image();
  if (base == 0) return false;
  MEMORY_BASIC_INFORMATION info;
  if (!query(at, info)) return false;
  const DWORD p = info.Protect & 0xff;
  const bool executes =
      p == PAGE_EXECUTE || p == PAGE_EXECUTE_READ || p == PAGE_EXECUTE_READWRITE || p == PAGE_EXECUTE_WRITECOPY;
  const u64 end = reinterpret_cast<u64>(info.BaseAddress) + info.RegionSize;
  return info.State == MEM_COMMIT && info.Type == MEM_IMAGE && executes &&
         reinterpret_cast<uptr>(info.AllocationBase) == base && at + len <= end;
}

// The 3 bytes at `at` from `old` to `now`, if they are still `old`: true if they are `now` after.
bool exchange_wait(u64 at, const u8 (&old)[3], const u8 (&now)[3]) noexcept {
  const u64 word = at & ~u64{7};
  const u64 offset = at - word;
  DWORD prior = 0;
  void* const p = reinterpret_cast<void*>(word);
  if (VirtualProtect(p, 8, PAGE_EXECUTE_READWRITE, &prior) == 0) return false;
  std::atomic_ref<u64> cell(*static_cast<u64*>(p));
  u64 v = cell.load(std::memory_order_relaxed);
  bool done = false;
  for (;;) {
    u8 bytes[8];
    std::memcpy(bytes, &v, 8);
    if (std::memcmp(bytes + offset, now, 3) == 0) {
      done = true;
      break;
    }
    if (std::memcmp(bytes + offset, old, 3) != 0) break;
    std::memcpy(bytes + offset, now, 3);
    u64 next = 0;
    std::memcpy(&next, bytes, 8);
    if (cell.compare_exchange_weak(v, next, std::memory_order_relaxed)) {
      done = true;
      break;
    }
  }
  VirtualProtect(p, 8, prior, &prior);
  if (done) FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(at), 3);
  return done;
}

void patch_wait(u64 at, bool mwaitx) noexcept {
  bool patched = false;
  if (!patching_waits() || wait_site(at, patched)) return;
  if (wait_sites_full()) {
    if (g_waits_full.fetch_add(1, std::memory_order_relaxed) == 0)
      LARP_LOG(Warn, "loader",
               "console instructions: all 64 wait sites are taken; waits at other sites are emulated at every "
               "execution");
    return;
  }
  if (g_replacing.exchange(true, std::memory_order_acquire)) return;
  if (!wait_site(at, patched) && !wait_sites_full()) {
    const bool fits = (at & 7) + 3 <= 8;
    const bool done = fits && in_title_code(at, 3) &&
                      exchange_wait(at, mwaitx ? kMwaitx : kMonitorx, mwaitx ? kMwaitxPatched : kMonitorxPatched);
    remember_wait_site(at, done);
    if (done) {
      if (g_waits_patched.fetch_add(1, std::memory_order_relaxed) == 0)
        LARP_LOG(Info, "loader", "console instructions: the first wait site rewritten in place");
    } else {
      g_waits_refused.fetch_add(1, std::memory_order_relaxed);
    }
  }
  g_replacing.store(false, std::memory_order_release);
}

// An undecoded instruction where a wait site may have been rewritten while this thread read it:
// run it again (upstream's retry_undecoded, 3d84911a).
bool retry_undecoded(u64 rip) noexcept {
  if (!patching_waits()) return false;
  bool patched = false;
  return g_replacing.load(std::memory_order_acquire) || (wait_site(rip, patched) && patched);
}

// The zeroing loop at Rip, `end` after its jb: run region by region until it
// ends, a line may not be written, or the budget; then Rip stays at clzero.
bool zero(CONTEXT& c, u64 limit, u64 end) noexcept {
  u64 rax = c.Rax;
  bool have_flags = false;
  u32 flags = 0;
  u64 zeroed = 0;
  bool done = false;
  while (zeroed < kZeroBudget) {
    const u64 line = rax & ~(kLine - 1);
    u64 region_end = 0;
    if (!writable_end(line, region_end)) break;
    const u64 fits = (region_end > line ? region_end - line : 0) / kLine;
    const Run run = zero_loop_run(rax, limit, std::min(fits, (kZeroBudget - zeroed) / kLine));
    const u64 bytes = run.iterations * kLine;
    std::memset(reinterpret_cast<void*>(line), 0, static_cast<size_t>(bytes));
    zeroed += bytes;
    rax = run.rax;
    have_flags = true;
    flags = run.flags;
    if (!run.more) {
      done = true;
      break;
    }
  }
  if (!have_flags) return false;
  g_zeroed.fetch_add(zeroed, std::memory_order_relaxed);
  c.Rax = rax;
  c.EFlags = (c.EFlags & ~kArithmetic) | flags;
  if (done) c.Rip = end;
  return true;
}

bool apply(CONTEXT& c, const Op& op, u64 next) noexcept {
  switch (op.kind) {
    case OpKind::Clzero: {
      const u64 address = op.addr32 ? (c.Rax & 0xFFFFFFFFu) : c.Rax;
      const u64 line = address & ~(kLine - 1);
      u64 end = 0;
      if (!writable_end(line, end)) return false;
      std::memset(reinterpret_cast<void*>(line), 0, kLine);
      break;
    }
    case OpKind::ZeroLoop: {
      const u64* limit = gpr(c, op.limit);
      if (limit == nullptr) return false;
      return zero(c, *limit, next);
    }
    case OpKind::Rdpru: {
      // MPERF and APERF; any other register reads as zero.
      u64 value = 0;
      if (static_cast<u32>(c.Rcx) <= 1) {
        LARGE_INTEGER count;
        QueryPerformanceCounter(&count);
        value = static_cast<u64>(count.QuadPart);
      }
      c.Rax = value & 0xFFFFFFFFu;
      c.Rdx = value >> 32;
      break;
    }
    case OpKind::Rdpid: {
      u64* r = gpr(c, op.reg);
      if (r == nullptr) return false;
      *r = GetCurrentProcessorNumber();
      break;
    }
    case OpKind::Monitorx: patch_wait(c.Rip, false); break;
    case OpKind::Mwaitx:
      patch_wait(c.Rip, true);
      YieldProcessor();
      break;
    case OpKind::Clwb: {
      const usize len = next > c.Rip ? static_cast<usize>(next - c.Rip) : 0;
      const bool replaced = jump_over(c.Rip, len);
      // A clwb that stays faults every time; the caller handles a loop of
      // them in one exception where it knows the encoding and can read it.
      if (!replaced && op.plain && kPage - (c.Rip & (kPage - 1)) >= kCallerReads) return false;
      break;
    }
    case OpKind::Extrq: {
      M128A* xmm = c.FltSave.XmmRegisters;
      if (op.dst >= 16) return false;
      u8 len = op.field.len, index = op.field.index;
      if (op.field.from_register) {
        if (op.field.reg >= 16) return false;
        std::tie(len, index) = field_of(xmm[op.field.reg].Low);
      }
      M128A& d = xmm[op.dst];
      d.Low = extrq(d.Low, len, index);
      d.High = 0;
      break;
    }
    case OpKind::Insertq: {
      M128A* xmm = c.FltSave.XmmRegisters;
      if (op.src >= 16 || op.dst >= 16) return false;
      const M128A s = xmm[op.src];
      u8 len = op.field.len, index = op.field.index;
      if (op.field.from_register) std::tie(len, index) = field_of(static_cast<u64>(s.High));
      M128A& d = xmm[op.dst];
      d.Low = insertq(d.Low, s.Low, len, index);
      d.High = 0;
      break;
    }
    case OpKind::Replaced: return true;
  }
  c.Rip = next;
  return true;
}

}  // namespace

int emulate(CONTEXT* ctx) noexcept {
  CONTEXT& c = *ctx;
  const u64 rip = c.Rip;
  u8 bytes[kWindow] = {};
  const usize room = static_cast<usize>(std::min<u64>(kPage - (rip & (kPage - 1)), kWindow));
  std::memcpy(bytes, reinterpret_cast<const void*>(rip), room);
  Decoded d = classify(std::span<const u8>(bytes, room), rip);
  if (d.short_ && room < kWindow && next_page_readable(rip)) {
    std::memcpy(bytes, reinterpret_cast<const void*>(rip), kWindow);
    d = classify(std::span<const u8>(bytes, kWindow), rip);
  }
  if (!d.has_op) return retry_undecoded(rip) ? -1 : 0;
  if (!apply(c, d.op, d.next)) return 0;
  const auto [name, bit] = kind(d.op.kind);
  (void)name;  // logged once per kind by the caller's log layer (bit in logged_kinds())
  g_logged.fetch_or(bit, std::memory_order_relaxed);
  g_emulated.fetch_add(1, std::memory_order_relaxed);
  return -1;  // EXCEPTION_CONTINUE_EXECUTION
}

Stats stats() noexcept {
  return Stats{g_emulated.load(std::memory_order_relaxed), g_queries.load(std::memory_order_relaxed),
               g_zeroed.load(std::memory_order_relaxed), g_logged.load(std::memory_order_relaxed)};
}

bool report_due(u64 count) noexcept { return count >= kReportFrom && (count & (count - 1)) == 0; }

}  // namespace larp::console_insn

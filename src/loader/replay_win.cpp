// Port of larp-loader replay.rs. The thunk (larp_replay_thunk) is in
// replay_thunk.asm; it reads the two words below and calls the four
// larp_replay_* helpers.
#include "larp/loader/replay.h"

#include <cstring>

#include <intrin.h>
#include <windows.h>

#include <Zydis/Zydis.h>

extern "C" {
// In: r11 = the function's Entry; everything else as the function's caller
// left it.
void larp_replay_thunk();

// Where the thread's TLS array holds the title's block (the index by 8),
// and the offset in the block of the flag byte. Read by the thunk.
std::atomic<larp::uptr> larp_replay_tls_slot{0};
std::atomic<larp::uptr> larp_replay_flag_at{0};

larp::u32 larp_replay_begin(const void* entry);
void larp_replay_pass(const void* entry, larp::u32 left);
void larp_replay_restore(const void* entry);
void larp_replay_end(const void* entry);
}

static_assert(sizeof(std::atomic<larp::uptr>) == sizeof(larp::uptr), "the thunk reads these as plain words");

namespace larp::replay {

namespace {

// The offset in the block of the index byte.
std::atomic<usize> g_index_at{0};
// The index byte of each added slot's thread, and how many there are.
std::atomic<u8> g_added[kMaxAdded];
std::atomic<usize> g_added_count{0};
// Calls that were run again (diagnostics).
std::atomic<usize> g_replayed{0};

// Detoured functions under way on this thread with the flag 0, and the
// index byte the thread had before its first added run.
thread_local u32 t_depth = 0;
// The number of added slots the outermost begin took: every pass of that
// call counts from it, whatever is added meanwhile.
thread_local usize t_added_snapshot = 0;
thread_local u8 t_index_was = 0;
// The thread's two bytes are an added slot's now.
thread_local bool t_faked = false;

// Where the three rows of the slots' dirty words are (a word per slot).
std::atomic<uptr> g_dirty_rows[3];

// A detoured function: what runs it as it was. The thunk reads this at +0.
struct Entry {
  std::atomic<uptr> original{0};
  // Not 0: the function is not run again; these bits are set in the added
  // slots' dirty words after it instead (off a recording thread it stores
  // to the first slot only and marks every slot).
  u32 dirty = 0;
};

// The calling thread's block of the title's static TLS.
uptr block() noexcept {
  // The TEB's pointer to the calling thread's TLS array, which has a slot
  // for every TLS index of the process.
  const uptr array = static_cast<uptr>(__readgsqword(0x58));
  uptr value = 0;
  std::memcpy(&value, reinterpret_cast<const void*>(array + larp_replay_tls_slot.load(std::memory_order_relaxed)),
              sizeof value);
  return value;
}

enum class Flow : u8 { Next, Call, Conditional, Unconditional, Other };

// iced-x86's flow control, as far as this file tells the kinds apart:
// direct near calls, direct jumps, conditional branches, everything that
// does not just go on to the next instruction, and the rest.
Flow flow(const ZydisDecodedInstruction& insn, const ZydisDecodedOperand* operands) noexcept {
  switch (insn.mnemonic) {
    case ZYDIS_MNEMONIC_UD0:
    case ZYDIS_MNEMONIC_UD1:
    case ZYDIS_MNEMONIC_UD2:
    case ZYDIS_MNEMONIC_XBEGIN:
    case ZYDIS_MNEMONIC_XABORT:
    case ZYDIS_MNEMONIC_XEND:
    case ZYDIS_MNEMONIC_INT:
    case ZYDIS_MNEMONIC_INT1:
    case ZYDIS_MNEMONIC_INT3:
    case ZYDIS_MNEMONIC_INTO:
    case ZYDIS_MNEMONIC_IRET:
    case ZYDIS_MNEMONIC_IRETD:
    case ZYDIS_MNEMONIC_IRETQ:
    case ZYDIS_MNEMONIC_SYSCALL:
    case ZYDIS_MNEMONIC_SYSENTER:
    case ZYDIS_MNEMONIC_SYSRET:
    case ZYDIS_MNEMONIC_SYSEXIT:
    case ZYDIS_MNEMONIC_VMCALL:
    case ZYDIS_MNEMONIC_VMMCALL:
    case ZYDIS_MNEMONIC_VMLAUNCH:
    case ZYDIS_MNEMONIC_VMRESUME:
    case ZYDIS_MNEMONIC_VMRUN:
    case ZYDIS_MNEMONIC_RSM:
    case ZYDIS_MNEMONIC_SKINIT:
      return Flow::Other;
    default:
      break;
  }
  const bool direct = (insn.attributes & ZYDIS_ATTRIB_IS_RELATIVE) != 0 && insn.operand_count_visible >= 1 &&
                      operands[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE && operands[0].imm.is_relative;
  switch (insn.meta.category) {
    case ZYDIS_CATEGORY_CALL:
      return direct ? Flow::Call : Flow::Other;
    case ZYDIS_CATEGORY_UNCOND_BR:
      return direct ? Flow::Unconditional : Flow::Other;
    case ZYDIS_CATEGORY_COND_BR:
      return direct ? Flow::Conditional : Flow::Other;
    case ZYDIS_CATEGORY_RET:
    case ZYDIS_CATEGORY_INTERRUPT:
    case ZYDIS_CATEGORY_SYSCALL:
    case ZYDIS_CATEGORY_SYSRET:
      return Flow::Other;
    default:
      return Flow::Next;
  }
}

// A visible memory operand with base RIP (or EIP, which iced counts too).
bool ip_relative(const ZydisDecodedInstruction& insn, const ZydisDecodedOperand* operands) noexcept {
  for (ZyanU8 i = 0; i < insn.operand_count_visible; ++i) {
    if (operands[i].type == ZYDIS_OPERAND_TYPE_MEMORY &&
        (operands[i].mem.base == ZYDIS_REGISTER_RIP || operands[i].mem.base == ZYDIS_REGISTER_EIP)) {
      return true;
    }
  }
  return false;
}

}  // namespace

namespace detail {

std::optional<Displaced> displaced(std::span<const u8> code, uptr target) {
  if (code.size() < 5) return std::nullopt;
  ZydisDecoder decoder;
  if (ZYAN_FAILED(ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64))) return std::nullopt;
  // As iced's defaults.
  ZydisDecoderEnableMode(&decoder, ZYDIS_DECODER_MODE_MPX, ZYAN_FALSE);
  ZydisDecodedInstruction insn;
  ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT];

  Displaced out;
  usize len = 0;
  while (len < 5) {
    if (len >= code.size() ||
        ZYAN_FAILED(ZydisDecoderDecodeFull(&decoder, code.data() + len, code.size() - len, &insn, operands))) {
      return std::nullopt;
    }
    switch (flow(insn, operands)) {
      case Flow::Next:
        if (ip_relative(insn, operands)) {
          if (insn.raw.disp.size / 8 != 4) return std::nullopt;
          out.relative.push_back(len + insn.raw.disp.offset);
        }
        break;
      case Flow::Call:
        // `call rel32`: its field is aimed like a RIP-relative one.
        if (insn.length != 5 || code[len] != 0xE8) return std::nullopt;
        out.relative.push_back(len + 1);
        break;
      default:
        return std::nullopt;
    }
    len += insn.length;
  }
  // The displaced bytes' end, refused where it would wrap (upstream #5567).
  if (target > ~uptr{0} - len) return std::nullopt;
  const uptr displaced_end = target + len;
  usize at = len;
  while (at < code.size()) {
    if (ZYAN_FAILED(ZydisDecoderDecodeFull(&decoder, code.data() + at, code.size() - at, &insn, operands))) break;
    const Flow kind = flow(insn, operands);
    if (kind == Flow::Conditional || kind == Flow::Unconditional) {
      ZyanU64 to = 0;
      if (ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&insn, &operands[0], static_cast<ZyanU64>(target + at), &to))) {
        // A branch into the displaced bytes, the entry itself included (a
        // loop back to the function's start), would land in the hook's jump.
        if (to >= target && to < displaced_end) return std::nullopt;
      }
    }
    at += insn.length;
  }
  out.bytes.assign(code.begin(), code.begin() + static_cast<std::ptrdiff_t>(len));
  return out;
}

usize snapshot_added_count() noexcept {
  const usize count = g_added_count.load(std::memory_order_acquire);
  t_added_snapshot = count;
  return count;
}

std::optional<usize> replay_slot(u32 left) noexcept {
  if (left > t_added_snapshot) return std::nullopt;
  return t_added_snapshot - left;
}

}  // namespace detail

detour::Res<> detour_found(uptr target, uptr end, uptr hook, std::atomic<uptr>& original) noexcept {
  // By contract `[target, end)` is mapped code that starts at an instruction;
  // a null, inverted or too short range is refused before it is read.
  if (target == 0 || end < target || end - target < 5) {
    return std::unexpected(detour::Error{detour::Errc::OtherCode, target});
  }
  const std::span<const u8> code(reinterpret_cast<const u8*>(target), end - target);
  const std::optional<detail::Displaced> found = detail::displaced(code, target);
  if (!found) return std::unexpected(detour::Error{detour::Errc::OtherCode, target});
  return detour::detour(target, found->bytes, found->relative, hook, original);
}

void replay_bytes(u32 tls_index, usize flag_at, usize index_at) noexcept {
  larp_replay_tls_slot.store(static_cast<uptr>(tls_index) * 8, std::memory_order_relaxed);
  larp_replay_flag_at.store(flag_at, std::memory_order_relaxed);
  g_index_at.store(index_at, std::memory_order_relaxed);
}

void replay_for(std::span<const u8> index_bytes) noexcept {
  const usize count = index_bytes.size() < kMaxAdded ? index_bytes.size() : kMaxAdded;
  for (usize i = 0; i < count; ++i) g_added[i].store(index_bytes[i], std::memory_order_relaxed);
  g_added_count.store(count, std::memory_order_release);
}

void replay_dirty(std::array<uptr, 3> rows) noexcept {
  for (usize i = 0; i < 3; ++i) g_dirty_rows[i].store(rows[i], std::memory_order_relaxed);
}

usize replayed() noexcept { return g_replayed.load(std::memory_order_relaxed); }

std::vector<std::pair<uptr, detour::Error>> replay_install(std::span<const Function> functions) {
  // One stub per function: `mov r11, entry; mov rax, thunk; jmp rax`.
  constexpr usize kStub = 24;
  // Leaked: the stubs and the thunk hold their addresses for good.
  Entry* const entries = new Entry[functions.size()];
  for (usize i = 0; i < functions.size(); ++i) entries[i].dirty = functions[i].dirty;
  const usize bytes = functions.size() * kStub > 1 ? functions.size() * kStub : 1;
  u8* const stubs = static_cast<u8*>(VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
  std::vector<std::pair<uptr, detour::Error>> failed;
  if (stubs == nullptr) {
    for (const Function& f : functions) failed.emplace_back(f.start, detour::Error{detour::Errc::NoRoom, f.start});
    return failed;
  }
  for (usize i = 0; i < functions.size(); ++i) {
    u8 code[kStub];
    std::memset(code, 0xCC, sizeof code);
    code[0] = 0x49;
    code[1] = 0xBB;
    const u64 entry = reinterpret_cast<u64>(&entries[i]);
    std::memcpy(code + 2, &entry, 8);
    code[10] = 0x48;
    code[11] = 0xB8;
    const u64 thunk = reinterpret_cast<u64>(&larp_replay_thunk);
    std::memcpy(code + 12, &thunk, 8);
    code[20] = 0xFF;
    code[21] = 0xE0;
    // Inside the allocation above, still writable.
    std::memcpy(stubs + i * kStub, code, kStub);
  }
  DWORD old = 0;
  VirtualProtect(stubs, bytes, PAGE_EXECUTE_READ, &old);
  FlushInstructionCache(GetCurrentProcess(), stubs, bytes);
  for (usize i = 0; i < functions.size(); ++i) {
    // A whole function of mapped code, by contract; the detour displaces
    // whole instructions with no branch among them and none into them,
    // found by decoding.
    const detour::Res<> placed = detour_found(functions[i].start, functions[i].end,
                                              reinterpret_cast<uptr>(stubs + i * kStub), entries[i].original);
    if (!placed) failed.emplace_back(functions[i].start, placed.error());
  }
  return failed;
}

}  // namespace larp::replay

// Called by the thunk with the flag 0, before the function's first run: how
// many more runs follow it.
extern "C" larp::u32 larp_replay_begin(const void* entry) {
  using namespace larp::replay;
  // An entry of `replay_install`, never freed.
  if (static_cast<const Entry*>(entry)->dirty != 0) {
    // Not a call under way in the sense of the others: what it calls is run
    // again as if called by itself.
    return 0;
  }
  const larp::u32 depth = t_depth;
  t_depth = depth + 1;
  if (depth > 0) return 0;
  return static_cast<larp::u32>(detail::snapshot_added_count());
}

// Before each added run (`left` of them still to make, this one counted):
// the thread's bytes say it records for that slot.
extern "C" void larp_replay_pass(const void*, larp::u32 left) {
  using namespace larp::replay;
  const std::optional<larp::usize> taken = detail::replay_slot(left);
  if (!taken) return;
  const larp::usize slot = *taken;
  const larp::uptr title_block = block();
  // The title's TLS block of this thread, which a thread running title code
  // has, at the offsets of the title's two bytes.
  larp::u8* const index = reinterpret_cast<larp::u8*>(title_block + g_index_at.load(std::memory_order_relaxed));
  if (slot == 0) {
    t_index_was = *index;
    t_faked = true;
    g_replayed.fetch_add(1, std::memory_order_relaxed);
  }
  *index = g_added[slot].load(std::memory_order_relaxed);
  *reinterpret_cast<larp::u8*>(title_block + larp_replay_flag_at.load(std::memory_order_relaxed)) = 1;
}

// After the added runs, before the function runs as the title called it
// (last, so what it leaves in the calling thread's own state is what the
// title left there): the thread's two bytes as they were.
extern "C" void larp_replay_restore(const void*) {
  using namespace larp::replay;
  const bool faked = t_faked;
  t_faked = false;
  if (!faked) return;
  const larp::uptr title_block = block();
  // As in larp_replay_pass.
  *reinterpret_cast<larp::u8*>(title_block + g_index_at.load(std::memory_order_relaxed)) = t_index_was;
  *reinterpret_cast<larp::u8*>(title_block + larp_replay_flag_at.load(std::memory_order_relaxed)) = 0;
}

extern "C" void larp_replay_end(const void* entry) {
  using namespace larp::replay;
  // An entry of `replay_install`, never freed.
  const larp::u32 dirty = static_cast<const Entry*>(entry)->dirty;
  if (dirty == 0) {
    t_depth = t_depth - 1;
    if (t_depth == 0) t_added_snapshot = 0;
    return;
  }
  const larp::usize count = g_added_count.load(std::memory_order_acquire);
  for (larp::usize i = 0; i < count; ++i) {
    const larp::usize slot = larp::usize{g_added[i].load(std::memory_order_relaxed)} + 1;
    for (const std::atomic<larp::uptr>& row : g_dirty_rows) {
      // A dirty word of an added slot, in memory the caller of
      // `replay_dirty` keeps for good; its thread clears bits in it
      // meanwhile.
      _InterlockedOr(reinterpret_cast<volatile long*>(row.load(std::memory_order_relaxed) + slot * 4),
                     static_cast<long>(dirty));
    }
  }
}

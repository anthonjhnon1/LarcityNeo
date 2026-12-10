// Names the faulting code when title code crashes (port of larp-loader
// crash.rs).
//
// A vectored handler sees every exception first, so it only prints the
// kinds that end a process (access violations and the like, and
// breakpoints: titles assert with int3, fatal without a debugger) as
// first-chance, since a handler may still take them. What nobody handles,
// of any kind (an uncaught C++ exception too), is reported from the
// unhandled-exception filter (report_unhandled, which the runtime calls
// ahead of the title's own) and appended to the crash log, with the title's
// last debug output, which often states the reason. std::terminate goes to
// the crash log too.
//
// Beyond the Rust: what ends the run also leaves a crash file, and every
// report is written by a thread of its own, without the heap
// (crash_report.h). The handler prints the same kinds as they happen
// (crash_report.h's classify keeps crash.rs's list).
#pragma once

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "larp/core/base.h"
#include "larp/core/platform.h"
#include "larp/loader/crash_report.h"

struct _CONTEXT;
struct _EXCEPTION_POINTERS;
struct _EXCEPTION_RECORD;

namespace larp::crash {

// Also appends every unhandled-exception report and std::terminate to
// `file`, so a crash can be read after the console is gone. Only the first
// call counts.
void log_crashes_to(Path file);

// Appends a failure that is not an exception (the host GPU's) to the crash
// log, with the title's last debug output, and prints it. It ends the run:
// the crash file is written too.
void log_crash(std::string_view text);

// Keeps a line of the title's debug output for the next crash report (the
// last 8 are kept). A line of the title's own crash reporter is recognised
// here (crash_report.h).
void note_title_output(std::string_view line);

// Installs the handlers; call once before running title code.
void report_crashes();

// The unhandled-exception filter alone, for the start (beyond the Rust,
// which reports nothing before report_crashes): what nobody handles while
// the program loads the title, its DLLs and the card's libraries is
// reported too. The handler that sees every exception first stays where the
// release installs it, so the start prints no exception that is handled.
void report_unhandled_at_start();

// For an unhandled-exception filter: reports the exception that is about to
// end the process, and appends it to the crash log. `info` comes from the
// system, for an exception being dispatched.
void report_unhandled(const _EXCEPTION_POINTERS* info);

// Return addresses of the calling thread's frames for `context`, from its
// instruction up, by the unwind data of each image. Code without unwind
// data (our thunks, leaf functions) is taken to have its return address at
// rsp.
[[nodiscard]] std::vector<u64> unwind(const _CONTEXT& context);

// unwind() for any thread of the process, its stack being low..high; pushes
// no more than kMaxFrames, so it does not allocate when `frames` has that
// capacity (another thread may be suspended holding the heap).
void unwind_into(const _CONTEXT& context, uptr low, uptr high, std::vector<u64>& frames);

// unwind_into() over a copy of a thread's stack: `copy` holds the bytes from
// `context.Rsp` up (`len` of them, then zeros), taken while the thread was
// suspended. Every address the unwind data makes it read is then in the
// copy, never in a live stack the thread may have grown or left (walking
// live threads read reserved stack pages and faulted). Registers that point
// into the copied range are moved into the copy; a frame register that
// points elsewhere ends the walk.
void unwind_copy(const _CONTEXT& context, std::span<const u8> copy, usize len, std::vector<u64>& frames);

// `module+rva`, or the bare address.
[[nodiscard]] std::string locate(uptr address);

namespace detail {

// `clwb m8` (66 [rex] 0f ae /6, a memory operand), which Intel CPUs before
// Ice Lake lack: its length, or nullopt for any other instruction.
[[nodiscard]] std::optional<usize> clwb_len(std::span<const u8, 15> code) noexcept;

// A clwb write-back loop as the title's compilers build it, one cache line
// a pass (`base` and `limit` any registers):
//
//   top: clwb [base]
//        add  base, 0x40
//        cmp  base, limit
//        jbe  top
//
// An exception costs about a microsecond and the title writes back whole
// buffers this way while it loads, so the loop is done in one: clwb has
// nothing to do on the PC, `base` ends past `limit` as the last pass leaves it.
struct ClwbLoop {
  u8 base;
  u8 limit;
  usize len;  // bytes from clwb to the instruction after jbe

  friend constexpr bool operator==(const ClwbLoop&, const ClwbLoop&) = default;
};
[[nodiscard]] std::optional<ClwbLoop> clwb_loop(std::span<const u8> code) noexcept;

// The status flags `cmp a, b` leaves (CF, PF, AF, ZF, SF, OF) as EFLAGS bits.
[[nodiscard]] u32 cmp_flags(u64 a, u64 b) noexcept;
inline constexpr u32 kCmpFlags = 0x8d5;

// What a C++ throw threw (the decorated type name, then an integer's value
// or a standard exception's message); nullopt where the throw's metadata is
// missing or its catchable-type count is 0 or above 64. `parameters`: the
// exception record's, of a live MSVC throw.
[[nodiscard]] std::optional<std::string> thrown(std::span<const uptr> parameters);

// Whether `len` bytes at `address` are committed memory that may be read
// (no guard or no-access page), from the address space's bookkeeping.
[[nodiscard]] bool readable(uptr address, usize len) noexcept;
// A u32 / a pointer-sized word at `at`, if readable.
[[nodiscard]] std::optional<u32> read_u32_if_readable(uptr at) noexcept;
[[nodiscard]] std::optional<uptr> read_uptr_if_readable(uptr at) noexcept;
// The NUL-terminated string at `at`, if it is readable and ends within
// `max_len` bytes, checked page by page.
[[nodiscard]] std::optional<std::string> read_cstr_if_readable(uptr at, usize max_len);
// The title's TLS block of slot `index` in the TLS array at `array`, when
// the slot and the block's +0x180..+0x1d0 words are readable; 0 otherwise.
[[nodiscard]] uptr title_tls_block(uptr array, u32 index) noexcept;

// The report's detail of an access violation: " (read 0x..: ...)", or that
// the record has fewer than two parameters.
[[nodiscard]] std::string access_violation_detail(const _EXCEPTION_RECORD& record);

// The AMD-only instructions done in the handler (clzero, monitorx, mwaitx,
// a clwb or a whole clwb loop, extrq/insertq): whether `info` was one, the
// context then being past it (for tests).
bool emulate_amd_only(_EXCEPTION_POINTERS* info) noexcept;

// The vectored handler itself (for tests): EXCEPTION_CONTINUE_SEARCH (0)
// without a look when the pointers, the record or the context is null.
long handler(_EXCEPTION_POINTERS* info);

// UTF-16 as UTF-8, lossy (for module and thread names).
[[nodiscard]] std::string utf8(std::wstring_view wide);

}  // namespace detail

}  // namespace larp::crash

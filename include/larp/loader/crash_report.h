// What a crash leaves behind (crash.h decides what a crash is).
//
// Every report is written by one thread started for it beforehand, which
// the failing thread wakes and waits for: that thread has a stack of its
// own (a stack overflow leaves the failing one a few kilobytes) and takes
// no lock the failing thread may hold. The text is made in buffers on its
// stack, without the heap, and written line by line, so what was found out
// before a second fault is already in the file.
//
// An exception that may still be handled (crash.h's first-chance kinds) is
// printed to stderr, as before; three kinds of them are written in full as
// they are raised, since the run can end with them without anything of ours
// being asked again (detail::early_reason). What ends the run (an exception nobody
// handled, a fatal one, a failure reported through log_crash, the title's
// own crash reporter) is printed too and written to a crash file,
// `crash-YYYYMMDD-HHMMSS.txt` in the folder set_crash_dir names:
//
//   larp crashed: <what> in <module>+<rva> - see logs\crash-....txt
//   the exception, the thread, the registers, the stack as module+rva
//   the log's last lines (core/log_ring.h)
//   the run: build, Windows, memory, graphics card and driver, settings
//
// `LARP_MINIDUMP=1` adds `crash-....dmp` beside it (thread information and
// the memory the stacks point at, not the whole process), written by the
// same thread.
#pragma once

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "larp/core/base.h"
#include "larp/core/platform.h"

struct _CONTEXT;
struct _EXCEPTION_POINTERS;

namespace larp::crash {

// Frames listed per report.
inline constexpr usize kMaxFrames = 64;

// ---- what the program tells the reports, before the title runs ----

// The folder crash files are written to (made if it is not there). Without
// it there is no crash file.
void set_crash_dir(const Path& dir);

// The title's executable as mapped, and the folder its images are mapped
// from (the cache's prepared copies), so a report says whose code an
// address is in.
void set_title_image(uptr base);
// The base set_title_image was given; 0 before.
[[nodiscard]] uptr title_image() noexcept;
void set_title_image_dir(const Path& dir);

// A place in the title's executable the program knows by name (the game
// tables' entries).
enum class SiteKind : u8 {
  Function,  // a function's first instruction
  Site,      // an instruction inside a function (a call, a patched load)
  Value,     // a number that may be a function's offset: kept only if the image has a function starting there
  Trap,      // an instruction the title stops itself at, whose cause is known: named for this address alone
};
struct Site {
  u32 rva;
  SiteKind kind;
  std::string name;
};
// Call after set_title_image. Replaces an earlier list.
void set_known_sites(std::vector<Site> sites);

// A line of the crash file's part about the run (`build`, `resolution`,
// `settings`...): at most 16 keys of 15 bytes, values cut at 1000 bytes. A
// key set again takes the new value. Windows, memory and the graphics cards
// are found out by start_reports.
void set_summary(std::string_view key, std::string_view value);

// How a path of the title's (`T:\..`) becomes a host path
// (hle::files::translate), for the file its crash reporter names.
void set_path_translator(std::optional<std::wstring> (*translate)(std::wstring_view));

// Starts the report thread and reads what the machine is (called by
// report_crashes; a second call does nothing).
void start_reports();

// The crash file of this run, once there is one.
[[nodiscard]] std::optional<Path> crash_file();

// ---- the pure parts ----

// `EXCEPTION_ACCESS_VIOLATION` for 0xC0000005; empty for a code without a
// name here.
[[nodiscard]] std::string_view code_name(u32 code) noexcept;

// What the vectored handler does with an exception as it is raised.
enum class Severity : u8 {
  // Nothing: the title or the host raises these on purpose and handles them
  // (debug output, a C++ throw, a guard page, a thread's name). Reported
  // only if nobody handles one.
  Quiet,
  // Printed as it happens, since a handler may still take it: the kinds
  // that end a process (crash.rs's FATAL list).
  FirstChance,
  // Ends the process without the unhandled-exception filter being asked
  // (heap corruption, a fail-fast): the crash file is written at once.
  Fatal,
};
[[nodiscard]] Severity classify(u32 code) noexcept;

// `module+0x1234` into `out`; returns the bytes written (cut if `out` is
// too small). An empty module gives the bare `0x1234`.
usize format_module_rva(std::span<char> out, std::string_view module, u64 rva) noexcept;

// The title's own crash reporter writes debug output that starts so (it
// uploads a report after an unhandled exception).
inline constexpr std::string_view kTitleReporterPrefix = "BacktraceBreakpad:";
// One comparison of 18 bytes: all a debug-output line costs.
[[nodiscard]] constexpr bool is_title_reporter_line(std::string_view line) noexcept {
  return line.starts_with(kTitleReporterPrefix);
}
// The file such a line says the reporter attached: from
// `...:Added file 'crashcontext.log' (t:\x.crash.log)` the label
// `crashcontext.log` and the path `t:\x.crash.log`.
struct ReporterFile {
  std::string_view label;
  std::string_view path;
  friend constexpr bool operator==(const ReporterFile&, const ReporterFile&) = default;
};
[[nodiscard]] std::optional<ReporterFile> title_reporter_file(std::string_view line) noexcept;

// Whether a log line says the graphics card was lost (the device removed,
// hung or reset): such lines of the log's last ones are named in a report.
[[nodiscard]] bool gpu_lost_line(std::string_view line) noexcept;

// `crash-20261208-225132.txt`.
[[nodiscard]] std::string crash_file_name(u32 year, u32 month, u32 day, u32 hour, u32 minute, u32 second);

namespace detail {

// One report. `what` names an exception report (`info` is the system's);
// otherwise `text` is a failure that is no exception and `context` where it
// was noticed.
struct Job {
  const char* what = nullptr;
  std::string_view text;
  const _EXCEPTION_POINTERS* info = nullptr;
  const _CONTEXT* context = nullptr;
  u32 thread = 0;
  uptr stack_low = 0, stack_high = 0;
  uptr tls_block = 0;  // the failing thread's block of the title's thread-local data, 0 for none
  bool fatal = false;  // the run ends: crash file, the crash log
  // Why an exception that may still be handled is reported as one that ends
  // the run (early_reason's text); nullptr otherwise.
  const char* early = nullptr;
};
// Has the report thread write `job` and waits for it (written by the caller
// itself if that thread is not there). The calling thread is `job.thread`.
void report(Job& job) noexcept;

// Whether the system's search for a handler of an exception raised at
// `context` is cut short: a caller's frame on the stack (low..high) has no
// unwind data. A hook of ours that keeps a return address aside and puts its
// own in its place (after.h, the mouse hooks) leaves such a frame while the
// function it wraps runs. The system takes that frame for a leaf's, reads a
// return address where none is, and the search ends without the frames
// below being asked: the process ends with the exception's code and the
// unhandled-exception filter never runs. The top frame is not counted (a
// call through a bad pointer is a leaf's frame rightly).
[[nodiscard]] bool search_cut(const _CONTEXT& context, uptr low, uptr high) noexcept;

// Why a first-chance exception `code` raised at `context` on the calling
// thread is written in full at once (the crash file too), or nullptr:
//  - a breakpoint: a title asserts with one and nothing of the title's
//    takes it; its own crash reporter may end the process from a handler of
//    its own, without the unhandled-exception filter being asked;
//  - a stack overflow: the filter would run on the stack that is used up;
//  - search_cut says the filter is not reached.
[[nodiscard]] const char* early_reason(u32 code, const _CONTEXT& context, uptr low, uptr high) noexcept;
// At most kEarlyReports reports a run are written early (a title that
// raised such exceptions and handled them would otherwise write without end).
inline constexpr u32 kEarlyReports = 4;
[[nodiscard]] bool take_early_report() noexcept;
// Whether search_cut is at work on the calling thread: an exception raised
// inside it is its own to take.
[[nodiscard]] bool searching() noexcept;

// A line of the title's own crash reporter (is_title_reporter_line).
void title_reporter_said(std::string_view line);

// For tests: reports are appended to `to` instead of stderr (nullptr: stderr again).
void capture_reports(std::string* to) noexcept;
// For tests: forgets the crash folder, the crash file, the early reports made and that the title's
// reporter was seen.
void reset_for_test() noexcept;

// The crash log (crash.h's log_crashes_to), or nullptr.
[[nodiscard]] const Path* crash_log() noexcept;
// Writes the kept lines of the title's debug output (`  title said: ..`)
// through `put`; nothing if another thread holds them.
void title_said(void (*put)(void* to, std::string_view line), void* to) noexcept;

}  // namespace detail

}  // namespace larp::crash
